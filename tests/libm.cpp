#include "process.hpp"
#include "runtime.hpp"
#include "../examples/math_cases.h"
#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <iostream>
#include <random>
#include <xmmintrin.h>

namespace {
using namespace ob;
using Mode = GuestProcess::Checkpoint;
using AV = AbiValue;

void check(bool ok, const char* why) {
    if (!ok) throw std::runtime_error(why);
}

template<class T> bool same(T a, T b) {
    return (std::isnan(a) && std::isnan(b)) || std::memcmp(&a, &b, sizeof(T)) == 0;
}

void compare(GuestProcess& process) {
    std::mt19937 rng(41206);
    auto real = [&] { return double(int(rng() % 8193) - 4096) / 512.; };
    constexpr double fixed[]{0., -0., .25, -.25, .5, -.5, .75, -.75, 1., -1., 2.5, -3.5,
                             1.0625, -1.0625, 3.141592653589793, -6.283185307179586};
    for (unsigned i = 0; i < 256; ++i) {
        const auto x = i < std::size(fixed) ? fixed[i] : real();
        const auto y = i % 2 ? -(.01 + std::abs(real())) : (.01 + std::abs(real()));
        const auto z = real();
        const auto a = float(i < std::size(fixed) ? fixed[i] : real());
        const auto b = float(.01 + std::abs(real()));
        const auto c = float(real());
        const auto n = int(rng() % 81) - 40;
        MathOutput host{}, guest{};
        probe_all(&host, x, y, z, a, b, c, n);
        std::array<Byte, sizeof(guest) + 16> bytes;
        bytes.fill(0xc7);
        const AV args[]{AV::integer(data_base+8), AV::floating(x), AV::floating(y), AV::floating(z),
                        AV::floating(a), AV::floating(b), AV::floating(c), AV::integer(n)};
        process.call(process.main_thread(), "guest_math", args, AbiType::Void, bytes);
        check(std::all_of(bytes.begin(), bytes.begin()+8, [](auto v){return v == 0xc7;}) &&
              std::all_of(bytes.end()-8, bytes.end(), [](auto v){return v == 0xc7;}), "libm output bounds");
        std::memcpy(&guest, bytes.data()+8, sizeof(guest));
        for (unsigned k = 0; k < std::size(host.wide); ++k) {
            if (!same(guest.wide[k], host.wide[k]) || !same(guest.narrow[k], host.narrow[k])) {
                std::cerr << "case=" << i << " slot=" << k << std::hexfloat
                          << " double " << guest.wide[k] << " vs " << host.wide[k]
                          << " float " << guest.narrow[k] << " vs " << host.narrow[k] << "\n";
                throw std::runtime_error("different floating result");
            }
        }
        check(!std::memcmp(guest.extra, host.extra, sizeof(host.extra)), "libm integer outputs");
        check(!std::memcmp(guest.rounded, host.rounded, sizeof(host.rounded)), "libm LP64 results");
    }
}

void edges(const std::filesystem::path& path, bool verify, Mode mode) {
    GuestProcess process(path, {}, verify, 100000, mode);
    std::array<Byte, 32> bytes;
    bytes.fill(0xe7);
    const auto end = data_base + bytes.size();
    auto call = [&](const char* name, std::initializer_list<AV> args, AbiType ret = AbiType::F64,
                    U64 budget = 10000) {
        return process.call(process.main_thread(), name, args, ret, bytes, budget).value.lo;
    };
    auto rejects = [&](const char* name, std::initializer_list<AV> args, AbiType ret = AbiType::F64,
                       Fault expected = Fault::Write, U64 budget = 10000) {
        const auto before = bytes;
        try {
            call(name, args, ret, budget);
        } catch (const AbiError& e) {
            if (std::string_view(e.what()) != describe(expected)) throw;
            check(bytes == before, "libm partial output on failure");
            return;
        }
        throw std::runtime_error("missing libm error");
    };
    auto f = [](double x){ return AV::floating(x); };
    auto i = [](U64 x){ return AV::integer(x); };
    rejects("guest_sincos", {f(0.7), i(end-8), i(end-7)}, AbiType::Void);
    rejects("guest_sincos", {f(0.7), i(0), i(end-8)}, AbiType::Void);
    rejects("guest_fraction", {f(0.7), i(end-3)});
    rejects("guest_remainder", {f(2.3), f(0.7), i(0)});
    rejects("guest_split", {f(-3.25), i(end-7)});
    rejects("guest_tail", {f(.25)}, AbiType::F64, Fault::Budget, 1);
    check(std::bit_cast<double>(call("guest_split", {f(-3.25), i(data_base+1)})) == -.25, "modf fraction");
    double whole;
    std::memcpy(&whole, bytes.data()+1, sizeof(whole));
    check(whole == -3. && bytes[0] == 0xe7 && bytes[9] == 0xe7, "misaligned modf");
    call("guest_sincos", {f(0), i(end-16), i(end-8)}, AbiType::Void);
    double pair[2];
    std::memcpy(pair, bytes.data()+16, sizeof(pair));
    check(pair[0] == 0 && pair[1] == 1, "sincos pointer outputs");
    check(std::isinf(std::bit_cast<double>(call("guest_scale", {f(1.), i(U64(1)<<40)}))), "scalbln LP64");
    check(std::bit_cast<double>(call("guest_scale", {f(1.), i(0-(U64(1)<<40))})) == 0., "scalbln underflow");
    check(call("guest_long", {f(8589934592.5)}, AbiType::I64) == 8589934593ull, "lround LP64");

    struct Case { double arg; int op; Word expected; };
    const Case cases[]{{-1., 0, 1}, {0., 1, 2}, {1000., 2, 20}, {-1000., 2, 24}, {2., 3, 16}, {4., 3, 0}};
    for (const auto& test : cases) {
        const auto status = call("guest_status", {f(test.arg), AV::integer(test.op)}, AbiType::U32);
        if (status != (Machine::fpsr_qc | test.expected)) {
            std::cerr << "arg=" << test.arg << " op=" << test.op << " fpsr=" << status << "\n";
            throw std::runtime_error("libm FPSR and guest errno");
        }
    }
    const auto original = _mm_getcsr();
    const auto control = 0xbfc5u;
    _mm_setcsr(control);
    errno = 77;
    const auto result = call("guest_tail", {f(-0.)});
    const auto host_errno = errno;
    const auto restored = _mm_getcsr();
    _mm_setcsr(original);
    check(result == (1ull << 63) && restored == control && host_errno == 77, "host environment and negative zero");
    check(process.close().closed, "close math graph");
}
} // namespace

void test_math(const char* dir) {
    const auto path = std::filesystem::path(dir) / "libmathcases.so";
    GuestProcess process(path);
    compare(process);
    check(process.close().closed, "close math library");
    edges(path, true, Mode::FullCopy);
    edges(path, false, Mode::Journal);
    check(runtime::resolve("libc.so", "LIBC", "ldexp") && runtime::resolve("libm.so", "LIBC", "ldexpf") &&
          !runtime::resolve("libm.so", "LIBC", "ldexp") && !runtime::resolve("libc.so", "LIBC", "sinf") &&
          !runtime::resolve("libm.so", "", "sinf") && !runtime::resolve("libm.so", "LIBC", "memcpy"),
          "wrong math provider");
    std::cout << "PASS: 27648 ARM64 math calls vs native, LP64, FPSR, errno, output pointers and rollback\n";
}
