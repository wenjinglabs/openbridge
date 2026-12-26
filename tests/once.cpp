#include "process.hpp"
#include <atomic>
#include <iostream>
#include <thread>

namespace {
using namespace ob;
using Mode = GuestProcess::Checkpoint;

void check(bool ok, const char* why) {
    if (!ok) throw std::runtime_error(why);
}

template<class F> void expect(Fault reason, F&& call) {
    try { call(); }
    catch (const AbiError& e) {
        if (std::string_view(e.what()) == describe(reason)) return;
        throw;
    }
    throw std::runtime_error("expected a pthread_once failure");
}

GuestProcess::Result initialize(GuestProcess& p, U64 thread, Word mode = 0, U64 budget = 100000) {
    const AbiValue arg[]{AbiValue::integer(mode)};
    return p.call(thread, "once_call", arg, AbiType::U32, {}, budget);
}

U64 counts(GuestProcess& p, U64 thread) {
    return p.call(thread, "once_counts", {}, AbiType::U32).value.lo;
}

void rollback(const std::filesystem::path& file, bool verify, Mode mode, U64 exact) {
    GuestProcess p(file, {}, verify, 100000, mode);
    const auto t = p.main_thread(), u = p.attach();
    const AbiValue flags[]{AbiValue::integer(Machine::fpsr_qc)};
    auto read_status = [&](U64 thread) { return p.call(thread, "status_read", {}, AbiType::U32).value.lo; };
    p.call(t, "status_write", flags, AbiType::Void);
    check(read_status(t) == Machine::fpsr_qc && read_status(u) == 0, "thread FPSR");
    expect(Fault::Budget, [&] { p.call(u, "status_write", flags, AbiType::Void, {}, 1); });
    check(read_status(u) == 0 && read_status(t) == Machine::fpsr_qc, "FPSR rollback");
    auto clean = [&] {
        check(counts(p, t) == 0 && counts(p, u) == 0 && !p.stats().heap.blocks, "once rollback");
    };
    expect(Fault::Runtime, [&] { initialize(p, t, 1); }); // recursive control
    clean();
    expect(Fault::Runtime, [&] { initialize(p, u, 2); }); // overwritten control
    clean();
    expect(Fault::Write, [&] { initialize(p, t, 3); });
    clean();
    for (U64 budget = 1; budget < exact; ++budget) {
        expect(Fault::Budget, [&] { initialize(p, t, 0, budget); });
        clean();
    }
    const auto first = initialize(p, u, 0, exact);
    check(first.steps == exact && first.value.lo == 42 && p.stats().heap.blocks == 1, "once exact budget");
    check(counts(p, t) == 110 && counts(p, u) == 111, "once TLS owner");
    const auto repeat = initialize(p, t, 1);
    check(repeat.steps < first.steps && repeat.value.lo == 42 && counts(p, t) == 110, "once fast path");
    p.call(t, "once_release", {}, AbiType::Void);
    check(!p.stats().heap.blocks, "once guest heap release");
    p.detach(u);
    check(p.close().closed, "once cleanup");
}

void controls(const std::filesystem::path& file) {
    GuestProcess p(file);
    const auto t = p.main_thread();
    std::array<Byte, 8> data{};
    auto run = [&](U64 location, bool invalid = false) {
        const AbiValue args[]{AbiValue::integer(location), AbiValue::integer(data_base)};
        return p.call(t, invalid ? "once_invalid" : "once_at", args, AbiType::I32, data).value.lo;
    };
    expect(Fault::Read, [&] { run(0); });
    expect(Fault::AtomicAlignment, [&] { run(data_base + 1); });
    expect(Fault::Return, [&] { run(data_base, true); });
    expect(Fault::Write, [&] { p.call(t, "once_readonly", {}, AbiType::I32); });
    for (auto state : {1, 3, 255}) {
        data[0] = Byte(state);
        expect(Fault::Runtime, [&] { run(data_base); });
        check(data[0] == state && counts(p, t) == 0, "invalid control modified");
    }
    data[0] = 0;
    check(run(data_base) == 0 && data[0] == 2 && counts(p, t) == 100, "once completed state");
    check(run(data_base) == 0 && counts(p, t) == 100, "duplicate initialization");
    check(run(data_base+4) == 0 && data[4] == 2 && counts(p, t) == 200, "independent control");
}

void concurrency(const std::filesystem::path& file) {
    GuestProcess p(file, {}, false);
    std::array<U64, 8> threads{};
    for (auto& t : threads) t = p.attach();
    std::vector<std::thread> workers;
    std::atomic<unsigned> successes = 0;
    for (auto t : threads) {
        workers.emplace_back([&, t] {
            try {
                for (unsigned i = 0; i < 64; ++i)
                    if (initialize(p, t).value.lo == 42) ++successes;
            } catch (...) { /* main thread checks how many calls completed */ }
        });
    }
    for (auto& worker : workers) worker.join();
    unsigned owners = 0;
    for (auto t : threads) {
        const auto count = counts(p, t);
        check(count == 110 || count == 111, "wrong shared state");
        if (count == 111) ++owners;
        p.detach(t);
    }
    check(owners == 1 && successes == 512 && p.stats().heap.blocks == 1, "once thread ownership");
    p.call(p.main_thread(), "once_release", {}, AbiType::Void);
    p.close();
}
} // namespace

void test_once(const char* directory) {
    const auto file = std::filesystem::path(directory) / "libonce.so";
    GuestProcess reference(file);
    const auto exact = initialize(reference, reference.main_thread()).steps;
    reference.call(reference.main_thread(), "once_release", {}, AbiType::Void);
    reference.close();
    controls(file);
    rollback(file, true, Mode::Journal, exact);
    rollback(file, false, Mode::FullCopy, exact);
    rollback(file, false, Mode::Journal, exact);
    concurrency(file);
    std::cout << "PASS: pthread_once, nested initialization, 512 serialized calls, 8 threads, "
              << exact - 1 << " budget interruptions per mode, TLS and heap rollback\n";
}
