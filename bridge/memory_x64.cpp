#include "function.hpp"
#include "x64_encoding.hpp"
#include <cstddef>

namespace ob {
void NativeFunction::select_window(Machine& s, Span& w, U64 address) noexcept {
    if (address - data_base < region_size) {
        w.base = data_base;
        w.readable = s.data_size <= region_size ? s.data_size : 0;
        w.writable = s.readonly ? 0 : w.readable;
        w.data = s.data.data();
    } else if (address - GuestHeap::base < GuestHeap::end - GuestHeap::base) {
        const auto index = s.heap.find(address);
        if (index == s.heap.blocks_.size()) return;
        auto& block = s.heap.blocks_[index];
        w.base = block.base;
        w.readable = block.data.size();
        // A block present before this transaction must pass through the
        // journal on every write. New allocations can be dropped wholesale.
        w.writable = index < s.heap.protected_ ? 0 : w.readable;
        w.data = block.data.data();
    }
}

U64 NativeFunction::checked_memory(Machine* state, Window* window, Word site) noexcept {
    // Both the instruction index and refund are constants in generated code.
    const auto index = site >> 6;
    const auto& op = window->program->code_[index];
    if (op.kind == Program::Kind::Atomic) {
        if (Program::atomic(state, &op)) return 0;
    } else {
        if (op.rn != 31 && !state->heap.blocks_.empty()) {
            const auto base = state->x[op.rn];
            auto& span = window->spans[Window::slot(op.rn)];
            select_window(*state, span, op.mem.post ? base : Program::updated_address(*state, op, base));
        }
        if (Program::slow(state, &op)) return 0;
    }
    state->pc = window->program->base_ + 4 * index;
    return 1 + (site & 63);
}

// RDX points at the machine, R12 at this dispatch's Window, R13 holds the
// midpoint of its spans. RCX, RAX, R8 and XMM0 are scratch on both host ABIs.
std::size_t NativeFunction::emit_memory(std::vector<Byte>& out, const Program::Instruction& op, bool forward_store) {
    if (op.mem.vector && op.width < 4) return 0;
    const bool stack = op.rn == 31;
    const auto field = stack ? offsetof(Machine, sp) : op.rn * 8;
    const unsigned total = op.width * (op.mem.pair ? 2 : 1);
    auto bytes = [&](std::initializer_list<Byte> code) { out.insert(out.end(), code); };
    auto imm = [&](U64 value) {
        for (unsigned i = 0; i < 4; ++i) out.push_back(Byte(value >> (8 * i)));
    };
    std::array<std::size_t, 4> misses{};
    std::size_t count = 0;
    auto miss = [&](Byte test) {
        bytes({test, 0});
        misses.at(count++) = out.size() - 1;
    };
    bytes({0x48, 0x8b}); x64::state(out, 0, field); // mov rax, base
    if (stack) {
        bytes({0xa8, 0x0f}); // test al,15
        miss(0x75);
    }
    if (op.mem.extended && op.rm != 31) {
        if (op.mem.extension == 6) bytes({0x48, 0x63}); // movsxd rcx
        else if (op.mem.extension == 2) bytes({0x8b}); // zero-extend W
        else bytes({0x48, 0x8b});
        x64::state(out, 1, op.rm * 8);
        if (op.shift && op.shift <= 3) {
            bytes({0x48, 0x8d, 0x04, Byte(8 | (op.shift << 6))}); // lea rax,[rax+rcx*scale]
        } else {
            if (op.shift) bytes({0x48, 0xc1, 0xe1, Byte(op.shift)});
            bytes({0x48, 0x01, 0xc8}); // add rax,rcx
        }
    }
    // ARM address arithmetic wraps before checking the complete guest range.
    const U64 adjust = (op.mem.post ? 0 : op.imm) - (stack ? stack_base : 0);
    if (adjust) {
        if (adjust < 128 || U64(0) - adjust <= 128) bytes({0x48, 0x83, 0xc0, Byte(adjust)});
        else { bytes({0x48, 0x05}); imm(adjust); }
    }
    const auto slot = Window::slot(op.rn) * sizeof(Span) - Window::center;
    if (stack) {
        bytes({0x48, 0x3d}); imm(region_size - total);
        miss(0x77); // unsigned offset must cover both registers
    } else {
        static_assert(data_base > 32 && GuestHeap::base > 32);
        bytes({0x49, 0x2b, 0x45, Byte(slot + offsetof(Span, base))}); // sub rax,[r13+base]
        miss(0x72); // lower bound; after this the end offset cannot wrap
        bytes({0x48, 0x83, 0xc0, Byte(total)});
        bytes({0x49, 0x3b, 0x45, Byte(slot + (op.mem.load ? offsetof(Span, readable) : offsetof(Span, writable)))});
        miss(0x77); // end > appropriate limit
    }
    if (!op.mem.load) {
        // Only the slow path may invalidate the local exclusive monitor.
        bytes({0x83, 0xba}); imm(offsetof(Machine, exclusive) + offsetof(Machine::Reservation, size)); bytes({0});
        miss(0x75);
        if (stack) {
            bytes({0x3b, 0x82}); imm(offsetof(Machine, stack_floor)); // cmp eax,low
            bytes({0x73, 6, 0x89, 0x82}); imm(offsetof(Machine, stack_floor)); // jae +6, mov low,eax
        }
    }
    if (stack) { bytes({0x48, 0x8d, 0x8a}); imm(offsetof(Machine, stack)); }
    else bytes({0x49, 0x8b, 0x4d, Byte(slot + offsetof(Span, data))});
    auto transfer = [&](unsigned reg, unsigned offset) {
        // In a window RAX is the end offset. On the stack it is the start.
        const auto disp = Byte(stack ? offset : offset - total);
        if (op.mem.vector) {
            // Machine::v is aligned, the actual guest address can be unaligned.
            if (!op.mem.load && (!forward_store || offset)) x64::vector_op(out, 0, 0x28, 0, reg);
            if (op.width == 16) bytes({0xf3, 0x0f, Byte(op.mem.load ? 0x6f : 0x7f)});
            else if (op.width == 8) bytes({Byte(op.mem.load ? 0xf3 : 0x66), 0x0f, Byte(op.mem.load ? 0x7e : 0xd6)});
            else bytes({0x66, 0x0f, Byte(op.mem.load ? 0x6e : 0x7e)});
            bytes({0x44, 0x01, disp}); // xmm0, [rcx+rax+disp8] or inverse
            if (op.mem.load) x64::vector_op(out, 0, 0x29, 0, reg);
        } else if (op.mem.load) {
            if (reg == 31) return; // the checked range still matters for XZR
            if (op.width <= 2)
                bytes({Byte(op.mem.signed_value && op.mem.integer64 ? 0x4c : 0x44), 0x0f,
                       Byte((op.mem.signed_value ? 0xbe : 0xb6) + op.width - 1)});
            else if (op.mem.signed_value) bytes({0x4c, 0x63}); // MOVSXD
            else bytes({Byte(op.width == 8 ? 0x4c : 0x44), 0x8b});
            bytes({0x44, 0x01, disp, 0x4c, 0x89}); x64::state(out, 8, 8 * reg);
        } else {
            if (reg == 31) bytes({0x45, 0x31, 0xc0}); // xor r8d,r8d
            else { bytes({0x4c, 0x8b}); x64::state(out, 8, 8 * reg); }
            if (op.width == 2) bytes({0x66});
            bytes({Byte(op.width == 8 ? 0x4c : 0x44), Byte(op.width == 1 ? 0x88 : 0x89), 0x44, 0x01, disp});
        }
    };
    transfer(op.rd, 0);
    if (op.mem.pair) transfer(op.rm, op.width);
    if (op.mem.writeback && op.imm) {
        if (op.imm < 128 || U64(0) - op.imm <= 128) {
            bytes({0x48, 0x83}); x64::state(out, 0, field); bytes({Byte(op.imm)});
        } else {
            bytes({0x48, 0x81}); x64::state(out, 0, field); imm(op.imm);
        }
    }
    bytes({0xeb, 0}); // short jump past checked access on success
    for (std::size_t i = 0; i < count; ++i) {
        const auto distance = out.size() - misses[i] - 1;
        if (distance > 127) throw std::logic_error("memory guard branch out of range");
        out[misses[i]] = Byte(distance);
    }
    return out.size() - 1;
}
} // namespace ob
