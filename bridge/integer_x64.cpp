#include "function.hpp"
#include "x64_encoding.hpp"

namespace ob {
void NativeFunction::emit_integer(std::vector<Byte>& out, const Program::Instruction& op) {
    using I = Program::IntegerOp;
    if (op.rd == 31) return; // These operations do not write flags or SP.
    const bool wide = op.width == 8;
    const unsigned bits = op.width * 8;
    auto bytes = [&](std::initializer_list<Byte> data) { out.insert(out.end(), data); };
    auto imm = [&](U64 n, unsigned width = 4) {
        for (unsigned i = 0; i < width; ++i) out.push_back(Byte(n >> (i * 8)));
    };
    auto prefix = [&] { if (wide) bytes({0x48}); };
    auto branch = [&](Byte opcode) {
        bytes({opcode, 0});
        return out.size() - 1;
    };
    auto bind = [&](std::size_t fix) {
        if (out.size() - fix > 128) throw std::logic_error("integer branch too large");
        out[fix] = Byte(out.size() - fix - 1);
    };
    auto load = [&](unsigned dst, unsigned reg) {
        // dst 0 -> RAX, dst 1 -> RCX. W-register loads clear the upper half.
        if (reg == 31) {
            bytes({0x31, Byte(dst ? 0xc9 : 0xc0)});
            return;
        }
        if (op.integer == I::WideMadd && op.field.signed_value) bytes({0x48, 0x63}); // movsxd
        else {
            if (wide && op.integer != I::WideMadd) bytes({0x48});
            bytes({0x8b});
        }
        x64::state(out, dst, reg * 8);
    };
    auto shift = [&](Byte opcode, unsigned count) {
        if (count) {
            prefix();
            bytes({0xc1, opcode, Byte(count)});
        }
    };
    auto mask8 = [&](U64 n) { bytes({0x49, 0xb8}); imm(n, 8); }; // movabs r8, mask
    auto swap_groups = [&](unsigned count, U64 mask) {
        // Swap adjacent groups using RAX, RCX and a constant in R8.
        mask8(mask);
        bytes({0x48, 0x89, 0xc1}); // mov rcx,rax
        shift(0xe8, count);
        bytes({0x4c, 0x21, 0xc0, 0x4c, 0x21, 0xc1}); // and rax,r8; and rcx,r8
        shift(0xe1, count);
        bytes({0x48, 0x09, 0xc8});
    };

    load(0, op.integer == I::Extract ? op.rm : op.rn);
    switch (op.integer) {
        case I::SignedField:
        case I::UnsignedField:
        case I::MergeField:
            shift(0xe8, op.shift);
            if (op.integer == I::SignedField) {
                shift(0xe0, bits - op.field.condition);
                shift(0xf8, bits - op.field.condition);
            } else if (unsigned(op.shift) + op.field.condition < bits) {
                if (op.imm <= 0xffffffffu) {
                    bytes({0x25}); imm(op.imm); // and eax,imm32
                } else {
                    mask8(op.imm);
                    bytes({0x4c, 0x21, 0xc0});
                }
            }
            shift(0xe0, op.field.extension);
            if (op.integer == I::MergeField) {
                load(1, op.rd);
                mask8(~(op.imm << op.field.extension));
                bytes({0x4c, 0x21, 0xc1, 0x48, 0x09, 0xc8});
            }
            break;
        case I::Extract:
            if (op.shift) {
                load(1, op.rn);
                prefix(); bytes({0x0f, 0xac, 0xc8, Byte(op.shift)}); // shrd rax,rcx,imm8
            }
            break;
        case I::Shift: {
            load(1, op.rm);
            constexpr Byte modrm[] = {0xe0, 0xe8, 0xf8, 0xc8};
            prefix(); bytes({0xd3, modrm[op.field.extension]}); // shift by CL modulo register width
            break;
        }
        case I::Madd:
        case I::WideMadd:
            load(1, op.rm);
            prefix(); bytes({0x0f, 0xaf, 0xc1}); // imul rax,rcx
            if (op.field.sub) { prefix(); bytes({0xf7, 0xd8}); }
            if (op.addend != 31) {
                prefix(); bytes({0x03}); x64::state(out, 0, op.addend * 8);
            }
            break;
        case I::MulHigh:
            load(1, op.rm);
            bytes({0x48, 0xf7, Byte(op.field.signed_value ? 0xe9 : 0xe1)}); // imul/mul rcx
            bytes({0x48, 0x89, 0xd0, 0x48, 0x89, 0xda}); // rax=rdx; restore Machine*
            break;
        case I::Divide: {
            load(1, op.rm);
            prefix(); bytes({0x85, 0xc9}); // test divisor
            const auto zero = branch(0x74);
            std::size_t minus_one = 0;
            if (op.field.signed_value) {
                // ARM wraps MIN / -1. Handle all -1 divisors with NEG before
                // IDIV so neither signed overflow nor zero can trap the host.
                prefix(); bytes({0x83, 0xf9, 0xff});
                const auto regular = branch(0x75);
                prefix(); bytes({0xf7, 0xd8});
                minus_one = branch(0xeb);
                bind(regular);
                prefix(); bytes({0x99}); // cdq / cqo
                prefix(); bytes({0xf7, 0xf9});
            } else {
                bytes({0x31, 0xd2});
                prefix(); bytes({0xf7, 0xf1});
            }
            bytes({0x48, 0x89, 0xda}); // restore Machine*
            const auto done = branch(0xeb);
            bind(zero);
            bytes({0x31, 0xc0});
            bind(done);
            if (minus_one) bind(minus_one);
            break;
        }
        case I::Rbit:
            prefix(); bytes({0x0f, 0xc8}); // bswap
            swap_groups(4, 0x0f0f0f0f0f0f0f0fULL);
            swap_groups(2, 0x3333333333333333ULL);
            swap_groups(1, 0x5555555555555555ULL);
            break;
        case I::Reverse:
            if (op.field.extension == 2) swap_groups(8, 0x00ff00ff00ff00ffULL);
            else {
                prefix(); bytes({0x0f, 0xc8});
                if (wide && op.field.extension == 4) shift(0xc8, 32);
            }
            break;
        case I::Clz:
        case I::Cls: {
            if (op.integer == I::Cls) {
                bytes({0x48, 0x89, 0xc1});
                shift(0xf9, bits - 1);
                prefix(); bytes({0x31, 0xc8});
            }
            // Baseline x86-64 has BSR. Its zero-input destination is undefined.
            prefix(); bytes({0x0f, 0xbd, 0xc8});
            bytes({0xb8}); imm(bits - 1 - (op.integer == I::Cls));
            const auto nonzero = branch(0x75);
            bytes({0xb9}); imm(0xffffffffu);
            bind(nonzero);
            bytes({0x29, 0xc8});
            break;
        }
    }
    bytes({0x48, 0x89}); x64::state(out, 0, op.rd * 8);
}
} // namespace ob
