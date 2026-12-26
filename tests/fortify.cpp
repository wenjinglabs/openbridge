#include "process.hpp"
#include "runtime.hpp"
#include <algorithm>
#include <array>
#include <cstring>
#include <fstream>
#include <iostream>
#include <string>

namespace {
using namespace ob;
void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

template<typename F> void reject(Fault fault, F run) {
    try { run(); } catch (const AbiError& error) {
        if (std::string_view(error.what()) == describe(fault)) return;
        throw;
    }
    throw std::runtime_error("expected a protected guest call to fail");
}

void functions(const std::filesystem::path& file, bool verify, GuestProcess::Checkpoint mode) {
    GuestProcess p(file, {}, verify, 100000, mode);
    const auto main = p.main_thread(), worker = p.attach();
    check(p.stats().tls_bytes == 16, "stack guard slots");
    std::array<Byte, 128> buffer{};
    constexpr U64 a = data_base, b = a + 64;
    constexpr Byte input[]{'a', 0xc3, 'a', 0, 0xec, 0xe0};
    std::copy(std::begin(input), std::end(input), buffer.begin() + 64);
    auto call = [&](std::string_view name, U64 x = 0, U64 y = 0, U64 z = 0, U64 w = 0, U64 v = 0) {
        const AbiValue args[]{AbiValue::integer(x), AbiValue::integer(y), AbiValue::integer(z),
                              AbiValue::integer(w), AbiValue::integer(v)};
        return p.call(worker, name, args, AbiType::U64, buffer).value.lo;
    };
    check(call("store_record", a, b, 16) == 1, "protected store");
    check(!std::memcmp(buffer.data(), input, sizeof(input)), "stored record bytes");
    const auto original = buffer;
    reject(Fault::StackCheck, [&] { call("stack_check_signal", a); });
    reject(Fault::Fortify, [&] { call("store_record", a, b, 17); });
    check(original == buffer && call("committed_updates") == 1, "guard fault rollback");
    check(call("store_record", a, b, 1) == 2 && buffer[1] == 0, "failed to resume protected call");

    check(call("test___memcpy_chk", a, b, 6, 6) == a, "checked memcpy");
    check(call("test_mempcpy", a, b, 6) == a + 6, "mempcpy");
    check(call("test___memmove_chk", a+1, a, 5, 5) == a+1 && buffer[2] == 0xc3, "overlap");
    check(call("test___memset_chk", a, 0x181, 3, 3) == a && buffer[2] == 0x81, "checked fill");
    check(call("test___memchr_chk", b, 'a', 6, 6) == b, "first byte");
    check(call("test___memrchr_chk", b, 'a', 6, 6) == b+2, "last byte");
    check(call("test_memrchr", b, 0xe0, 6) == b+5 && !call("test_memrchr", b, 0xe0, 5), "memrchr");
    for (auto fn : {"test___memcpy_chk", "test___memmove_chk", "test___memchr_chk",
                    "test___memrchr_chk", "test___memset_chk"}) {
        reject(Fault::Fortify, [&] { call(fn, a, b, 5, 4); });
        reject(Fault::Fortify, [&] { call(fn, a, b, ~U64(0), 64); });
        check(!call(fn), "zero length memory");
    }
    check(call("test___strlen_chk", b, 4) == 3, "checked strlen");
    check(call("test_strchr", b, 0x1c3) == b+1 && call("test_strrchr", b, 'a') == b+2, "strchr");
    check(call("test_strchrnul", b, 'z') == b+3 && call("test_strchrnul", b, 'a') == b, "strchrnul");
    check(call("test___strchr_chk", b, 'a', 1) == b, "early return");
    check(call("test___strrchr_chk", b, 'a', 4) == b+2, "last occurrence");
    check(call("test___strrchr_chk", b, 0, 4) == b+3 && !call("test___strchr_chk", b, 'z', 4), "NUL lookup");
    reject(Fault::Fortify, [&] { call("test___strlen_chk", b, 3); });
    reject(Fault::Fortify, [&] { call("test___strchr_chk", b, 'z', 3); });
    reject(Fault::Fortify, [&] { call("test___strrchr_chk", b, 'a', 3); });
    for (auto fn : {"test_strcpy", "test_stpcpy", "test___strcpy_chk", "test___stpcpy_chk"}) {
        const bool end = std::string_view(fn).find("stp") != std::string_view::npos;
        buffer[3] = 0x7f;
        check(call(fn, a, b, 4) == a + (end ? 3 : 0) && !call("test_strcmp", a, b), "strcpy or stpcpy");
        buffer[1] = 55;
        check(static_cast<int>(call("test_strcmp", a, b)) < 0, "unsigned comparison");
    }
    for (auto fn : {"test___strcpy_chk", "test___stpcpy_chk"})
        reject(Fault::Fortify, [&] { call(fn, a, b, 3); });
    for (auto fn : {"test_strcat", "test___strcat_chk", "test_strncat", "test___strncat_chk"}) {
        const bool sized = std::string_view(fn).find("strn") != std::string_view::npos;
        buffer[0] = 42; buffer[1] = 0; buffer[4] = 86;
        check(call(fn, a, b, sized ? 2 : 5, 4) == a && buffer[0] == 42 && buffer[1] == 'a' &&
              buffer[2] == 0xc3 && buffer[3] == (sized ? 0 : 'a') && buffer[4] == (sized ? 86 : 0), "append");
    }
    reject(Fault::Fortify, [&] { call("test___strcat_chk", a, b, 6); });
    reject(Fault::Fortify, [&] { call("test___strncat_chk", a, b, 2, 5); });
    reject(Fault::Fortify, [&] { call("test___strncat_chk", a, b, 0, 3); });
    check(call("test___strncat_chk", a, b, 20, 7) == a && !buffer[6], "short append");
    for (auto fn : {"test_strncpy", "test_stpncpy", "test___strncpy_chk", "test___stpncpy_chk",
                    "test___strncpy_chk2", "test___stpncpy_chk2"}) {
        const bool end = std::string_view(fn).find("stp") != std::string_view::npos;
        std::fill_n(buffer.begin(), 10, Byte(42));
        check(call(fn, a, b, 2, 2, 2) == a + (end ? 2 : 0) && buffer[2] == 42, "two bytes, no NUL");
        check(call(fn, a, b, 9, 9, 4) == a + (end ? 3 : 0) && !buffer[3] && !buffer[8] && buffer[9] == 42,
              "zero padding");
        check(call(fn, a) == a, "zero-length padding");
    }
    for (auto fn : {"test___strncpy_chk", "test___stpncpy_chk", "test___strncpy_chk2", "test___stpncpy_chk2"})
        reject(Fault::Fortify, [&] { call(fn, a, b, 9, 8, 4); });
    for (auto fn : {"test___strncpy_chk2", "test___stpncpy_chk2"})
        reject(Fault::Fortify, [&] { call(fn, a, b, 9, 9, 3); });
    for (auto fn : {"test_strlcpy", "test___strlcpy_chk"}) {
        buffer[2] = 33;
        check(call(fn, a, b, 2, 2) == 3 && buffer[0] == 'a' && !buffer[1] && buffer[2] == 33, "strlcpy");
        check(call(fn, 0, b) == 3, "strlcpy zero capacity");
    }
    for (auto fn : {"test_strlcat", "test___strlcat_chk"}) {
        buffer[0] = 42; buffer[1] = 0; buffer[3] = 33;
        check(call(fn, a, b, 3, 3) == 4 && buffer[1] == 'a' && !buffer[2] && buffer[3] == 33, "strlcat");
        check(call(fn, a, b, 1, 1) == 4 && buffer[0] == 42, "strlcat non-terminated prefix");
        check(call(fn, 0, b) == 3, "strlcat zero capacity");
    }
    for (auto fn : {"test___strlcpy_chk", "test___strlcat_chk"})
        reject(Fault::Fortify, [&] { call(fn, a, b, 3, 2); });

    buffer.back() = 1;
    reject(Fault::Read, [&] { call("test___strlen_chk", b+63, 64); });
    reject(Fault::Write, [&] { call("test___strcpy_chk", b+63, b, 6); });
    reject(Fault::Budget, [&] { call("test___stpncpy_chk", a, b, ~U64(0), ~U64(0)); });
    std::fill_n(buffer.begin(), 63, Byte(4));
    buffer[63] = 0;
    const AbiValue args[]{AbiValue::integer(a), AbiValue::integer(64)};
    const auto steps = p.call(main, "test___strlen_chk", args, AbiType::U64, buffer).steps;
    const auto exact = p.call(main, "test___strlen_chk", args, AbiType::U64, buffer, steps);
    check(exact.value.lo == 63 && exact.steps == steps, "exact string budget");
    for (U64 i = 1; i < steps; ++i) reject(Fault::Budget, [&] {
        p.call(main, "test___strlen_chk", args, AbiType::U64, buffer, i);
    });
    p.detach(worker);
    check(p.stats().tls_bytes == 8 && p.close().closed, "stack guard cleanup");
}

void records(const std::filesystem::path& file, const char* reference) {
    std::ifstream records;
    if (reference) records.open(reference);
    GuestProcess p(file, {}, true);
    const auto worker = p.attach();
    for (Word i = 0; i < 512; ++i) {
        const Word seed = i * 271828183u;
        std::array<Byte, 128> buffer{};
        for (Word j = 0; j < 64; ++j) buffer[j+64] = Byte(seed + 37*j);
        const AbiValue args[]{AbiValue::integer(data_base), AbiValue::integer(data_base+64),
                              AbiValue::integer(i % 64), AbiValue::integer(seed)};
        const auto result = p.call(i & 1 ? worker : p.main_thread(), "format_record", args, AbiType::U64, buffer);
        check(!buffer[63] && buffer[64] == Byte(seed), "record boundary");
        if (!reference) continue;
        U64 value;
        std::string hex;
        check((records >> std::hex >> value >> hex) && hex.size() == 128 && value == result.value.lo,
              "native record result mismatch");
        constexpr char digits[] = "0123456789abcdef";
        for (unsigned j = 0; j < 64; ++j)
            check(hex[2*j] == digits[buffer[j] >> 4] && hex[2*j+1] == digits[buffer[j] & 15],
                  "native record output mismatch");
    }
    p.detach(worker);
    p.close();
    if (reference) std::cout << "PASS: 512 protected ARM64 calls vs Android native, results and 32768 bytes\n";
}
} // namespace

void test_fortify(const char* directory, const char* reference) {
    const auto file = std::filesystem::path(directory) / "libfortify.so";
    functions(file, true, GuestProcess::Checkpoint::Journal);
    functions(file, false, GuestProcess::Checkpoint::FullCopy);
    functions(file, false, GuestProcess::Checkpoint::Journal);
    records(file, reference);
    std::cout << "PASS: stack guard, FORTIFY, string and byte functions, exact budgets and fault rollback\n";
}
