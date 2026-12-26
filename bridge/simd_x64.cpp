#include "function.hpp"
#include "x64_encoding.hpp"
#include <cstddef>

namespace ob {
namespace {
// SSE2 baseline. RDX points at Machine, EAX and XMM0..5 are volatile on both ABIs.
// Only Machine::v is used for aligned packed memory operands.
struct Sse {
    std::vector<Byte>& out;
    const bool sse41;
    void emit(std::initializer_list<Byte> bytes) { out.insert(out.end(), bytes); }
    void imm(U64 value, unsigned n = 4) {
        for (unsigned i = 0; i < n; ++i) out.push_back(Byte(value >> (8 * i)));
    }
    static std::size_t v(unsigned reg) { return offsetof(Machine, v) + 16 * reg; }
    void load(unsigned x, unsigned reg) {
        x64::vector_op(out, 0, 0x28, x, reg);
    }
    void save(unsigned x, unsigned reg, bool low = false) {
        if (low) emit({0xf3, 0x0f, 0x7e, Byte(0xc0 + 9 * x)});
        x64::vector_op(out, 0, 0x29, x, reg);
    }
    void op(Byte code, unsigned dst, unsigned src) {
        emit({0x66, 0x0f, code, Byte(0xc0 + 8 * dst + src)});
    }
    void op38(Byte code, unsigned dst, unsigned reg, unsigned offset = 0) {
        emit({0x66, 0x41, 0x0f, 0x38, code});
        x64::vector_operand(out, dst, reg, offset);
    }
    void copy(unsigned dst, unsigned src) { emit({0x0f, 0x28, Byte(0xc0 + 8 * dst + src)}); }
    void zero(unsigned dst) { emit({0x0f, 0x57, Byte(0xc0 + 9 * dst)}); }
    void constant(unsigned dst, U64 value) {
        if (!value) zero(dst);
        else if (value == ~U64(0)) op(0x76, dst, dst);
        else {
            emit({0x48, 0xb8}); imm(value, 8); // movabs rax,imm64
            emit({0x66, 0x48, 0x0f, 0x6e, Byte(0xc0 + 8 * dst)}); // movq
            op(0x6c, dst, dst);
        }
    }
    void shuffle(unsigned dst, unsigned src, Byte control) {
        op(0x70, dst, src); out.push_back(control);
    }
    void shift(unsigned x, unsigned size, unsigned count, bool left, bool sign = false) {
        if (!count) return;
        emit({0x66, 0x0f, Byte(0x70 + size), Byte((left ? 0xf0 : sign ? 0xe0 : 0xd0) + x), Byte(count)});
    }
    static constexpr Byte plus[] = {0xfc, 0xfd, 0xfe, 0xd4};
    void add(unsigned x, unsigned y, unsigned size, bool sub = false) {
        constexpr Byte minus[] = {0xf8, 0xf9, 0xfa, 0xfb};
        op(sub ? minus[size] : plus[size], x, y);
    }
    void accumulate(unsigned reg, unsigned size) {
        x64::vector_op(out, 0x66, plus[size], 0, reg);
    }
    void unpack(unsigned x, unsigned y, unsigned size, bool high) {
        op(Byte((high ? 0x68 : 0x60) + size), x, y);
    }
    void widen(unsigned x, unsigned size, bool high, bool sign) {
        zero(2);
        if (sign) op(Byte(0x64 + size), 2, x); // compare 0 > x for sign bits
        unpack(x, 2, size, high);
    }
    void load_wide(unsigned x, unsigned reg, unsigned size, bool high, bool sign) {
        if (sse41) {
            // PMOVSX / PMOVZX read just the selected 64 bits, including *2 forms.
            constexpr Byte codes[] = {0x20, 0x23, 0x25};
            op38(Byte(codes[size] + (sign ? 0 : 0x10)), x, reg, high ? 8 : 0);
        } else {
            load(x, reg);
            widen(x, size, high, sign);
        }
    }
    // Keep the low half of each product.
    void mul(unsigned size, unsigned rm) {
        if (size == 1) { x64::vector_op(out, 0x66, 0xd5, 0, rm); return; } // pmullw
        if (size == 2 && sse41) { op38(0x40, 0, rm); return; } // pmulld
        load(1, rm);
        if (size == 0) {
            copy(2, 0); copy(3, 1);
            shift(2, 1, 8, false); shift(3, 1, 8, false);
            op(0xd5, 2, 3); shift(2, 1, 8, true);
            op(0xd5, 0, 1); shift(0, 1, 8, true); shift(0, 1, 8, false);
            op(0xeb, 0, 2);
        } else {
            copy(2, 0); copy(3, 1);
            shift(2, 3, 32, false); shift(3, 3, 32, false);
            op(0xf4, 0, 1); op(0xf4, 2, 3); // pmuludq, even and odd
            emit({0x0f, 0xc6, 0xc2, 0x88}); // shufps 0,2,1,3
            shuffle(0, 0, 0xd8);
        }
    }
    void wide_mul(unsigned rn, unsigned rm, unsigned size, bool high, bool sign) {
        if (size == 0) {
            load_wide(0, rn, 0, high, sign);
            load_wide(1, rm, 0, high, sign);
            op(0xd5, 0, 1);
            return;
        }
        load(0, rn); load(1, rm);
        if (size == 1) {
            copy(2, 0); op(0xd5, 0, 1); op(sign ? 0xe5 : 0xe4, 2, 1);
            unpack(0, 2, 1, high);
        } else {
            shuffle(0, 0, high ? 0xfa : 0x50);
            shuffle(1, 1, high ? 0xfa : 0x50);
            if (sign && sse41) { emit({0x66, 0x0f, 0x38, 0x28, 0xc1}); return; } // pmuldq
            if (sign) {
                // PMULUDQ treats each input as unsigned. Subtract the missing
                // sign contributions from the high word of each result.
                copy(2, 0); copy(3, 1);
                shift(2, 2, 31, false, true); shift(3, 2, 31, false, true);
                op(0xdb, 2, 1); op(0xdb, 3, 0);
                add(2, 3, 2); shift(2, 3, 32, true);
            }
            op(0xf4, 0, 1);
            if (sign) add(0, 2, 3, true);
        }
    }
    void minmax(unsigned rm, unsigned size, bool max, bool sign) {
        if ((!sign && !size) || (sign && size == 1)) {
            x64::vector_op(out, 0x66, Byte((sign ? 0xea : 0xda) + (max ? 4 : 0)), 0, rm);
            return;
        }
        if (sse41) {
            // PMINSB, PMINSD, PMINUW, PMINUD. The max forms are four opcodes later.
            const unsigned index = sign ? (size == 2) : size + 1;
            op38(Byte((max ? 0x3c : 0x38) + index), 0, rm);
            return;
        }
        load(1, rm);
        copy(2, max ? 0 : 1);
        if (sign) op(Byte(0x64 + size), 2, max ? 1 : 0);
        else {
            copy(3, max ? 1 : 0);
            op(0x76, 4, 4); shift(4, size, (8u << size) - 1, true);
            op(0xef, 2, 4); op(0xef, 3, 4);
            op(Byte(0x64 + size), 2, 3);
        }
        op(0xef, 0, 1); op(0xdb, 0, 2); op(0xef, 0, 1);
    }
    void element_shift(unsigned size, unsigned count, bool left, bool sign) {
        if (size == 0) {
            if (!left && sign) {
                copy(1, 0);
                unpack(0, 0, 0, false); unpack(1, 1, 0, true);
                shift(0, 1, count + 8, false, true); shift(1, 1, count + 8, false, true);
                op(0x63, 0, 1); // packsswb
            } else {
                const U64 mask = left ? (255u << count) & 255u : 255u >> count;
                shift(0, 1, count, left);
                constant(1, mask * 0x0101010101010101ull);
                op(0xdb, 0, 1);
            }
        } else if (!left && sign && size == 3) {
            shuffle(1, 0, 0xf5);
            shift(1, 2, 31, false, true);
            shift(1, 3, 64 - count, true);
            shift(0, 3, count, false); op(0xeb, 0, 1);
        } else shift(0, size, count, left, sign);
    }
    void qc(unsigned equal, bool low) {
        // Equality masks are all ones when every active element fits.
        emit({0x66, 0x0f, 0xd7, Byte(0xc0 + equal)}); // pmovmskb eax,xmm
        if (low) emit({0x3c, 0xff});
        else { emit({0x3d}); imm(0xffff); }
        emit({0x74, 10, 0x81, 0x8a}); // je +10; or dword [rdx+fpsr],QC
        imm(offsetof(Machine, fpsr)); imm(Machine::fpsr_qc);
    }
    void narrow(unsigned size, unsigned x = 0) {
        if (size == 2) shuffle(x, x, 0x88);
        else {
            // Remove the upper bits before packing to avoid saturation.
            shift(x, size + 1, 8u << size, true);
            shift(x, size + 1, 8u << size, false, size == 1);
            op(size ? 0x6b : 0x67, x, x);
        }
    }
    void read_lane(std::size_t address, unsigned size, bool sign, bool wide) {
        if (size <= 1) {
            if (wide) out.push_back(0x48);
            emit({0x0f, Byte((sign ? 0xbe : 0xb6) + size), 0x82});
        } else if (size == 2 && sign) emit({0x48, 0x63, 0x82});
        else {
            if (size == 3) out.push_back(0x48);
            emit({0x8b, 0x82});
        }
        imm(address);
    }
    void write_lane(std::size_t address, unsigned size) {
        if (size == 1) out.push_back(0x66);
        if (size == 3) out.push_back(0x48);
        emit({Byte(size ? 0x89 : 0x88), 0x82}); imm(address);
    }
};
} // namespace

void NativeFunction::emit_simd(std::vector<Byte>& out, const Program::Instruction& op) {
    using N = Program::SimdOp;
    Sse s{out, jit_sse41()};
    const unsigned size = op.vec.lane_log2;
    const bool q = op.width == 16, sign = op.vec.signed_value;
    bool low = !q;
    switch (op.simd) {
        case N::Constant: case N::OrMask: case N::AndMask:
            s.constant(0, op.imm);
            if (op.simd != N::Constant) {
                x64::vector_op(out, 0x66, op.simd == N::OrMask ? 0xeb : 0xdb, 0, op.rd);
            }
            break;
        case N::Window:
            s.load(0, op.rn);
            if (op.shift) {
                s.load(1, op.rm);
                if (!q) s.op(0x6c, 0, 1); // punpcklqdq
                s.emit({0x66, 0x0f, 0x73, 0xd8, Byte(op.shift)}); // psrldq xmm0
                if (q) {
                    s.emit({0x66, 0x0f, 0x73, 0xf9, Byte(16 - op.shift)}); // pslldq xmm1
                    s.op(0xeb, 0, 1);
                }
            }
            break;
        case N::Extract:
            if (op.rd != 31) {
                s.read_lane(s.v(op.rn) + op.shift, size, sign, q);
                s.write_lane(8 * op.rd, 3);
            }
            return;
        case N::Insert: case N::Copy:
            if (op.simd == N::Copy) s.read_lane(s.v(op.rn) + op.vec.extension, size, false, false);
            else if (op.rn == 31) s.emit({0x31, 0xc0});
            else s.read_lane(8 * op.rn, size, false, false);
            s.write_lane(s.v(op.rd) + op.shift, size);
            return;
        case N::Dup:
            s.read_lane(s.v(op.rn) + op.shift, size, false, false);
            s.emit({0x66, 0x48, 0x0f, 0x6e, 0xc0});
            if (!size) s.unpack(0, 0, 0, false);
            if (size <= 1) s.emit({0xf2, 0x0f, 0x70, 0xc0, 0});
            if (size == 3) s.op(0x6c, 0, 0);
            else s.shuffle(0, 0, 0);
            break;
        case N::PairSum:
            s.load(0, op.rn); s.shuffle(1, 0, 0x4e); s.add(0, 1, 3);
            low = true; break;
        case N::PairLong:
            s.load(0, op.rn);
            if (size < 2) {
                // Isolate even and odd sub-lanes in a wider SSE2 lane.
                s.copy(1, 0);
                const unsigned count = 8u << size;
                s.shift(0, size+1, count, true);
                s.shift(0, size+1, count, false, sign);
                s.shift(1, size+1, count, false, sign);
            } else {
                s.shuffle(0, 0, 0xd8); // 0,2,1,3
                s.copy(1, 0);
                s.widen(0, 2, false, sign);
                s.widen(1, 2, true, sign);
            }
            s.add(0, 1, size+1);
            if (op.vec.extended) s.accumulate(op.rd, size + 1);
            break;
        case N::PairAdd:
            s.load(0, op.rn); s.load(1, op.rm);
            if (size == 3) {
                s.copy(2, 0); s.op(0x6c, 0, 1); s.op(0x6d, 2, 1); s.add(0, 2, 3);
            } else if (size == 2 && q) {
                s.copy(2, 0);
                s.emit({0x0f, 0xc6, 0xc1, 0x88}); // shufps: even lanes of a,b
                s.emit({0x0f, 0xc6, 0xd1, 0xdd}); // odd lanes
                s.add(0, 2, 2);
            } else {
                if (!q) s.op(0x6c, 0, 1);
                for (unsigned x = 0; x <= unsigned(q); ++x) {
                    s.copy(2, x); s.shift(2, size+1, 8u << size, false);
                    s.add(x, 2, size+1); s.narrow(size, x);
                }
                if (q) s.op(0x6c, 0, 1);
            }
            break;
        case N::Saturated:
            // SSE2 has saturating add/sub for byte and halfword lanes.
            s.load(0, op.rn); s.load(1, op.rm);
            s.copy(2, 0); s.add(2, 1, size, op.vec.sub);
            s.op(Byte((op.vec.sub ? 0xd8 : 0xdc) + (sign ? 0x10 : 0) + size), 0, 1);
            s.op(0x74, 2, 0); // compare to the wrapping result
            s.qc(2, low);
            break;
        case N::SaturatedNarrow:
        case N::Narrow:
            s.load(0, op.rn);
            if (op.simd == N::SaturatedNarrow) {
                // UQXTN: all upper sub-lanes must be zero to fit. Turn an
                // overflowing low sub-lane into all ones before packing.
                s.copy(2, 0); s.shift(2, size+1, 8u << size, false);
                s.zero(1); s.op(size ? 0x76 : 0x75, 2, 1);
                s.qc(2, false);
                s.op(0x76, 1, 1); s.op(0xdf, 2, 1); s.op(0xeb, 0, 2);
            }
            s.narrow(size);
            if (q) {
                s.load(1, op.rd); s.op(0x6c, 1, 0); s.save(1, op.rd); return;
            }
            break;
        case N::ShiftLong:
            s.load_wide(0, op.rn, size, q, sign);
            s.shift(0, size + 1, op.shift, true);
            low = false; break;
        case N::ShiftLeft: case N::ShiftRight: case N::ShiftAcc:
            s.load(0, op.rn);
            s.element_shift(size, op.shift, op.simd == N::ShiftLeft, sign);
            if (op.simd == N::ShiftAcc) s.accumulate(op.rd, size);
            break;
        case N::Widen:
            if (op.vec.extended) s.load(0, op.rn);
            else s.load_wide(0, op.rn, size, q, sign);
            s.load_wide(1, op.rm, size, q, sign);
            s.add(0, 1, size + 1, op.vec.sub);
            low = false; break;
        case N::Mul: case N::MulAdd: case N::WideMul: case N::WideMulAdd: {
            const bool wide = op.simd == N::WideMul || op.simd == N::WideMulAdd;
            if (wide) { s.wide_mul(op.rn, op.rm, size, q, sign); low = false; }
            else { s.load(0, op.rn); s.mul(size, op.rm); }
            if (op.simd == N::MulAdd || op.simd == N::WideMulAdd) {
                if (op.vec.sub) {
                    s.load(1, op.rd); s.add(1, 0, size + wide, true); s.save(1, op.rd, low); return;
                }
                s.accumulate(op.rd, size + wide);
            }
            break;
        }
        case N::Min: case N::Max:
            s.load(0, op.rn);
            s.minmax(op.rm, size, op.simd == N::Max, sign); break;
    }
    s.save(0, op.rd, low);
}
} // namespace ob
