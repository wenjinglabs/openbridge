#include "function.hpp"
#include <algorithm>
#include <bit>

namespace ob {
namespace {
// Both x64 ABIs make these registers volatile. Reserve RDX for the initial
// argument pointer and then as a scratch for shifts and destructive aliases.
constexpr Byte hosts[] = {0, 1, 8, 9, 10, 11};
constexpr Byte scratch = 2;
constexpr Word bit(unsigned n) { return Word(1) << n; }

struct Emitter {
    std::vector<Byte>& out;
    void byte(Byte n) { out.push_back(n); }
    void emit(U64 value, unsigned size) {
        for (unsigned j = 0; j < size; ++j) byte(Byte(value >> (j*8)));
    }
    void rex(bool wide, Byte reg, Byte rm) {
        Byte prefix = Byte(0x40 | (wide ? 8 : 0) | (reg >> 3 << 2) | (rm >> 3));
        if (prefix != 0x40) byte(prefix);
    }
    void binary(Byte opcode, Byte dst, Byte src, bool wide) {
        rex(wide, src, dst);
        byte(opcode);
        byte(Byte(0xc0 | ((src & 7) << 3) | (dst & 7)));
    }
    void move(Byte dst, Byte src, bool wide) {
        // Even mov r32,r32 can matter when the high word must be cleared.
        if (dst != src || !wide) binary(0x89, dst, src, wide);
    }
    void constant(Byte dst, U64 imm, bool wide) {
        wide = wide && imm > 0xffffffff;
        rex(wide, 0, dst);
        byte(Byte(0xb8 + (dst & 7)));
        emit(imm, wide ? 8 : 4);
    }
    void input(Byte dst, unsigned i, bool wide) {
        rex(wide, dst, scratch);
        byte(0x8b);
        byte(Byte(0x40 | ((dst & 7) << 3) | scratch));
        byte(Byte(8*i));
    }
    void shift(unsigned kind, unsigned n, bool wide) {
        constexpr Byte group[] = {4, 5, 7, 1}; // LSL LSR ASR ROR
        binary(0xc1, scratch, group[kind], wide);
        byte(Byte(n));
    }
    void back_edge(std::size_t target) {
        if (out.size()+2-target <= 128) {
            byte(0x75);
            byte(Byte(target-(out.size()+1)));
        } else {
            byte(0x0f); byte(0x85);
            emit(target-(out.size()+4), 4);
        }
    }
};
} // namespace

NativeFunction::Leaf NativeFunction::leaf(U64 pc, unsigned inputs, unsigned wide) const {
    if (!program_->valid_pc(pc)) return {};
    const auto index = Word((pc-program_->base_)/4);
    auto it = std::lower_bound(leaves_.begin(), leaves_.end(), index,
                               [](auto& site, Word n) { return site.index < n; });
    if (it == leaves_.end() || it->index != index || (it->inputs & ~inputs) || (it->wide & ~wide))
        return {};
    Leaf result;
    result.entry_ = reinterpret_cast<Leaf::Entry>(static_cast<Byte*>(executable_.page_) + it->offset);
    result.steps_ = it->steps;
    return result;
}

void NativeFunction::lower_leaves(std::vector<Byte>& out, std::span<const Byte> heads) {
    using K = Program::Kind;
    using Op = Block::Op;
    const auto& code = program_->code_;
    // Append to the existing RX allocation, never allocate a page per method.
    const auto limit = out.size() + std::clamp<std::size_t>(out.size()/8, 512, 8192);
    constexpr std::size_t max_length = 64;
    for (std::size_t start = 0; start < code.size() && leaves_.size() < 64; ++start) {
        if (!heads[start]) continue;
        Word defined = 0, inputs = 0, wide_inputs = 0;
        std::size_t decrement = SIZE_MAX, loop = SIZE_MAX;
        unsigned counter = 0;
        U64 extra = 0;
        auto read = [&](unsigned r, bool wide) {
            if (r != 31 && !(defined & bit(r))) {
                inputs |= bit(r);
                if (wide) wide_inputs |= bit(r);
            }
        };
        // Single entry, RET X30, no memory, services, preserved-register writes
        // or dependence on unspecified guest state. A single countdown loop
        // is allowed only if its exact cost follows from a dominating MOVZ.
        auto end = start;
        for (; end < code.size() && end-start < max_length; ++end) {
            const auto& op = code[end];
            const bool wide = op.width == 8;
            if (op.kind == K::Ret) break;
            if (op.kind == K::Cond) {
                if (op.scalar.condition != 1 || op.scalar.external || loop != SIZE_MAX ||
                    decrement == SIZE_MAX || op.target() < start || op.target() > decrement) break;
                std::size_t init = op.target();
                while (init > start && code[init-1].rd != counter) --init;
                if (init == start) break;
                const auto& seed = code[init-1];
                if (seed.kind != K::Alu || seed.alu != Op::MovZ || seed.width != code[decrement].width ||
                    !seed.imm || seed.imm > 0xffff) break;
                bool valid = true;
                for (auto i = std::size_t(op.target()); i < end; ++i)
                    if (i != decrement && code[i].rd == counter) valid = false;
                if (!valid) break;
                loop = op.target();
                extra = (seed.imm-1) * (end-loop+1);
                continue;
            }
            if (op.kind == K::Alu && op.alu == Op::Nop) continue;
            if (op.rd >= 18) break;
            if (op.kind == K::Alu) {
                if (op.alu == Op::MovK) break;
                if (op.alu != Op::MovN && op.alu != Op::MovZ) {
                    read(op.rn, wide);
                    if (!op.scalar.immediate) read(op.rm, wide);
                }
            } else if (op.kind == K::Logic) {
                if (op.scalar.flags || op.scalar.immediate || op.scalar.sub) break;
                read(op.rn, wide);
                read(op.rm, wide);
            } else if (op.kind == K::Arithmetic && op.scalar.immediate && op.scalar.flags &&
                       op.scalar.sub && !op.scalar.conditional && op.imm == 1 && op.rn == op.rd &&
                       decrement == SIZE_MAX) {
                decrement = end;
                counter = op.rd;
                read(counter, wide);
            } else break;
            defined |= bit(op.rd);
        }
        if (end >= code.size() || end-start >= max_length || code[end].kind != K::Ret ||
            code[end].rn != 30 || !(defined & 1) || (inputs & ~63u) ||
            std::popcount(defined | inputs) > int(std::size(hosts))) continue;

        // One stable allocation across the preheader, loop and return block.
        // No spill slots or memory aliases. RAX always holds X0 at the return.
        Byte reg[32]{};
        unsigned used = 0;
        for (unsigned r = 0; r < 18; ++r)
            if ((defined | inputs) & bit(r)) reg[r] = hosts[used++];
        const auto offset = out.size();
        Emitter x{out};
        out.insert(out.end(), {0xf3, 0x0f, 0x1e, 0xfa}); // ENDBR64
        if (inputs) {
#ifdef _WIN32
            x.move(scratch, 1, true); // RCX
#else
            x.move(scratch, 7, true); // RDI
#endif
            for (unsigned r = 0; r < 6; ++r)
                if (inputs & bit(r)) x.input(reg[r], r, (wide_inputs & bit(r)) != 0);
        }
        std::size_t back = 0;
        for (auto i = start; i < end; ++i) {
            const auto& op = code[i];
            if (i == loop) back = out.size();
            const bool wide = op.width == 8;
            if (op.kind == K::Cond) {
                x.binary(0x85, reg[counter], reg[counter], code[decrement].width == 8);
                x.back_edge(back);
                continue;
            }
            if (op.kind == K::Alu && op.alu == Op::Nop) continue;
            const Byte dst = reg[op.rd];
            if (i == decrement) {
                x.binary(0xff, dst, 1, wide); // DEC
                continue;
            }
            if (op.kind == K::Alu && (op.alu == Op::MovZ || op.alu == Op::MovN)) {
                x.constant(dst, op.alu == Op::MovZ ? op.imm : ~op.imm, wide);
                continue;
            }
            Byte opcode;
            if (op.kind == K::Logic) {
                constexpr Byte logic[] = {0x21, 0x09, 0x31};
                opcode = logic[op.scalar.condition];
            } else {
                switch (op.alu) {
                    case Op::Add: opcode = 0x01; break;
                    case Op::Sub: opcode = 0x29; break;
                    case Op::And: opcode = 0x21; break;
                    case Op::Orr: opcode = 0x09; break;
                    case Op::Eor: opcode = 0x31; break;
                    default: throw std::logic_error("invalid integer leaf opcode");
                }
            }
            const auto lhs = reg[op.rn];
            Byte rhs = scratch;
            if (op.scalar.immediate) x.constant(rhs, op.imm, wide);
            else if (op.rm == 31) x.constant(rhs, 0, false);
            else if (op.kind == K::Logic && op.shift) {
                x.move(rhs, reg[op.rm], wide);
                x.shift(op.scalar.extension, op.shift, wide);
            } else if (op.rm == op.rd && op.rn != op.rd) x.move(rhs, dst, wide);
            else rhs = reg[op.rm];
            if (op.rn == 31 && (opcode == 0x09 || opcode == 0x31 || opcode == 0x01))
                x.move(dst, rhs, wide);
            else {
                if (op.rn == 31) x.constant(dst, 0, false);
                else if (dst != lhs) x.move(dst, lhs, wide);
                x.binary(opcode, dst, rhs, wide);
            }
        }
        x.byte(0xc3);
        if (out.size() > limit) {
            out.resize(offset);
            break;
        }
        leaves_.push_back({Word(start), Word(offset), Word(end-start+1+extra), Byte(inputs), Byte(wide_inputs)});
        start = end;
    }
}
} // namespace ob
