#include "function.hpp"
#include "x64_encoding.hpp"
#include <bit>
#include <cstddef>

namespace ob {
static_assert(sizeof(Vector128) == 16 && std::endian::native == std::endian::little);

void Program::decode_neon(Instruction& op, Word word, std::size_t offset) {
    op.kind = Kind::Neon;
    op.vec = {};
    op.width = (word & 0x40000000) ? 16 : 8;
    const unsigned size = (word >> 22) & 3;
    const bool u = (word & 0x20000000) != 0;
    const Word binary = word & 0xbfa0fc00; // ignore Q, precision and register fields
    if (binary == 0x0e20d400 || binary == 0x0ea0d400 || binary == 0x2e20dc00 ||
        binary == 0x2e20fc00 || binary == 0x0e20cc00 || binary == 0x0ea0cc00) {
        const unsigned bytes = op.width;
        op.set_floating();
        op.width = (size & 1) ? 8 : 4;
        op.real.lanes = Byte(bytes / op.width);
        if (op.real.lanes == 1) throw DecodeError(offset, "reserved .1D FP arrangement");
        if (binary == 0x2e20dc00) op.fp = FloatOp::Mul;
        else if (binary == 0x2e20fc00) op.fp = FloatOp::Div;
        else if ((word & 0xfc00) == 0xd400) op.fp = (size & 2) ? FloatOp::Sub : FloatOp::Add;
        else {
            op.fp = (size & 2) ? FloatOp::Fms : FloatOp::Fma;
            op.addend = Byte(op.rd);
        }
        return;
    }
    if ((word & 0x9f20fc00) == 0x0e201c00) {
        // The U:size field selects AND, BIC, ORR, ORN, EOR, BSL, BIT or BIF.
        op.neon = static_cast<NeonOp>(size + (u ? 4 : 0));
        return;
    }
    if ((word & 0x9f20fc00) == 0x0e208400) {
        op.neon = u ? NeonOp::Sub : NeonOp::Add;
        op.vec.lane_log2 = Byte(size);
    } else if ((word & 0xbfe0fc00) == 0x0e000c00) {
        // DUP from Wn/Xn. The least significant set bit of imm5 sets lane size.
        op.neon = NeonOp::Dup;
        op.vec.lane_log2 = Byte(std::countr_zero(op.rm));
    } else {
        throw DecodeError(offset, "unsupported NEON instruction");
    }
    if (op.vec.lane_log2 > 3 || (op.vec.lane_log2 == 3 && op.width == 8))
        throw DecodeError(offset, "reserved NEON arrangement");
}

void Program::interpret_neon(Machine& s, const Instruction& op) noexcept {
    // Compute both halves before writing, including when Rd aliases a source.
    auto half = [&](U64 d, U64 a, U64 b) -> U64 {
        switch (op.neon) {
            case NeonOp::And: return a & b;
            case NeonOp::Bic: return a & ~b;
            case NeonOp::Orr: return a | b;
            case NeonOp::Orn: return a | ~b;
            case NeonOp::Eor: return a ^ b;
            case NeonOp::Bsl: return (d & a) | (~d & b);
            case NeonOp::Bit: return (b & a) | (~b & d);
            case NeonOp::Bif: return (b & d) | (~b & a);
            default: break;
        }
        const unsigned bits = 8u << op.vec.lane_log2;
        const U64 mask = ~U64(0) >> (64 - bits);
        const U64 source = op.rn == 31 ? 0 : s.x[op.rn];
        U64 result = 0;
        for (unsigned pos = 0; pos < 64; pos += bits) {
            const U64 x = a >> pos, y = b >> pos;
            const U64 value = op.neon == NeonOp::Dup ? source : (op.neon == NeonOp::Add ? x + y : x - y);
            result |= (value & mask) << pos;
        }
        return result;
    };
    const auto& a = s.v[op.rn];
    const auto& b = s.v[op.rm];
    auto& d = s.v[op.rd];
    d = {half(d.lo, a.lo, b.lo), op.width == 16 ? half(d.hi, a.hi, b.hi) : 0};
}

// Only volatile XMM0..1. V registers have aligned backing even if the
// original guest loads used unaligned addresses.
bool NativeFunction::emit_neon(std::vector<Byte>& out, const Program::Instruction& op, unsigned cached) {
    using N = Program::NeonOp;
    auto bytes = [&](std::initializer_list<Byte> b) { out.insert(out.end(), b); };
    auto load = [&](unsigned xmm, unsigned reg) {
        if (xmm || cached != reg) x64::vector_op(out, 0, 0x28, xmm, reg);
    };
    if (op.neon == N::Dup) {
        if (op.rn == 31) {
            bytes({0x66, 0x0f, 0xef, 0xc0}); // pxor xmm0,xmm0
        } else {
            bytes({0xf3, 0x0f, 0x7e}); // movq xmm0,[rdx+Xn]
            x64::state(out, 0, op.rn * 8);
            if (op.vec.lane_log2 == 3) bytes({0x66, 0x0f, 0x6c, 0xc0}); // punpcklqdq
            else {
                if (op.vec.lane_log2 == 0) bytes({0x66, 0x0f, 0x60, 0xc0}); // punpcklbw
                if (op.vec.lane_log2 <= 1) bytes({0xf2, 0x0f, 0x70, 0xc0, 0}); // pshuflw
                bytes({0x66, 0x0f, 0x70, 0xc0, 0}); // pshufd
            }
        }
    } else if (op.neon == N::Bsl || op.neon == N::Bit || op.neon == N::Bif) {
        // Select using ((yes ^ no) & mask) ^ no.
        load(0, op.neon == N::Bif ? op.rd : op.rn);
        load(1, op.neon == N::Bsl ? op.rm : (op.neon == N::Bit ? op.rd : op.rn));
        bytes({0x66, 0x0f, 0xef, 0xc1});
        x64::vector_op(out, 0x66, 0xdb, 0, op.neon == N::Bsl ? op.rd : op.rm);
        bytes({0x66, 0x0f, 0xef, 0xc1});
    } else if (op.neon == N::Orn) {
        bytes({0x66, 0x0f, 0x76, 0xc0}); // all ones
        x64::vector_op(out, 0x66, 0xef, 0, op.rm);
        x64::vector_op(out, 0x66, 0xeb, 0, op.rn);
    } else if (op.rn == op.rm && (op.neon == N::Orr || op.neon == N::And)) {
        if (op.rd == op.rn && op.width == 16) return cached == op.rn;
        load(0, op.rn);
    } else if (op.rn == op.rm && (op.neon == N::Eor || op.neon == N::Bic || op.neon == N::Sub)) {
        bytes({0x0f, 0x57, 0xc0}); // xorps xmm0,xmm0
    } else {
        const bool swap = op.neon == N::Bic || (op.neon != N::Sub && cached == op.rm);
        load(0, swap ? op.rm : op.rn);
        constexpr Byte add[] = {0xfc, 0xfd, 0xfe, 0xd4};
        constexpr Byte sub[] = {0xf8, 0xf9, 0xfa, 0xfb};
        Byte opcode;
        switch (op.neon) {
            case N::Add: opcode = add[op.vec.lane_log2]; break;
            case N::Sub: opcode = sub[op.vec.lane_log2]; break;
            case N::And: opcode = 0xdb; break; // pand
            case N::Bic: opcode = 0xdf; break; // pandn
            case N::Orr: opcode = 0xeb; break; // por
            case N::Eor: opcode = 0xef; break; // pxor
            default: throw std::logic_error("invalid NEON operation");
        }
        x64::vector_op(out, 0x66, opcode, 0, swap ? op.rn : op.rm);
    }
    if (op.width == 8) bytes({0xf3, 0x0f, 0x7e, 0xc0}); // movq xmm0,xmm0 clears high half
    x64::vector_op(out, 0, 0x29, 0, op.rd);
    return true;
}
} // namespace ob
