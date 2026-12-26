#include "runtime_internal.hpp"
#include <algorithm>
#include <bit>
#include <cerrno>
#include <cfenv>
#include <cmath>
#include <cstring>
#include <type_traits>
#include <xmmintrin.h>

namespace ob::runtime {
namespace {
// An import can be reached by a tail branch with no guest FP instructions.
// Keep host rounding, exception masks, sticky bits and errno out of the guest.
struct MathEnvironment {
    int error = errno;
    unsigned mxcsr = _mm_getcsr();
    std::fenv_t saved{};
    MathEnvironment() {
        std::fegetenv(&saved);
        std::fesetenv(FE_DFL_ENV);
        _mm_setcsr(0x1f80);
    }
    ~MathEnvironment() {
        std::fesetenv(&saved);
        _mm_setcsr(mxcsr);
        errno = error;
    }
    static Word flags() {
        const auto status = std::fetestexcept(FE_ALL_EXCEPT);
        return ((status & FE_INVALID) ? 1u : 0u) | ((status & FE_DIVBYZERO) ? 2u : 0u) |
               ((status & FE_OVERFLOW) ? 4u : 0u) | ((status & FE_UNDERFLOW) ? 8u : 0u) |
               ((status & FE_INEXACT) ? 16u : 0u);
    }
};

template<class T> using Bits = std::conditional_t<sizeof(T) == 4, Word, U64>;

template<class T> T arg(const Machine& s, unsigned n = 0) {
    return std::bit_cast<T>(Bits<T>(s.v[n].lo));
}

template<class T> void result(Machine& s, T value) {
    s.v[0] = {std::bit_cast<Bits<T>>(value), 0};
}

template<class T> std::span<Byte> destination(Machine& s, U64 address) {
    auto out = s.write(address, sizeof(T));
    if (out.empty()) fail(s, Fault::Write, address);
    return out;
}

template<class T, T(*Fn)(T)> void unary(Machine& s) {
    result(s, Fn(arg<T>(s)));
}

template<class T, T(*Fn)(T, T)> void binary(Machine& s) {
    result(s, Fn(arg<T>(s), arg<T>(s, 1)));
}

template<class T> void fused(Machine& s) {
    result(s, std::fma(arg<T>(s), arg<T>(s, 1), arg<T>(s, 2)));
}

template<class T> void scale(Machine& s) {
    result(s, std::scalbn(arg<T>(s), std::bit_cast<int>(Word(s.x[0]))));
}

template<class T> void scale_long(Machine& s) {
    // Bionic LP64 long is 64 bits even when the host is Windows LLP64.
    const auto exp = std::clamp<std::int64_t>(std::bit_cast<std::int64_t>(s.x[0]), -4096, 4096);
    result(s, std::scalbn(arg<T>(s), int(exp)));
}

template<class T> void exponent(Machine& s) {
    s.x[0] = Word(std::ilogb(arg<T>(s)));
}

template<class T> void integral(Machine& s) {
    s.x[0] = U64(std::llrint(arg<T>(s)));
}

template<class T> void nearest_away(Machine& s) {
    s.x[0] = U64(std::llround(arg<T>(s)));
}

template<class T> void fraction(Machine& s) {
    auto out = destination<int>(s, s.x[0]);
    if (out.empty()) return;
    int exp = 0;
    result(s, std::frexp(arg<T>(s), &exp));
    std::memcpy(out.data(), &exp, sizeof(exp));
}

template<class T> void split(Machine& s) {
    auto out = destination<T>(s, s.x[0]);
    if (out.empty()) return;
    T whole{};
    result(s, std::modf(arg<T>(s), &whole));
    std::memcpy(out.data(), &whole, sizeof(whole));
}

template<class T> void quotient(Machine& s) {
    auto out = destination<int>(s, s.x[0]);
    if (out.empty()) return;
    int quo = 0;
    result(s, std::remquo(arg<T>(s), arg<T>(s, 1), &quo));
    std::memcpy(out.data(), &quo, sizeof(quo));
}

template<class T> void pair(Machine& s) {
    auto sine = destination<T>(s, s.x[0]);
    if (sine.empty()) return;
    auto cosine = destination<T>(s, s.x[1]);
    if (cosine.empty()) return;
    T a, b;
#ifdef __ANDROID__
    if constexpr (sizeof(T) == 4) ::sincosf(arg<T>(s), &a, &b);
    else ::sincos(arg<T>(s), &a, &b);
#else
    a = std::sin(arg<T>(s));
    b = std::cos(arg<T>(s));
#endif
    std::memcpy(sine.data(), &a, sizeof(a));
    std::memcpy(cosine.data(), &b, sizeof(b));
}

struct Import {
    std::string_view name;
    void (*call)(Machine&);
};

#define MATH_UNARY(fn) {#fn, unary<double, ::fn>}, {#fn "f", unary<float, ::fn##f>}
#define MATH_BINARY(fn) {#fn, binary<double, ::fn>}, {#fn "f", binary<float, ::fn##f>}
#define MATH_PAIR(fn, impl) {#fn, impl<double>}, {#fn "f", impl<float>}
constexpr Import functions[] = {
    MATH_UNARY(acos), MATH_UNARY(asin), MATH_UNARY(atan), MATH_UNARY(cos), MATH_UNARY(sin),
    MATH_UNARY(tan), MATH_UNARY(acosh), MATH_UNARY(asinh), MATH_UNARY(atanh), MATH_UNARY(cosh),
    MATH_UNARY(sinh), MATH_UNARY(tanh), MATH_UNARY(exp), MATH_UNARY(exp2), MATH_UNARY(expm1),
    MATH_UNARY(log), MATH_UNARY(log10), MATH_UNARY(log1p), MATH_UNARY(log2), MATH_UNARY(logb),
    MATH_UNARY(sqrt), MATH_UNARY(cbrt), MATH_UNARY(fabs), MATH_UNARY(ceil), MATH_UNARY(floor),
    MATH_UNARY(trunc), MATH_UNARY(nearbyint), MATH_UNARY(round), MATH_UNARY(rint),
    MATH_UNARY(erf), MATH_UNARY(erfc),
    MATH_BINARY(atan2), MATH_BINARY(pow), MATH_BINARY(hypot), MATH_BINARY(fmod),
    MATH_BINARY(remainder), MATH_BINARY(fdim), MATH_BINARY(fmax), MATH_BINARY(fmin),
    MATH_BINARY(copysign), MATH_BINARY(nextafter),
    MATH_PAIR(fma, fused), MATH_PAIR(ldexp, scale), MATH_PAIR(scalbn, scale),
    MATH_PAIR(scalbln, scale_long), MATH_PAIR(frexp, fraction), MATH_PAIR(modf, split),
    MATH_PAIR(remquo, quotient), MATH_PAIR(sincos, pair), MATH_PAIR(ilogb, exponent),
    MATH_PAIR(lrint, integral), MATH_PAIR(lround, nearest_away),
    MATH_PAIR(llrint, integral), MATH_PAIR(llround, nearest_away),
};
#undef MATH_PAIR
#undef MATH_BINARY
#undef MATH_UNARY
static_assert(math_first + std::size(functions) <= slots);
} // namespace

U64 resolve_math(std::string_view library, std::string_view name) noexcept {
    // The NDK arm64 stub exports ldexp from libc and ldexpf from libm.
    if (library != (name == "ldexp" ? "libc.so" : "libm.so")) return 0;
    for (std::size_t i = 0; i < std::size(functions); ++i)
        if (functions[i].name == name) return base + (math_first + i) * 4;
    return 0;
}

void math_service(Machine& s, U64 index) {
    if (index >= std::size(functions)) return fail(s, Fault::Runtime, s.pc);
    MathEnvironment environment;
    functions[index].call(s);
    if (s.fault == Fault::None) s.fpsr |= MathEnvironment::flags();
}
} // namespace ob::runtime
