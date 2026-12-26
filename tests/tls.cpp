#include "call.hpp"
#include "elf.hpp"
#include <atomic>
#include <cstring>
#include <iostream>
#include <thread>

namespace {
using namespace ob;

void require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

void exercise(const char* dir, const char* library) {
    LinkedImage graph;
    graph.load(std::filesystem::path(dir) / library, dir);
    auto code = graph.decode();
    code.compile();
    auto start = [&](Machine& s) {
        s.data_size = 8;
        graph.initialize(s, "tls_step", code);
    };
    auto read = [&](Machine& s, std::size_t i, const char* name) {
        auto bytes = graph.tls_variable(s, i, name);
        require(bytes.size() == sizeof(U64), "wrong TLS width");
        U64 value;
        std::memcpy(&value, bytes.data(), sizeof(value));
        return value;
    };
    auto step = [&](Machine& s, U64 delta) {
        start(s);
        const AbiValue args[] = {parse_argument("ptr:data"), AbiValue::integer(delta)};
        return invoke(code, s, args, AbiType::U64).lo;
    };

    Machine s;
    start(s);
    require(s.tp == graph.thread_base && read(s, 0, "credit") == 20 && read(s, 0, "last") == 0 &&
            read(s, 1, "balance") == 9, "TLS not provisioned before constructors");
    Machine copy = s;
    require(step(s, 5) == 34 && step(s, 5) == 40, "TLS reset between calls");
    require(read(copy, 1, "balance") == 9 && step(copy, 7) == 36, "shared TLS in copied machine");
    const U64 balance = 100;
    std::memcpy(graph.tls_variable(copy, 1, "balance").data(), &balance, sizeof(balance));
    require(step(copy, 1) == 122 && read(s, 1, "balance") == 19, "cross-session TLS write");
    graph.close(copy, code);
    require(!copy.tp && copy.regions.empty() && copy.data[0] == 124, "close lost TLS changes");

    s.readonly = true;
    const auto before = s;
    bool failed = false;
    try { graph.close(s, code); } catch (const FiniError&) { failed = true; }
    require(failed && s == before, "failed close changed TLS");
    s.readonly = false;
    graph.close(s, code);
    require(s.data[0] == 42, "destructor could not read TLS");
    bool stale = false;
    try { graph.tls_variable(s, 0, "last"); } catch (const ElfError&) { stale = true; }
    require(stale && step(s, 5) == 34, "stale or uninitialized TLS on reopen");
    graph.close(s, code);

    // Concurrent callers share the immutable code, but no guest data or TLS.
    std::atomic<bool> ok = true;
    std::vector<std::thread> callers;
    for (U64 delta = 1; delta <= 8; ++delta) {
        callers.emplace_back([&, delta] {
            try {
                Machine local;
                for (U64 k = 1; k <= 100; ++k)
                    if (step(local, delta) != 29 + delta * k + k - 1) ok = false;
                graph.close(local, code);
            } catch (...) { ok = false; }
        });
    }
    for (auto& caller : callers) caller.join();
    require(ok, "concurrent TLS sessions interfered");
}
} // namespace

void test_tls(const char* dir) {
    exercise(dir, "libtls_root.so");
    exercise(dir, "libtls_ie.so");
    std::cout << "PASS: TLS constructors, snapshots, writes, rollback, reopen and 1600 concurrent session calls\n";
}
