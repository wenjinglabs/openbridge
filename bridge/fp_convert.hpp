#pragma once
#include "function.hpp"
#include <bit>

namespace ob::conversion {
// Scalar conversions at FPCR=0. Operate on significands to avoid out-of-range
// C++ casts, double rounding of unsigned 64-bit inputs and host FP side effects.
constexpr Word invalid = 1, inexact = 16;

inline U64 from_integer(U64 raw, unsigned bits, bool is_unsigned, unsigned scale, bool wide, Word& fpsr) noexcept {
    const U64 mask = bits == 64 ? ~U64(0) : ~Word(0);
    const bool negative = !is_unsigned && ((raw >> (bits - 1)) & 1);
    const U64 magnitude = (negative ? 0 - raw : raw) & mask;
    if (!magnitude) return 0;
    const unsigned frac = wide ? 52 : 23;
    const unsigned bias = wide ? 1023 : 127;
    const unsigned top = 63 - std::countl_zero(magnitude);
    U64 significand;
    if (top > frac) {
        const unsigned shift = top - frac;
        const U64 half = U64(1) << (shift - 1);
        const U64 tail = magnitude & (2 * half - 1);
        if (tail) fpsr |= inexact;
        significand = magnitude >> shift;
        significand += tail > half || (tail == half && (significand & 1));
    } else {
        significand = magnitude << (frac - top);
    }
    // All inputs fit a normal exponent, even with 64 fractional bits.
    // Adding the hidden bit here also handles a carry from rounding.
    const U64 exponent = top + bias - scale;
    const U64 sign = U64(negative) << (wide ? 63 : 31);
    return sign | (((exponent - 1) << frac) + significand);
}

inline U64 to_integer(U64 raw, unsigned bits, bool is_unsigned, unsigned scale, bool wide,
                      unsigned rounding, Word& fpsr) noexcept {
    const U64 mask = bits == 64 ? ~U64(0) : ~Word(0);
    const bool negative = (raw >> (wide ? 63 : 31)) & 1;
    const unsigned frac = wide ? 52 : 23;
    const unsigned max_exp = wide ? 2047 : 255;
    const unsigned exponent = unsigned(raw >> frac) & max_exp;
    const U64 hidden = U64(1) << frac;
    const U64 fraction = raw & (hidden - 1);
    const U64 limit = is_unsigned ? (negative ? 0 : mask) : (mask >> 1) + negative;
    auto saturate = [&] {
        fpsr |= invalid;
        return negative ? (0 - limit) & mask : limit;
    };
    if (exponent == max_exp) {
        if (!fraction) return saturate();
        fpsr |= invalid;
        return 0;
    }
    U64 magnitude = fraction | (exponent ? hidden : 0);
    if (!magnitude) return 0;
    const int power = int(exponent ? exponent : 1) - int(max_exp / 2) + int(scale) - int(frac);
    if (power >= 0) {
        if (power >= 64 || magnitude > (limit >> power)) return saturate();
        magnitude <<= power;
    } else {
        const unsigned shift = unsigned(-power);
        const U64 tail = shift >= 64 ? magnitude : magnitude & ((U64(1) << shift) - 1);
        const U64 half = shift >= 64 ? ~U64(0) : U64(1) << (shift - 1);
        magnitude = shift >= 64 ? 0 : magnitude >> shift;
        if (tail) {
            switch (rounding) {
                case 0: magnitude += tail > half || (tail == half && (magnitude & 1)); break;
                case 1: magnitude += !negative; break;
                case 2: magnitude += negative; break;
                case 3: break; // toward zero
                case 4: magnitude += tail >= half; break;
            }
        }
        if (magnitude > limit) return saturate();
        if (tail) fpsr |= inexact;
    }
    return negative ? (0 - magnitude) & mask : magnitude;
}
} // namespace ob::conversion
