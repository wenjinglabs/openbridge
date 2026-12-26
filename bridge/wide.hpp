#pragma once
#include "block.hpp"
#include <bit>
#include <compare>

namespace ob {
// Portable high word of an unsigned 64 by 64 bit product, including MSVC.
inline U64 multiply_high(U64 a, U64 b) noexcept {
    const U64 a0 = Word(a), a1 = a >> 32, b0 = Word(b), b1 = b >> 32;
    const U64 middle = a1 * b0 + ((a0 * b0) >> 32);
    return a1 * b1 + (middle >> 32) + ((a0 * b1 + Word(middle)) >> 32);
}

struct Wide {
    U64 hi, lo;
    auto operator<=>(const Wide&) const = default;

    int top() const noexcept {
        return hi ? 127 - std::countl_zero(hi) : 63 - std::countl_zero(lo);
    }
    Wide operator+(Wide other) const noexcept {
        return {hi + other.hi + (lo + other.lo < lo), lo + other.lo};
    }
    Wide operator-(Wide other) const noexcept {
        return {hi - other.hi - (lo < other.lo), lo - other.lo};
    }
    Wide left(int n) const noexcept { // 0..127
        if (!n) return *this;
        if (n >= 64) return {lo << (n - 64), 0};
        return {(hi << n) | (lo >> (64 - n)), lo << n};
    }
    // Shift right and keep a sticky low bit for final rounding.
    Wide right_jam(int n) const noexcept {
        if (!n) return *this;
        if (n >= 128) return {0, U64((hi | lo) != 0)};
        if (n > 64) return {0, (hi >> (n - 64)) | (((hi << (128 - n)) | lo) != 0)};
        if (n == 64) return {0, hi | (lo != 0)};
        return {hi >> n, (hi << (64 - n)) | (lo >> n) | ((lo << (64 - n)) != 0)};
    }
};
} // namespace ob
