#include "process.hpp"
#include "runtime.hpp"
#include <array>
#include <cstring>
#include <iostream>
#ifdef __ANDROID__
#include <android/api-level.h>
#endif

namespace {
using namespace ob;
using Mode = GuestProcess::Checkpoint;

void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

template<class F> void fault(Fault reason, F operation) {
    try { operation(); }
    catch (const AbiError& error) {
        if (std::string_view(error.what()) == describe(reason)) return;
        throw;
    }
    throw std::runtime_error("missing property fault");
}

void exercise(const std::filesystem::path& file, bool verify, Mode mode) {
    GuestProcess p(file, {}, verify, 100000, mode);
    const auto a = p.main_thread(), b = p.attach();
    std::array<Byte, 192> buffer{};
    const auto ptr = data_base;
    auto call = [&](std::string_view name, U64 x = 0, U64 y = 0, U64 z = 0, U64 budget = 100000) {
        const AbiValue args[]{AbiValue::integer(x), AbiValue::integer(y), AbiValue::integer(z)};
        return p.call(a, name, args, AbiType::U64, buffer, budget);
    };
    auto fill = [&](const char* name) {
        buffer.fill(42);
        std::memcpy(buffer.data(), name, std::strlen(name) + 1);
    };
    auto is = [&](std::size_t offset, const char* s) {
        return !std::memcmp(buffer.data() + offset, s, std::strlen(s) + 1);
    };

    fill("debug.opengale.missing.property");
    check(!call("property_find", ptr).value.lo, "missing property handle");
    check(!call("property_get", ptr, ptr + 96).value.lo && is(96, "") && buffer[97] == 42, "missing property");
    fill("ro.product.cpu.abi");
    const auto handle = call("property_find", ptr).value.lo;
    check(handle && call("property_find", ptr).value.lo == handle, "unstable property handle");
    const AbiValue arg[]{AbiValue::integer(handle)};
    check(p.call(b, "property_serial", arg, AbiType::U32).value.lo == (9u << 24), "shared property handle");
    check(call("property_get", ptr, ptr + 96).value.lo == 9 && is(96, "arm64-v8a") && buffer[106] == 42,
          "get ABI property");
    buffer.fill(42);
    check(call("property_read", handle, ptr, ptr + 32).value.lo == 9 && is(0, "ro.product.cpu.abi") &&
          is(32, "arm64-v8a") && buffer[42] == 42 && buffer[19] == 42, "legacy read");
    check(call("property_read", handle, 0, ptr).value.lo == 9 && is(0, "arm64-v8a"), "optional name");
    const auto saved = buffer;
    fault(Fault::Write, [&] { call("property_read", handle, ptr, ptr + buffer.size() - 9); });
    check(buffer == saved, "failed read committed name");
    fault(Fault::Read, [&] { call("property_find", ptr + buffer.size() - 1); });
    fault(Fault::Read, [&] { call("property_get", 0, ptr); });
    for (auto invalid : {U64(0), handle + 1, handle + 4, ptr, ~U64(0)})
        fault(Fault::Runtime, [&] { call("property_serial", invalid); });
    GuestProcess other(file);
    fault(Fault::Runtime, [&] { other.call(other.main_thread(), "property_serial", arg, AbiType::U32); });
    fault(Fault::Write, [&] { call("property_fault", 0); });
    fault(Fault::Read, [&] { call("property_fault", 1); });
    fault(Fault::Return, [&] { call("property_fault", 2, ptr); });
    fault(Fault::Runtime, [&] { call("property_check", 8); });
    const auto full = call("property_check", 7);
#ifdef __ANDROID__
    const auto sdk = U64(android_get_device_api_level());
#else
    constexpr U64 sdk = 36;
#endif
    check(full.value.lo == sdk, "nested property reads");
    for (U64 budget = 1; budget < full.steps; ++budget)
        fault(Fault::Budget, [&] { call("property_check", 7, 0, 0, budget); });
    check(call("property_check", 7, 0, 0, full.steps).value.lo == sdk && buffer == saved, "callback cleanup");
    if (!verify) check(call("property_area").value.lo != ~Word(0), "property area");
    p.detach(b);
    check(p.close().closed && other.close().closed, "property image cleanup");
}
} // namespace

void test_properties(const char* dir) {
    const auto file = std::filesystem::path(dir) / "libproperties.so";
    check(!ob::runtime::resolve("libc.so", "LIBC", "__system_property_read_callback"), "version mismatch");
    exercise(file, true, Mode::FullCopy);
    exercise(file, false, Mode::FullCopy);
    exercise(file, false, Mode::Journal);
    std::cout << "PASS: Android properties, persistent handles, 8 nested callbacks, budgets and rollback\n";
}
