#pragma once
#include "wide.hpp"
#include <algorithm>

namespace ob::fp {
// Finite, FPCR=0 operands. Keep all 106 product bits before adding, so
// cancellation and IEEE flags do not depend on the host libm algorithm.
template<class U>
struct Finite {
    static constexpr int fraction = sizeof(U) == 4 ? 23 : 52;
    static constexpr int bias = sizeof(U) == 4 ? 127 : 1023;
    static constexpr int minimum = 1 - bias;
    static constexpr U sign = U(1) << (sizeof(U) * 8 - 1);
    static constexpr U hidden = U(1) << fraction;
    static constexpr U infinity = sign - hidden;
    U64 mantissa;
    int exponent; // value = mantissa * 2^exponent, before applying sign

    explicit Finite(U bits) noexcept {
        const int field = int((bits & ~sign) >> fraction);
        exponent = std::max(field, 1) - bias - fraction;
        mantissa = (bits & (hidden - 1)) | (field ? hidden : 0);
    }

    static bool tiny_quotient(U a, U b) noexcept {
        // Nonzero finite operands at the smallest normal result.
        const Finite x(a), y(b);
        const int nx = std::countl_zero(x.mantissa), ny = std::countl_zero(y.mantissa);
        const int ex = x.exponent - nx, ey = y.exponent - ny + minimum;
        return ex == ey ? (x.mantissa << nx) < (y.mantissa << ny) : ex < ey;
    }

    static U multiply_add(U a, U b, U c, Word& flags) noexcept {
        U result_sign = (a ^ b) & sign;
        if (!(a & ~sign) || !(b & ~sign))
            return (c & ~sign) ? c : (c & result_sign);
        const Finite x(a), y(b), z(c);
        Wide product{multiply_high(x.mantissa, y.mantissa), x.mantissa * y.mantissa};
        const int p = product.top();
        int exponent = x.exponent + y.exponent + p;
        // Align to bit 126, reserving bit 127 for a carry. A shift that
        // could discard product bits requires an exponent gap of at least
        // 22. Such a sum cannot cancel down into the discarded bits.
        product = product.left(126 - p);
        if (z.mantissa) {
            Wide addend{0, z.mantissa};
            const int q = addend.top();
            const int e = z.exponent + q;
            addend = addend.left(126 - q);
            if (exponent >= e) addend = addend.right_jam(exponent - e);
            else {
                product = product.right_jam(e - exponent);
                exponent = e;
            }
            if ((c & sign) == result_sign) product = product + addend;
            else if (product < addend) {
                product = addend - product;
                result_sign ^= sign;
            } else product = product - addend;
        }
        const int top = product.top();
        if (top < 0) return 0; // exact cancellation, round-to-nearest
        exponent += top - 126;
        if (exponent > bias) {
            flags |= 0x14;
            return result_sign | infinity;
        }
        const int subnormal = std::max(0, minimum - exponent);
        const U64 bits = product.left(127 - top).right_jam(125 - fraction + subnormal).lo;
        const unsigned tail = unsigned(bits & 3); // guard and sticky
        U rounded = U(bits >> 2);
        if (tail) {
            flags |= subnormal ? 0x18 : 0x10;
            rounded += tail == 3 || (tail == 2 && (rounded & 1));
        }
        // Adding the leading bit handles both rounding carries and the
        // subnormal-to-normal boundary without a second rounding.
        const U magnitude = (U(std::max(minimum, exponent) - minimum) << fraction) + rounded;
        if (magnitude == infinity) flags |= 0x14;
        return result_sign | magnitude;
    }
};
} // namespace ob::fp
