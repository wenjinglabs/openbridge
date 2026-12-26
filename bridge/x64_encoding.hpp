#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

namespace ob::x64 {
// Encode the ModRM and displacement only. RDX is the register bank base.
// Any REX prefix, including REX.R for R8 and above, belongs to the caller.
inline void state(std::vector<std::uint8_t>& out, unsigned reg, std::size_t offset) {
    const auto field = std::uint8_t(2 | ((reg & 7) << 3));
    if (!offset) {
        out.push_back(field);
    } else if (offset <= 127) {
        out.push_back(field | 0x40);
        out.push_back(std::uint8_t(offset));
    } else {
        out.push_back(field | 0x80);
        for (unsigned i = 0; i < 4; ++i) out.push_back(std::uint8_t(offset >> (8 * i)));
    }
}

// The midpoints of V0..15 and V16..31 live in callee-saved R14 and R15.
// Every lane is within one signed-byte displacement, including V31.b[15].
inline void vector_operand(std::vector<std::uint8_t>& out, unsigned xmm, unsigned v, unsigned lane_offset = 0) {
    const auto base = (v < 16) ? 6u : 7u;
    const auto offset = std::uint8_t((v & 15u) * 16u + lane_offset - 128u);
    out.push_back(std::uint8_t(base | (xmm << 3) | (offset ? 0x40 : 0)));
    if (offset) out.push_back(offset);
}

// 0F-map SSE instructions. Prefix (if present) precedes REX.B.
inline void vector_op(std::vector<std::uint8_t>& out, std::uint8_t prefix,
                      std::uint8_t opcode, unsigned xmm, unsigned v) {
    if (prefix) out.push_back(prefix);
    out.insert(out.end(), {0x41, 0x0f, opcode});
    vector_operand(out, xmm, v);
}
} // namespace ob::x64
