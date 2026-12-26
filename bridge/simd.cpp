#include "function.hpp"
#include <algorithm>
#include <bit>
#include <cstring>

namespace ob {
namespace {
U64 broadcast(U64 lane, unsigned bits) {
    for (; bits < 64; bits *= 2) lane |= lane << bits;
    return lane;
}

// Decode the immediate once. MOVI .2D encodes a mask per byte, unlike the
// shifted byte in the halfword and word forms.
U64 expand(unsigned mode, bool inv, U64 imm) {
    if (mode == 15) {
        const unsigned bits = inv ? 64 : 32, frac = inv ? 52 : 23;
        const U64 exp = ((imm & 64) ? (inv ? 0x3fc : 0x7c) : (inv ? 0x400 : 0x80)) | ((imm >> 4) & 3);
        return broadcast(((imm >> 7) << (bits - 1)) | (exp << frac) | ((imm & 15) << (frac - 4)), bits);
    }
    if (mode == 14) {
        if (!inv) return broadcast(imm, 8);
        U64 mask = 0;
        for (int i = 0; i < 8; ++i) if (imm & (U64(1) << i)) mask |= U64(255) << (i * 8);
        return mask;
    }
    if (mode < 8) imm = broadcast(imm << (8 * (mode >> 1)), 32);
    else if (mode < 12) imm = broadcast(imm << (8 * ((mode - 8) >> 1)), 16);
    else {
        const unsigned shift = mode == 12 ? 8 : 16;
        imm = broadcast((imm << shift) | ((U64(1) << shift) - 1), 32);
    }
    return inv ? ~imm : imm;
}
} // namespace

bool Program::decode_simd(Instruction& op, Word w, std::size_t offset) {
    op.vec = {};
    using N = SimdOp;
    if ((w & 0xfffffc00) == 0x5ef1b800) {
        op.simd = N::PairSum;
        return true;
    }
    if ((w & 0x9e000000) != 0x0e000000) return false;
    const bool q = w & 0x40000000, u = w & 0x20000000;
    const unsigned size = (w >> 22) & 3;
    const Word copy = w & 0xbfe0fc00;
    if ((w & 0xbfe08400) == 0x2e000000) {
        op.simd = N::Window; // EXT, concatenated vector byte window
        op.shift = Byte((w >> 11) & 15);
        if (!q && op.shift >= 8) throw DecodeError(offset, "reserved EXT byte offset");
    } else if ((w & 0x9ff80c00) == 0x0f000400) {
        const unsigned mode = (w >> 12) & 15;
        if (mode == 15 && u && !q) throw DecodeError(offset, "reserved .1D floating constant");
        op.simd = (mode < 12 && (mode & 1)) ? (u ? N::AndMask : N::OrMask) : N::Constant;
        op.imm = expand(mode, u, (((w >> 16) & 7) << 5) | op.rn);
    } else if (copy == 0x0e003c00 || copy == 0x0e002c00 || copy == 0x0e000400 ||
               (w & 0xffe0fc00) == 0x4e001c00 || (w & 0xffe08400) == 0x6e000400) {
        if (!(op.rm & 15)) throw DecodeError(offset, "reserved SIMD lane");
        op.vec.lane_log2 = Byte(std::countr_zero(op.rm));
        op.shift = (op.rm >> (op.vec.lane_log2 + 1)) << op.vec.lane_log2; // lane offset in bytes
        if (u) {
            op.simd = N::Copy;
            op.vec.extension = (((w >> 11) & 15) >> op.vec.lane_log2) << op.vec.lane_log2;
        } else if (copy == 0x0e001c00) op.simd = N::Insert;
        else if (copy == 0x0e000400) {
            if (!q && op.vec.lane_log2 == 3) throw DecodeError(offset, "reserved .1D duplication");
            op.simd = N::Dup;
        } else {
            op.simd = N::Extract;
            op.vec.signed_value = copy == 0x0e002c00;
            if (op.vec.signed_value ? op.vec.lane_log2 >= (q ? 3u : 2u) : (op.vec.lane_log2 == 3) != q)
                throw DecodeError(offset, "reserved SIMD extraction");
        }
    } else if ((w & 0x9f800400) == 0x0f000400 && (w & 0x00780000)) {
        const unsigned imm = (w >> 16) & 127;
        const unsigned lane = std::bit_width(imm) - 4;
        const unsigned bits = 8u << lane;
        const unsigned opcode = (w >> 11) & 31;
        if (opcode == 0 || opcode == 2) op.simd = opcode ? N::ShiftAcc : N::ShiftRight;
        else if (opcode == 10 && !u) op.simd = N::ShiftLeft;
        else if (opcode == 20) op.simd = N::ShiftLong;
        else return false;
        if (lane == 3 && (!q || op.simd == N::ShiftLong))
            throw DecodeError(offset, "reserved SIMD shift");
        op.vec.signed_value = !u;
        op.shift = Byte(opcode < 10 ? bits * 2 - imm : imm - bits);
        op.vec.lane_log2 = Byte(lane);
    } else if ((w & 0x9f3ffc00) == 0x0e214800 || (w & 0xbf3ffc00) == 0x2e212800) {
        if (size == 3) throw DecodeError(offset, "reserved saturating narrow arrangement");
        op.simd = N::SaturatedNarrow;
        op.vec.extended = bool(w & 0x2000); // SQXTUN, signed source and unsigned result
        op.vec.signed_value = !u || op.vec.extended;
        op.vec.lane_log2 = Byte(size);
    } else if ((w & 0x9f3fbc00) == 0x0e202800) {
        if (size == 3) throw DecodeError(offset, "reserved pairwise widening arrangement");
        op.simd = N::PairLong;
        op.vec.signed_value = !u;
        op.vec.extended = bool(w & 0x4000); // ADALP accumulates into the old destination
        op.vec.lane_log2 = Byte(size);
    } else if ((w & 0x9f20dc00) == 0x0e200c00 || (w & 0xbf20fc00) == 0x0e20bc00) {
        if (size == 3 && !q) throw DecodeError(offset, "reserved single lane arrangement");
        op.simd = (w & 0x8000) ? N::PairAdd : N::Saturated;
        op.vec.sub = bool(w & 0x2000);
        op.vec.signed_value = !u;
        op.vec.lane_log2 = Byte(size);
    } else if ((w & 0xbf3ffc00) == 0x0e212800) {
        if (size == 3) throw DecodeError(offset, "reserved XTN arrangement");
        op.simd = N::Narrow;
        op.vec.lane_log2 = Byte(size);
    } else {
        switch (w & 0x9f20fc00) {
            case 0x0e209c00:
                if (u) return false; // polynomial multiply
                op.simd = N::Mul; break;
            case 0x0e209400: op.simd = N::MulAdd; op.vec.sub = u; break;
            case 0x0e206400: op.simd = N::Max; break;
            case 0x0e206c00: op.simd = N::Min; break;
            case 0x0e200000: case 0x0e201000: case 0x0e202000: case 0x0e203000:
                op.simd = N::Widen;
                op.vec.extended = (w & 0x1000) != 0; // W: first operand is already wide
                op.vec.sub = (w & 0x2000) != 0;
                break;
            case 0x0e20c000: op.simd = N::WideMul; break;
            case 0x0e208000: case 0x0e20a000:
                op.simd = N::WideMulAdd; op.vec.sub = (w & 0x2000) != 0; break;
            default: return false;
        }
        if (size == 3) throw DecodeError(offset, "reserved SIMD arithmetic arrangement");
        op.vec.signed_value = !u;
        op.vec.lane_log2 = Byte(size);
    }
    op.width = q ? 16 : 8;
    return true;
}

void Program::shift_lanes(Machine* state, const Instruction* op) noexcept {
    using Bytes = std::array<Byte, 16>;
    const auto values = std::bit_cast<Bytes>(state->v[op->rn]);
    const auto counts = std::bit_cast<Bytes>(state->v[op->rm]);
    const unsigned n = 1u << op->vec.lane_log2;
    Bytes result{};
    const U64 sign = U64(1) << (n * 8 - 1);
    for (unsigned i = 0; i < op->width; i += n) {
        U64 value = 0;
        std::memcpy(&value, values.data() + i, n);
        const int amount = std::bit_cast<std::int8_t>(counts[i]);
        if (amount >= 0) value = amount < 64 ? value << amount : 0;
        else if (!op->vec.signed_value) value = amount > -64 ? value >> -amount : 0;
        else {
            const auto extended = std::bit_cast<std::int64_t>((value ^ sign) - sign);
            value = U64(extended >> (-amount < 64 ? -amount : 63));
        }
        std::memcpy(result.data() + i, &value, n);
    }
    state->v[op->rd] = std::bit_cast<Vector128>(result);
}

void Program::saturate(Machine* state, const Instruction* op) noexcept {
    interpret_simd(*state, *op);
}

void Program::interpret_simd(Machine& s, const Instruction& op) noexcept {
    using N = SimdOp;
    using Bytes = std::array<Byte, 16>;
    const auto a = std::bit_cast<Bytes>(s.v[op.rn]);
    const auto b = std::bit_cast<Bytes>(s.v[op.rm]);
    const auto d = std::bit_cast<Bytes>(s.v[op.rd]);
    Bytes out{};
    const unsigned n = 1u << op.vec.lane_log2;
    auto get = [](const Bytes& src, unsigned pos, unsigned count, bool sign = false) {
        U64 value = 0;
        std::memcpy(&value, src.data() + pos, count);
        const U64 high = sign ? U64(1) << (count * 8 - 1) : 0;
        return (value ^ high) - high;
    };
    auto put = [&](unsigned pos, unsigned count, U64 value) {
        std::memcpy(out.data() + pos, &value, count);
    };
    const unsigned start = op.width == 16 ? 8 : 0;
    switch (op.simd) {
        case N::Constant: case N::AndMask: case N::OrMask:
            for (unsigned i = 0; i < op.width; i += 8) {
                U64 val = op.imm;
                if (op.simd == N::AndMask) val &= get(d, i, 8);
                if (op.simd == N::OrMask) val |= get(d, i, 8);
                put(i, 8, val);
            }
            break;
        case N::Extract:
            if (op.rd != 31) {
                const U64 x = get(a, op.shift, n, op.vec.signed_value);
                s.x[op.rd] = op.width == 8 ? Word(x) : x;
            }
            return;
        case N::Insert: case N::Copy:
            out = d;
            put(op.shift, n, op.simd == N::Insert ? (op.rn == 31 ? 0 : s.x[op.rn]) : get(a, op.vec.extension, n));
            break;
        case N::Dup:
            for (unsigned i = 0; i < op.width; i += n) put(i, n, get(a, op.shift, n));
            break;
        case N::PairSum: put(0, 8, get(a, 0, 8) + get(a, 8, 8)); break;
        case N::Window:
            std::memcpy(out.data(), a.data() + op.shift, op.width - op.shift);
            std::memcpy(out.data() + (op.width - op.shift), b.data(), op.shift);
            break;
        case N::PairAdd:
            for (unsigned i = 0; i < op.width; i += 2*n) {
                put(i/2, n, get(a, i, n) + get(a, i+n, n));
                put((op.width+i)/2, n, get(b, i, n) + get(b, i+n, n));
            }
            break;
        case N::PairLong:
            for (unsigned i = 0; i < op.width; i += 2*n) {
                U64 sum = get(a, i, n, op.vec.signed_value) + get(a, i+n, n, op.vec.signed_value);
                if (op.vec.extended) sum += get(d, i, 2*n);
                put(i, 2*n, sum);
            }
            break;
        case N::SaturatedNarrow: {
            const U64 max = (U64(1) << (n * 8)) - 1;
            if (start) put(0, 8, get(d, 0, 8));
            for (unsigned i = 0; i < 8; i += n) {
                const U64 x = get(a, 2*i, 2*n, op.vec.signed_value);
                U64 value = x;
                if (!op.vec.signed_value) value = std::min(x, max);
                else {
                    const auto low = op.vec.extended ? 0 : -std::int64_t(max/2) - 1;
                    const auto high = std::int64_t(op.vec.extended ? max : max/2);
                    value = U64(std::clamp(std::bit_cast<std::int64_t>(x), low, high));
                }
                if (x != value) s.fpsr |= Machine::fpsr_qc;
                put(start+i, n, value);
            }
            break;
        }
        case N::Saturated: {
            const U64 sign = U64(1) << (8*n - 1), mask = (sign - 1) | sign;
            for (unsigned i = 0; i < op.width; i += n) {
                const U64 x = get(a, i, n), y = get(b, i, n);
                U64 value = op.vec.sub ? x - y : x + y;
                // Detect signed overflow by the sign bits. Never do overflowing
                // signed arithmetic even for the two 64-bit lanes.
                const bool same = !((x ^ y) & sign);
                if (op.vec.signed_value && same != op.vec.sub && ((x ^ value) & sign)) {
                    value = (x & sign) ? sign : sign - 1;
                    s.fpsr |= Machine::fpsr_qc;
                } else if (!op.vec.signed_value && (op.vec.sub ? x < y : x > mask-y)) {
                    value = op.vec.sub ? 0 : mask;
                    s.fpsr |= Machine::fpsr_qc;
                }
                put(i, n, value);
            }
            break;
        }
        case N::Narrow:
            if (start) put(0, 8, get(d, 0, 8));
            for (unsigned i = 0; i < 8; i += n) put(start + i, n, get(a, 2 * i, n));
            break;
        case N::ShiftLong: case N::Widen: case N::WideMul: case N::WideMulAdd:
            for (unsigned i = 0; i < 8; i += n) {
                const U64 x = op.vec.extended ? get(a, 2 * i, 2 * n) : get(a, start + i, n, op.vec.signed_value);
                const U64 y = get(b, start + i, n, op.vec.signed_value);
                U64 val = x * y;
                if (op.simd == N::ShiftLong) val = x << op.shift;
                if (op.simd == N::Widen) val = op.vec.sub ? x - y : x + y;
                if (op.simd == N::WideMulAdd) val = get(d, 2 * i, 2 * n) + (op.vec.sub ? U64(0) - val : val);
                put(2 * i, 2 * n, val);
            }
            break;
        default:
            for (unsigned i = 0; i < op.width; i += n) {
                const U64 x = get(a, i, n, op.vec.signed_value), y = get(b, i, n, op.vec.signed_value);
                U64 val = x * y;
                if (op.simd == N::MulAdd) val = get(d, i, n) + (op.vec.sub ? U64(0) - val : val);
                if (op.simd == N::Min || op.simd == N::Max) {
                    const bool less = op.vec.signed_value ? std::int64_t(x) < std::int64_t(y) : x < y;
                    val = less == (op.simd == N::Min) ? x : y;
                }
                if (op.simd == N::ShiftRight || op.simd == N::ShiftAcc) {
                    if (op.vec.signed_value) val = U64(std::int64_t(x) >> (op.shift == 64 ? 63 : op.shift));
                    else val = op.shift == 64 ? 0 : x >> op.shift;
                    if (op.simd == N::ShiftAcc) val += get(d, i, n);
                }
                if (op.simd == N::ShiftLeft) val = x << op.shift;
                put(i, n, val);
            }
    }
    s.v[op.rd] = std::bit_cast<Vector128>(out);
}
} // namespace ob
