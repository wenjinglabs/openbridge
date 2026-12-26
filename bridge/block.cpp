#include "block.hpp"
#include <bit>

namespace ob {
Block::Block(std::span<const Word> words) {
    if (words.size() > max_words) throw DecodeError(max_words * 4, "block too large");
    code_.reserve(words.size());
    for (std::size_t i = 0; i < words.size(); ++i) {
        const Word w = words[i];
        const auto fail = [i](const char* reason) { throw DecodeError(i * 4, reason); };
        if (w == 0xd65f03c0) {
            if (i + 1 != words.size()) fail("data after RET");
            return;
        }
        const auto inst = decode(w, i * 4);
        if (inst.op != Op::Nop) code_.push_back(inst);
    }
    throw DecodeError(words.size() * 4, "missing final RET");
}

U64 Block::logical_mask(Word w, std::size_t offset) {
    const bool wide = (w >> 31) != 0;
    const auto fail = [offset](const char* reason) { throw DecodeError(offset, reason); };
    U64 mask = 0;
    // Logical immediate: replicate a run of set bits rotated within each element.
    const unsigned n = (w >> 22) & 1, imms = (w >> 10) & 63;
    const unsigned len = std::bit_width((n << 6) | (63 ^ imms));
    if ((!wide && n) || len < 2) fail("invalid or unsupported logical immediate");
    const unsigned width = 1u << (len - 1);
    const unsigned ones = (imms & (width - 1)) + 1;
    const unsigned rotate = (w >> 16) & (width - 1);
    if (ones == width) fail("reserved logical immediate");
    const U64 run = (U64(1) << ones) - 1;
    U64 bits = run >> rotate;
    if (rotate) bits |= run << (width - rotate);
    if (width < 64) bits &= (U64(1) << width) - 1;
    for (unsigned pos = 0; pos < 64; pos += width) mask |= bits << pos;
    return mask;
}

Block::Inst Block::decode(Word w, std::size_t offset) {
    const auto fail = [offset](const char* reason) { throw DecodeError(offset, reason); };
    // Baseline ARMv8 guest without FEAT_BTI or FEAT_PAuth. Accept the
    // backward-compatible HINT encodings emitted by NDK startup code.
    if (w == 0xd503201f || (w & ~Word(0xc0)) == 0xd503241f ||
        w == 0xd503233f || w == 0xd50323bf) return {};
    const unsigned rd = w & 31, rn = (w >> 5) & 31, rm = (w >> 16) & 31;
    const bool wide = (w >> 31) != 0;
    Inst inst{Op::Add, wide, rd, rn, rm, 0, 0, false};
    if ((w & 0x1f800000) == 0x12800000) {
        const unsigned kind = (w >> 29) & 3;
        const unsigned shift = ((w >> 21) & 3) * 16;
        if (kind == 1 || (!wide && shift >= 32)) fail("reserved move-wide encoding");
        inst.op = kind == 0 ? Op::MovN : kind == 2 ? Op::MovZ : Op::MovK;
        inst.imm = U64((w >> 5) & 0xffff) << shift;
        inst.mask = U64(0xffff) << shift;
        inst.lhs = rd;
        inst.immediate = true;
    } else if ((w & 0x1f800000) == 0x12000000 && ((w >> 29) & 3) != 3) {
        if (rd == 31) fail("SP not supported");
        inst.imm = logical_mask(w, offset);
        const auto kind = (w >> 29) & 3;
        inst.op = kind == 0 ? Op::And : kind == 1 ? Op::Orr : Op::Eor;
        inst.immediate = true;
    } else if ((w & 0x3f800000) == 0x11000000) {
        if (rd == 31 || rn == 31) fail("SP not supported");
        inst.op = (w & 0x40000000) ? Op::Sub : Op::Add;
        inst.imm = U64((w >> 10) & 4095) << ((w & 0x00400000) ? 12 : 0);
        inst.immediate = true;
    } else {
        // Shifted-register form with LSL #0 only. Register 31 is ZR here.
        switch (w & 0x7fe0fc00u) {
            case 0x0b000000: inst.op = Op::Add; break;
            case 0x4b000000: inst.op = Op::Sub; break;
            case 0x0a000000: inst.op = Op::And; break;
            case 0x2a000000: inst.op = Op::Orr; break;
            case 0x4a000000: inst.op = Op::Eor; break;
            default: fail("unsupported instruction");
        }
    }
    return rd == 31 ? Inst{} : inst;
}

void Block::interpret(Registers& state) const {
    for (const auto& inst : code_) interpret_one(state, inst);
}

void Block::interpret_one(Registers& state, const Inst& inst) {
    const auto read = [&](unsigned i) -> U64 { return i == 31 ? 0 : state[i]; };
    const U64 a = read(inst.lhs), b = inst.immediate ? inst.imm : read(inst.rhs);
    U64 result = 0;
    switch (inst.op) {
        case Op::Nop: return;
        case Op::MovZ: result = b; break;
        case Op::MovN: result = ~b; break;
        case Op::MovK: result = (a & ~inst.mask) | b; break;
        case Op::Add: result = a + b; break;
        case Op::Sub: result = a - b; break;
        case Op::And: result = a & b; break;
        case Op::Orr: result = a | b; break;
        case Op::Eor: result = a ^ b; break;
    }
    state[inst.dst] = inst.wide ? result : Word(result);
}
} // namespace ob
