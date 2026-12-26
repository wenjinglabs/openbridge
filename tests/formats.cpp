#include "process.hpp"
#include "runtime.hpp"
#include "../examples/format_cases.h"
#include <array>
#include <cstring>
#include <iostream>
#include <random>

namespace {
using namespace ob;
using Mode = GuestProcess::Checkpoint;

void check(bool ok, const char* why) {
    if (!ok) throw std::runtime_error(why);
}

template<class F> void reject(Fault fault, F run) {
    try { run(); } catch (const AbiError& error) {
        if (std::string_view(error.what()) == describe(fault)) return;
        throw;
    }
    throw std::runtime_error("expected a format fault");
}

int compare(GuestProcess& process) {
    std::mt19937 rng(41102);
    int samples = 0;
    for (unsigned which = 0; which < 9; ++which) {
#ifndef __ANDROID__
        if (which == 8) continue; // Android Bionic's %p and %#.0o differ from UCRT.
#endif
        for (int i = 0; i < 128; ++i) {
            const unsigned seed = i == 0 ? 0 : i == 1 ? ~Word(0) : Word(rng());
            const std::size_t cap = (i % 8 == 0) ? 0 : (i % 8 == 1) ? 1 : i % 3 ? 256 : rng() % 151;
            std::array<Byte, 272> guest, reference;
            guest.fill(0xa5);
            reference.fill(0xa5);
            const AbiValue args[]{AbiValue::integer(cap ? data_base : 0), AbiValue::integer(cap),
                                  AbiValue::integer(seed), AbiValue::integer(which)};
            const auto actual = process.call(process.main_thread(), "render", args, AbiType::I32, guest);
            const int n = render_case(cap ? reinterpret_cast<char*>(reference.data()) : nullptr, cap, seed, which);
            if (actual.value.lo != U64(n) || guest != reference) {
                std::cerr << "format=" << which << " seed=" << seed << " size=" << cap
                          << " length=" << actual.value.lo << " expected=" << n << '\n';
                if (cap) {
                    std::cerr << "actual: ";
                    std::cerr.write(reinterpret_cast<char*>(guest.data()), cap);
                    std::cerr << "\nexpected: ";
                    std::cerr.write(reinterpret_cast<char*>(reference.data()), cap);
                    std::cerr << '\n';
                }
                throw std::runtime_error("formatted output mismatch");
            }
            ++samples;
        }
    }
    return samples;
}

void edges(const std::filesystem::path& library, bool verify, Mode mode) {
    GuestProcess p(library, {}, verify, 100000, mode);
    std::array<Byte, 128> buffer;
    auto call = [&](std::string_view entry, U64 a, U64 b, U64 c = 0, U64 d = 0, U64 budget = 100000) {
        const AbiValue args[]{AbiValue::integer(a), AbiValue::integer(b), AbiValue::integer(c), AbiValue::integer(d)};
        return p.call(p.main_thread(), entry, args, AbiType::I32, buffer, budget);
    };
    auto fill = [&](const char* text) {
        buffer.fill(42);
        std::memcpy(buffer.data(), text, std::strlen(text)+1);
    };
    const auto ptr = data_base, end = ptr + buffer.size();
    for (int form = 0; form < 6; ++form) {
        fill("");
        auto result = call("checked_format", ptr, 7, 7, form);
        check(result.value.lo == 6 && !std::memcmp(buffer.data(), "arm-07", 7) && buffer[7] == 42, "checked print");
        if (form > 0 && form < 5) {
            auto before = buffer;
            reject(Fault::Fortify, [&] { call("checked_format", ptr, 7, 6, form); });
            check(before == buffer, "partial commit on bounds fault");
        }
        if (form == 1 || form == 3) {
            check(call("checked_format", ptr, 3, 3, form).value.lo == 6 && !std::memcmp(buffer.data(), "ar", 3),
                  "bounded FORTIFY truncation");
        }
        reject(Fault::Write, [&] { call("checked_format", end - 6, 7, 7, form); });
    }
    fill("%#.0o");
    check(call("custom_format", ptr+32, 8, ptr, 0).value.lo == 0 && !buffer[32], "Bionic zero octal");
    fill("%.3s");
    const auto before = buffer;
    const auto normal = call("custom_format", ptr+32, 8, ptr, end-3);
    check(normal.value.lo == 3 && !std::memcmp(buffer.data()+32, "***", 4), "precision at boundary");
    buffer = before;
    for (U64 budget = 1; budget < normal.steps; ++budget) {
        reject(Fault::Budget, [&] { call("custom_format", ptr+32, 8, ptr, end-3, budget); });
        check(buffer == before, "budget committed writes");
    }
    reject(Fault::Read, [&] { call("custom_format", ptr+32, 8, ptr, end-2); });
    fill("%1000000000s");
    reject(Fault::Budget, [&] { call("custom_format", ptr+32, 8, ptr, ptr); });
    fill("%n");
    reject(Fault::Fortify, [&] { call("custom_format", ptr+32, 8, ptr, ptr); });
    reject(Fault::Fortify, [&] { call("log_format", ptr, ptr); });
    fill("%s");
    reject(Fault::Read, [&] { call("log_format", ptr, end); });
    fill("bad:%");
    reject(Fault::Runtime, [&] { call("custom_format", ptr+32, 8, ptr, ptr); });
    fill("OBFmt");
    std::memcpy(buffer.data()+32, "guest", 6);
    check(call("test_log", ptr, ptr+32).value.lo == 0, "Android log proxy");
    check(p.close().closed, "close log graph");
}
} // namespace

void test_formats(const char* dir) {
    const auto file = std::filesystem::path(dir) / "liblogging.so";
    GuestProcess process(file);
    const int count = compare(process);
    check(process.close().closed, "close format library");
    edges(file, true, Mode::FullCopy);
    edges(file, false, Mode::Journal);
    check(!runtime::resolve("libc.so", "", "__android_log_write") &&
          !runtime::resolve("liblog.so", "LIBC", "__android_log_write") &&
          !runtime::resolve("liblog.so", "", "snprintf"), "wrong import provider");
    std::cout << "PASS: " << count << " formatted ARM64 calls vs native, logcat, va_list, FORTIFY and rollback\n";
}
