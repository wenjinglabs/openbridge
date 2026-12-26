#include "process.hpp"
#include "runtime.hpp"
#include <array>
#include <iostream>

namespace {
using namespace ob;
void check(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}
template<class Error = AbiError, class F> void reject(F operation) {
    try { operation(); } catch (const Error&) { return; }
    throw std::runtime_error("runtime operation should have failed");
}

void services(const std::filesystem::path& file, bool verify) {
    GuestProcess p(file, {}, verify);
    const auto main = p.main_thread(), other = p.attach();
    using Bytes = std::array<Byte, 16>;
    Bytes buffer{1, 2, 3, 0, 1, 3, 4, 0};
    const U64 ptr = data_base;
    auto call = [&](std::string_view name, U64 x = 0, U64 y = 0, U64 z = 0, U64 budget = 2048) {
        const AbiValue args[]{AbiValue::integer(x), AbiValue::integer(y), AbiValue::integer(z)};
        return p.call(main, name, args, AbiType::U64, buffer, budget).value.lo;
    };
    check(call("fork_support") == 38, "fork support");
    check(call("length", ptr) == 3 && call("bounded", ptr, 2) == 2, "length");
    check(call("bounded", 0, 0) == 0 && call("find_byte", 0, 0, 0) == 0, "empty input");
    check(call("find_byte", ptr, 3, 4) == ptr+2 && !call("find_byte", ptr, 4, 4), "memchr");
    check(Word(call("compare_bytes", ptr, ptr+4, 4)) == ~Word(0), "memcmp signed result");
    check(call("copy_bytes", ptr+8, ptr, 4) == ptr+8 && !call("compare_bytes", ptr+8, ptr, 4), "copy");
    check(call("move_bytes", ptr+1, ptr, 4) == ptr+1 && buffer[1] == 1 && buffer[3] == 3, "move");
    check(call("fill_bytes", ptr+4, 0x1fd, 12) == ptr+4 && buffer.back() == 253, "fill");
    const auto original = buffer;
    reject([&] { call("length", ptr); });
    reject([&] { call("copy_bytes", ptr+1, ptr, 4); });
    reject([&] { call("copy_bytes", ptr, ptr+8, 9); });
    reject([&] { call("fill_bytes", ptr+8, 0, 9); });
    reject([&] { call("fill_bytes", ptr, 0, ~U64(0)); });
    reject([&] { call("fill_bytes", ptr, 0, 16, 10); });
    reject([&] { call("bad_callback", ptr); });
    reject([&] { call("bad_callback", runtime::base); });
    check(buffer == original, "failed call changed output");
    const AbiValue marker[]{AbiValue::integer(ptr + 3), AbiValue::integer(30)};
    check(p.call(other, "register_marker", marker, AbiType::I32, buffer).value.lo == 0, "thread callback");
    p.detach(other);
    call("finalize", 31);
    check(buffer[3] != 7, "wrong DSO matched");
    call("finalize", 30);
    check(buffer[3] == 7, "missing callback");
    buffer[3] = 9;
    call("finalize", 30);
    check(buffer[3] == 9, "callback ran twice");
    check(!call("start_trace", ptr), "callback registration");
    const auto saved = buffer;
    reject<FiniError>([&] { p.close(buffer, 45); });
    check(buffer == saved && p.stats().threads == 1, "failed cleanup committed state");
    check(p.close(buffer).closed && !p.close(buffer).closed, "cleanup retry");
    check(buffer[0] == 2 && buffer[1] == 3 && buffer[2] == 1 && buffer[3] == 9, "callback order");
}
} // namespace

void test_runtime(const char* dir) {
    const auto file = std::filesystem::path(dir) / "libcrt.so";
    services(file, true);
    services(file, false);
    std::cout << "PASS: NDK CRT, memory proxies, per-DSO callbacks, nested registration, rollback\n";
}
