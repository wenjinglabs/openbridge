#pragma once
#include <xmmintrin.h>
#include <cstdint>

namespace ob {
// MXCSR has reserved high bits. STMXCSR cannot return the inactive marker.
struct FpControl {
    static constexpr unsigned inactive = ~0u;
    unsigned previous = inactive;
    unsigned defaults = 0x1f80;
};

// Install default rounding, gradual underflow and masked exceptions for a
// guest region. Restore the caller's exact control and sticky status bits.
class GuestFpEnv {
    FpControl control_;
    std::uint32_t& fpsr_;
public:
    GuestFpEnv(bool active, std::uint32_t& fpsr) noexcept : fpsr_(fpsr) {
        if (active) {
            control_.previous = _mm_getcsr();
            _mm_setcsr(control_.defaults);
        }
    }
    FpControl* control() noexcept { return &control_; }
    GuestFpEnv(const GuestFpEnv&) = delete;
    // MXCSR bit 1 is the x86 denormal operand flag. In gradual underflow
    // mode this isn't an ARM input-denormal exception. The other five
    // sticky flags are IOC, DZC, OFC, UFC, IXC in that order.
    static unsigned accrued() noexcept {
        const auto bits = _mm_getcsr();
        return (bits & 1u) | ((bits >> 1) & 0x1eu);
    }
    static void clear() noexcept { _mm_setcsr(0x1f80); }
    void flush() noexcept {
        if (control_.previous != FpControl::inactive) {
            fpsr_ |= accrued();
            clear();
        }
    }
    ~GuestFpEnv() {
        if (control_.previous != FpControl::inactive) {
            fpsr_ |= accrued();
            _mm_setcsr(control_.previous);
        }
    }
};
} // namespace ob
