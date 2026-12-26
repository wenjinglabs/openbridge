#include "process.hpp"
#include <algorithm>
#include <atomic>
#include <iostream>
#include <thread>

namespace {
using namespace ob;
void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}
template<class Error = ElfError, class F> void reject(F action) {
    try { action(); } catch (const Error&) { return; }
    throw std::runtime_error("guest process accepted invalid operation");
}

AbiValue record(GuestProcess& p, GuestProcess::Thread thread, U64 delta) {
    const AbiValue args[] = {AbiValue::integer(delta)};
    return p.call(thread, "record", args, AbiType::Pair64).value;
}

struct Samples final : GuestProcess::Counters {
    void verify(const GuestProcess& guest) const {
        const auto s = guest.stats();
        check(committed.load() == writing.load() && committed.load() &&
              calls == s.calls && steps == s.steps && threads == s.threads &&
              heap == s.heap && journal.completed == s.journal.completed &&
              journal.rolled_back == s.journal.rolled_back &&
              journal.retained_bytes == s.journal.retained_bytes, "stale sample");
    }
};

struct Callback : GuestServices {
    GuestProcess& guest;
    GuestProcess::Thread thread;
    unsigned levels;
    bool catch_fault = false;
    bool reject_result = false;
    unsigned entered{};
    explicit Callback(GuestProcess& p, unsigned n) : guest(p), thread(p.main_thread()), levels(n) {}
    bool uses_checked_writes() const noexcept override { return true; }
    void prepare(Machine& state) override {
        state.regions.push_back({0x60000 + 16 * entered, true, std::vector<Byte>(16)});
    }
    void finish(U64 result) override {
        if (reject_result && result) throw AbiError("invalid returned handle");
    }
    U64 run(U64 budget) {
        const AbiValue args[]{AbiValue::integer(base), AbiValue::integer(7)};
        return guest.call(thread, "callback", args, AbiType::U64, {}, budget, this).value.lo;
    }
    void invoke(Machine& s) override {
        check(s.pc == base && s.x[0] == 7, "service inputs");
        ++entered;
        const auto regions = s.regions.size();
        const auto sp = s.sp, pc = s.pc, lr = s.x[30], left = s.remaining;
        reject([&] { guest.close(); });
        reject([&] { guest.attach(); });
        reject([&] { guest.detach(thread); });
        reject([&] { guest.observe(nullptr); });
        if (entered < levels) {
            s.x[0] = run(100000);
        } else if (catch_fault) {
            const auto unmapped = AbiValue::integer(0);
            reject<AbiError>([&] {
                guest.call(thread, "fail_after_update", {&unmapped,1}, AbiType::Void);
            });
            return; // catching an inner error must not permit an outer commit
        } else {
            auto values = record(guest, thread, s.x[0]);
            s.x[0] = values.lo + values.hi;
        }
        check(s.pc == pc && s.sp == sp && s.x[30] == lr && s.remaining < left &&
              s.regions.size() == regions, "nested callback clobbered caller");
    }
};

void reentry(const std::filesystem::path& file) {
    Samples observer;
    GuestProcess guest(file, {}, false);
    guest.observe(&observer);
    auto before = guest.stats();
    Callback ok(guest, 3);
    check(ok.run(100000) == 560 && ok.entered == 3, "nested return, stack and shared memory");
    const auto used = guest.stats().steps - before.steps;
    check(guest.stats().calls == 1 && used > 80, "counted nested steps twice");
    check(observer.committed.load() == 2, "published a nested sample");
    observer.verify(guest);
    auto current = [&] { return record(guest, guest.main_thread(), 0); };
    const auto expected = current();
    check(expected == AbiValue{AbiType::Pair64, 113, 21}, "missing inner writes");
    for (U64 budget = 0; budget < used; ++budget) {
        Callback cb(guest, 3);
        reject<AbiError>([&] { cb.run(budget); });
        check(current() == expected, "partial nested call committed");
    }
    Callback failed(guest, 2);
    failed.catch_fault = true;
    reject<AbiError>([&] { failed.run(100000); });
    observer.verify(guest);
    check(observer.journal.rolled_back == used + 1, "did not publish rollback");
    check(current() == expected, "caught inner fault escaped rollback");
    for (unsigned depth : {1u, 3u}) {
        Callback invalid(guest, depth);
        invalid.reject_result = true;
        reject<AbiError>([&] { invalid.run(100000); });
        check(current() == expected, "invalid returned handle committed memory");
    }
    Callback deep(guest, GuestProcess::max_depth + 1);
    reject<AbiError>([&] { deep.run(100000); });
    check(deep.entered == GuestProcess::max_depth && current() == expected, "nested depth rollback");
    Callback retry(guest, 3);
    check(retry.run(used) == 676, "exact nested budget did not succeed");
    guest.close();
    std::cout << "PASS: same-thread reentry, depth, rollback, " << used << " nested budgets\n";
}

void lifecycle(const std::filesystem::path& file, bool verify) {
    Samples observer;
    GuestProcess p(file, {}, verify);
    p.observe(&observer);
    observer.verify(p);
    const auto first = p.main_thread();
    const auto initial = p.stats();
    check(initial.threads == 1 && initial.tls_bytes == 8 && initial.shared_data_bytes &&
          initial.immutable_bytes && initial.steps && !initial.calls, "initial process stats");
    check(initial.generated_bytes && initial.generated_bytes <= initial.code_bytes && initial.decoded_bytes &&
          initial.entry_bytes && initial.jit_blocks, "jit metrics missing");
    auto second = p.attach();
    observer.verify(p);
    auto now = p.stats();
    check(now.tls_bytes == 16 && now.shared_data_bytes == initial.shared_data_bytes &&
          now.code_bytes == initial.code_bytes && now.immutable_bytes == initial.immutable_bytes, "attach cost");
    check(record(p, first, 1) == AbiValue{AbiType::Pair64, 101, 6}, "main thread initialization");
    check(record(p, second, 2) == AbiValue{AbiType::Pair64, 103, 5}, "reran process constructor");
    const auto ptr = p.call(second, "local_address", {}, AbiType::Ptr).value;
    const auto own = p.call(first, "local_address", {}, AbiType::Ptr).value;
    check(own.lo != ptr.lo && own.lo != 0 && ptr.lo != 0, "TLS address reused");
    auto peek = [&] { return p.call(first, "peek", {&ptr, 1}, AbiType::U64).value.lo; };
    check(peek() == 5, "guest could not read another live thread's TLS through its pointer");
    const Byte change[8]{77};
    p.write_tls(second, 0, "local", change);
    check(peek() == 77 && p.read_tls(first, 0, "local")[0] == 6, "thread selection");
    reject([&] { p.write_tls(first, 0, "local", {change, 7}); });
    reject([&] { p.detach(first); });
    std::array<Byte, 8> buffer{};
    const AbiValue out[] = {parse_argument("ptr:data")};
    const auto calls = p.stats().calls;
    reject<AbiError>([&] { p.call(second, "fail_after_update", out, AbiType::Void, buffer); });
    reject<AbiError>([&] { p.call(first, "record", {}, AbiType::Pair64, {}, 1); });
    observer.verify(p);
    check(p.stats().calls == calls && buffer == std::array<Byte, 8>{} && peek() == 77 &&
          record(p, first, 0) == AbiValue{AbiType::Pair64, 103, 6}, "faults committed output, TLS or globals");
    if (!verify) {
        const auto status = p.stats();
        check(status.journal.completed == status.calls && status.journal.rolled_back == 2 &&
              status.journal.peak_bytes && status.journal.retained_bytes, "transaction stats");
    }
    p.detach(second);
    observer.verify(p);
    reject([&] { p.detach(second); });
    reject([&] { record(p, second, 0); });
    check(p.stats().tls_bytes == 8, "TLS block not reclaimed");
    auto replacement = p.attach();
    check(p.read_tls(replacement, 0, "local")[0] == 3, "replacement inherited TLS");
    reject<AbiError>(peek);
    for (std::size_t i = 2; i < GuestProcess::max_threads; ++i) p.attach();
    reject([&] { p.attach(); });
    check(p.close().closed && !p.close().closed && !p.stats().threads && !p.stats().tls_bytes, "close");
    check(!p.stats().journal.retained_bytes, "journal retained after close");
    observer.verify(p);
    reject([&] { record(p, first, 0); });
    reject([&] { p.attach(); });
}

void integer_bindings(const std::filesystem::path& file) {
    Samples observer;
    GuestProcess p(file, {}, false);
    p.observe(&observer);
    const auto main = p.main_thread();
    const auto entry = p.image().root().exports().at("hot_add").address;
    const CallFrame::General regs{0xffffffffffffffffULL, 7};
    reject<AbiError>([&] { p.call_general(main, entry, regs, AbiType::U64, 1, nullptr); });
    auto expected = p.call_general(main, entry, regs, AbiType::U64, 2, nullptr);
    check(expected.value.lo == 6 && expected.steps == 2, "short integer ABI");
    check(!p.integer_entry(entry, 3, 3, 1) && !p.integer_entry(entry, 1, 1, 2) &&
          !p.integer_entry(entry, 3, 1, 2), "leaf accepted wrong cost or width");
    const auto fast = p.integer_entry(entry, 3, 3, 2);
#ifdef OB_DISABLE_JIT_LEAVES
    check(!fast, "disabled leaf");
#else
    const U64 input[6]{regs[0], regs[1]};
    U64 value = 0;
    const auto start = p.stats();
    check(fast && p.try_integer(main, fast, input, value) && value == expected.value.lo,
          "missing or incorrect compiled integer entry");
    check(observer.steps == start.steps + expected.steps && observer.calls == start.calls + 1 &&
          observer.journal.completed == start.journal.completed + 1, "missing integer telemetry");
    observer.verify(p);
    const auto other = p.attach();
    check(p.try_integer(other, fast, input, value), "missing attached thread");
    p.detach(other);
    reject([&] { p.try_integer(other, fast, input, value); });
    GuestProcess second(file, {}, false);
    check(!second.try_integer(second.main_thread(), fast, input, value), "cross-process leaf");
    second.close();
    p.close();
    reject([&] { p.try_integer(main, fast, input, value); });
#endif
    for (bool verify : {false, true}) {
        GuestProcess staged(file, {}, verify, 100000, GuestProcess::Checkpoint::FullCopy);
        check(!staged.integer_entry(entry, 3, 3, 2), "staged leaf");
        auto result = staged.call_general(staged.main_thread(), entry, regs, AbiType::U64, 2, nullptr);
        check(result.value == expected.value && result.steps == expected.steps, "staged short integer ABI");
        staged.close();
    }
}

void parallel(const std::filesystem::path& file, bool verify) {
    Samples observer;
    GuestProcess p(file, {}, verify);
    p.observe(&observer);
    constexpr U64 workers = 8, count = 100;
    std::atomic<bool> ok = true;
    std::vector<std::thread> callers;
    std::array<U64, workers * count> totals{};
    for (U64 i = 0; i < workers; ++i) {
        callers.emplace_back([&, i] {
            try {
                const auto t = p.attach();
                for (U64 k = 0; k < count; ++k) {
                    auto pair = record(p, t, 1);
                    if (pair.hi != k + 4) ok = false;
                    totals[i * count + k] = pair.lo;
                }
                p.detach(t);
            } catch (...) { ok = false; }
        });
    }
    for (auto& caller : callers) caller.join();
    observer.verify(p);
    check(observer.committed.load() == 1 + workers * (count + 2), "dropped concurrent samples");
    p.observe(nullptr);
    const auto stopped = observer.committed.load();
    std::sort(totals.begin(), totals.end());
    for (std::size_t i = 0; i < totals.size(); ++i)
        check(totals[i] == 101 + i, "missing or duplicated shared update");
    check(ok && p.stats().threads == 1 && p.stats().calls == totals.size() &&
          record(p, p.main_thread(), 0) == AbiValue{AbiType::Pair64, 900, 5}, "thread isolation");
    p.close();
    check(stopped == observer.committed.load(), "observer still active");
}
void page_samples(const std::filesystem::path& file, bool verify) {
    Samples observer;
    GuestProcess::PageCounters pages;
    std::atomic<U64> command{};
    GuestProcess p(file, {}, verify);
    p.observe(&observer, &pages, &command);
    const auto sample = [&] {
        observer.verify(p);
        const auto state = p.stats();
        const auto& live = pages.stats;
        check(pages.writing.load() == observer.committed.load() && live.regions == 1 &&
              live.code_bytes == state.generated_bytes && live.mapped_bytes == state.code_bytes &&
              live.blocks == state.jit_blocks && live.resident() == state.paging.resident() &&
              live.hits == state.paging.hits && live.misses == state.paging.misses, "paged sample");
        return live;
    };
    check(sample().pages == 0, "cold guest translated at load");
    const AbiValue args[]{AbiValue::integer(U64(5))};
    const auto main = p.main_thread();
    check(p.call(main, "paged_add", args, AbiType::U64).value.lo == 47, "cross-page call");
    const auto warm = sample();
    check(warm.pages == 2 && warm.compiles == 2, "unexpected cold cache");
    reject<AbiError>([&] { p.call(main, "paged_bad", args, AbiType::U64); });
    check(sample().hits > warm.hits && observer.calls == 1 && (verify || observer.journal.rolled_back == 1),
          "fault lost page sample");
    check(p.call(main, "paged_loop", args, AbiType::U64).value.lo == 15, "guest did not recover");
    check(sample().pages == 3 && observer.calls == 2, "post-fault stats");
    const auto request = [&](Word value) {
        command.store(value | (~U64(value) << 32));
    };
    const auto invoke = [&] {
        check(p.call(main, "paged_add", args, AbiType::U64).value.lo == 47, "cache control changed result");
        return sample();
    };
    command.store(0x80010000);
    check(invoke().pages == 3 && !pages.applied, "accepted incomplete control");
    request(0x8000ffff);
    check(invoke().pages == 3 && !pages.applied, "accepted zero ticket");
    request(0x00010008);
    const auto small = invoke();
    check(small.pages == 1 && small.limit_bytes == 8192 && small.peak_bytes <= small.limit_bytes &&
          small.evictions && pages.applied == 0x00010008, "live shrink");
    request(0x00020000);
    const auto empty = invoke();
    check(!empty.resident() && !empty.limit_bytes && !empty.peak_bytes && pages.applied == 0x00020000,
          "live no-retention setting");
    request(0x00032000);
    const auto restored = invoke();
    check(restored.pages == 2 && restored.limit_bytes == Execution::cache_limit, "live growth");
    request(0x8004ffff);
    reject<AbiError>([&] { p.call(main, "paged_bad", args, AbiType::U64); });
    const auto cold = sample();
    check(cold.pages == 1 && cold.evictions == restored.evictions + 2 &&
          pages.applied == 0x8004ffff, "clear was lost on fault");
    const auto final = invoke();
    check(invoke().compiles == final.compiles && final.pages == 2, "clear was repeated");
    const auto previous = pages.writing.load();
    p.observe(nullptr, &pages);
    p.close();
    check(pages.writing.load() == previous, "detached pages changed");
}
} // namespace

void test_process(const char* dir) {
    integer_bindings(std::filesystem::path(dir) / "libhot.so");
    page_samples(std::filesystem::path(dir) / "libpaged.so", true);
    page_samples(std::filesystem::path(dir) / "libpaged.so", false);
    std::cout << "PASS: live page cache shrink, grow, clear, rollback, torn command and observer detach\n";
    const auto file = std::filesystem::path(dir) / "libthreads.so";
    lifecycle(file, true);
    lifecycle(file, false);
    reentry(file);
    parallel(file, true);
    parallel(file, false);
    std::cout << "PASS: live process reports, threads, nested calls, rollback, detach and close\n";
    LinkedImage image;
    image.load(file);
    auto code = image.decode();
    code.compile();
    Machine original;
    image.begin(original, code);
    Machine copy = original;
    for (std::size_t i = 0; i < original.regions.size(); ++i) {
        const auto& region = original.regions[i];
        const bool shared = region.view().data() == copy.regions[i].view().data();
        check(shared == !region.writable, "snapshot sharing policy");
        if (shared) check(copy.write(region.base, 1).empty(), "immutable page writable");
    }
    image.close(original, code);
    image.initialize(copy, "record", code);
    check(invoke(code, copy, {}, AbiType::Pair64).hi == 5, "snapshot lifetime");
    image.close(copy, code);
    GuestProcess cleanup(std::filesystem::path(dir) / "libtls_root.so", dir);
    const auto child = cleanup.attach();
    const AbiValue args[]{parse_argument("ptr:data"), AbiValue::integer(U64(1))};
    std::array<Byte, 8> buffer{};
    check(cleanup.call(child, "tls_step", args, AbiType::U64, buffer).value.lo == 19, "child TLS");
    reject<FiniError>([&] { cleanup.close({}, 1); });
    check(cleanup.stats().threads == 2, "failed close dropped threads");
    cleanup.call(cleanup.main_thread(), "tls_step", args, AbiType::U64, buffer);
    check(cleanup.close(buffer).closed && buffer[0] == 31, "main thread finalization");
    std::cout << "PASS: guest process, 1600 serialized calls, shared globals, isolated TLS, rollback and release\n";
}
