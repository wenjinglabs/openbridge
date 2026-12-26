#include "process.hpp"
#include "runtime.hpp"
#include <algorithm>
#include <array>
#include <cstring>
#include <fstream>
#include <iostream>
#include <random>

namespace {
using namespace ob;
void check(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}
template<class F> void reject(const char* expected, F operation) {
    try { operation(); } catch (const AbiError& e) {
        if (std::string_view(e.what()) == expected) return;
        throw;
    }
    throw std::runtime_error("invalid heap operation succeeded");
}

void services(const std::filesystem::path& file, bool verify, GuestProcess::Checkpoint mode) {
    GuestProcess p(file, {}, verify, 100000, mode);
    const auto initial = p.stats().heap;
    check(initial.bytes == 3 && initial.blocks == 1 && initial.allocations == 1, "constructor heap");
    const auto main = p.main_thread(), other = p.attach();
    check(p.stats().tls_bytes == 8, "per-thread errno");
    std::array<Byte, 16> buffer{};
    auto thread = main;
    auto call = [&](std::string_view name, U64 a = 0, U64 b = 0, U64 c = 0, U64 budget = 100000) {
        const AbiValue args[]{AbiValue::integer(a), AbiValue::integer(b), AbiValue::integer(c)};
        return p.call(thread, name, args, AbiType::U64, buffer, budget).value.lo;
    };
    const auto persistent = call("initial");
    check(call("peek", persistent + 1) == 73, "constructor data");
    check(!call("error_code") && !call("usable"), "new errno and null size");
    call("release");
    call("set_error", 44);
    auto zero = call("allocate", 0);
    check(zero && call("usable", zero) == 1 && !(zero & 15), "zero allocation");
    call("release", zero);
    const auto a = call("zeros", 3, 4096);
    check(a >= GuestHeap::base && !(a & 15) && a < GuestHeap::end && call("usable", a) == 12288, "calloc");
    check(call("error_code") == 44, "successful allocator clobbered errno");
    check(!call("peek", a) && !call("peek", a + 12287), "calloc not zero");
    check(call("fill", a, 0x55, 12288) == a, "fill");
    thread = other;
    check(!call("error_code") && call("peek", a + 7000) == 0x55, "shared allocation and private errno");
    call("poke", a + 7000, 0x7a);
    check(!call("zeros", (U64(1) << 63) + 4, 2) && call("error_code") == 12, "calloc overflow");
    thread = main;
    check(call("peek", a + 7000) == 0x7a && call("error_code") == 44, "shared write");
    const auto before = p.stats();
    reject("invalid write", [&] { call("partial_update", a, 12288, 1); });
    const auto after = p.stats();
    check(before.heap == after.heap && before.calls == after.calls, "heap rollback metadata");
    check(call("peek", persistent + 1) == 73 && call("peek", a + 7000) == 0x7a
          && call("peek", a + 12287) == 0x55 && call("error_code") == 44, "rollback bytes");
    const auto backup = p.stats().journal.backup_bytes;
    call("poke", a + 4097, 6);
    if (!verify && mode == GuestProcess::Checkpoint::Journal)
        check(p.stats().journal.backup_bytes - backup == 4096, "single touched page");
    reject("invalid read", [&] { call("peek", a + 12288); });
    reject("invalid write", [&] { call("fill", a + 12284, 0, 5); });
    reject("guest runtime fault", [&] { call("release", a + 1); });
    reject("guest runtime fault", [&] { call("resize", a + 3, 4); });
    reject("guest runtime fault", [&] { call("usable", persistent + 1); });
    reject("instruction budget exhausted", [&] { call("allocate", 65536, 0, 0, 100); });
    check(!call("array", a, U64(1) << 63, 2) && call("error_code") == 12, "reallocarray overflow");
    check(!call("resize", a, GuestHeap::limit) && call("peek", a + 4097) == 6, "failed resize");
    const auto grown = call("resize", a, 15000);
    check(grown && grown != a && call("peek", grown + 7000) == 0x7a, "grow");
    reject("invalid read", [&] { call("peek", a); });
    reject("guest runtime fault", [&] { call("release", a); });
    const auto shrunk = call("array", grown, 8, 4);
    check(shrunk && call("usable", shrunk) == 32 && call("peek", shrunk) == 0x55, "shrink");
    check(call("resize", shrunk, 32) == shrunk && !call("resize", shrunk, 0), "same size and release");
    reject("guest runtime fault", [&] { call("release", shrunk); });
    reject("invalid write", [&] { call("poke", shrunk, 77); });
    buffer.fill(0x82);
    const auto saved = buffer;
    check(!call("aligned", 8, 9) && call("error_code") == 22, "aligned_alloc invalid size");
    check(!call("aligned", 0, 8) && !call("align_any", 3, 9), "invalid alignment");
    call("set_error", 33);
    check(call("posix", data_base, 4, 32) == 22 && call("posix", data_base, 64, ~U64(0)) == 12 &&
          call("error_code") == 33 && buffer == saved, "posix error output");
    reject("invalid write", [&] { call("posix", data_base + 9, 32, 4); });
    check(call("posix", data_base, 4096, 41) == 0, "posix allocation");
    U64 pointer;
    std::memcpy(&pointer, buffer.data(), sizeof(pointer));
    check(pointer && !(pointer & 4095) && call("usable", pointer) == 41, "posix alignment");
    call("release", pointer);
    for (const auto* name : {"aligned", "align_any"}) {
        pointer = call(name, 512, 1024);
        check(pointer && !(pointer & 511) && call("usable", pointer) == 1024, "aligned allocation");
        call("release", pointer);
    }
    pointer = call("resize", 0, 99);
    check(pointer && call("usable", pointer) == 99, "realloc null");
    call("release", pointer);
    check(p.stats().heap.bytes == 3 && p.stats().heap.blocks == 1, "leaked blocks");
    p.detach(other);
    call("watch", data_base);
    call("poke", persistent + 1, 82);
    check(p.close(buffer).closed && buffer.front() == 82 && p.stats().heap == GuestHeap::Stats{},
          "destructor and release");
}

void limits() {
    GuestHeap heap;
    std::vector<U64> live;
    for (std::size_t i = 0; i < GuestHeap::max_blocks; ++i) {
        live.push_back(heap.allocate(1));
        check(live.back() != 0, "block count");
    }
    check(!heap.allocate(1), "exceeded block count");
    check(heap.resize(live[0], 2) && heap.release(live[1]), "replace at limit");
    heap = {};
    const auto large = heap.allocate(GuestHeap::limit);
    check(large && !heap.allocate(0) && !heap.resize(large, GuestHeap::limit + 1)
          && heap.size(large) == GuestHeap::limit, "heap byte limit");
    check(heap.release(large) && !heap.stats().bytes && !heap.stats().blocks, "full release");
}

void transactions() {
    Machine state;
    WriteJournal log;
    std::vector<U64> live;
    std::mt19937 rng(4536531);
    for (unsigned batch = 0; batch < 256; ++batch) {
        const auto original = state.heap;
        GuestHeap expected = original;
        const auto pointers = live;
        bool commit = (rng() & 3) != 0;
        {
            WriteJournal::Transaction transaction(log, state);
            for (int i = 0; i < 64; ++i) {
                auto action = rng() % 4;
                if (live.empty() || (action == 0 && live.size() < 48)) {
                    U64 size = 1 + rng() % 12289;
                    const auto a = state.heap.allocate(size);
                    check(a && a == expected.allocate(size), "address assignment");
                    live.push_back(a);
                } else {
                    const auto index = rng() % live.size();
                    const auto a = live[index];
                    if (action == 1) {
                        check(state.heap.release(a) && expected.release(a) && state.read(a, 1).empty(), "release");
                        live.erase(live.begin() + index);
                    } else if (action == 2) {
                        const U64 size = 1 + rng() % 8193;
                        live[index] = state.heap.resize(a, size);
                        check(live[index] && live[index] == expected.resize(a, size), "resize");
                    } else {
                        const auto size = expected.size(a);
                        const auto at = rng() % size;
                        const auto length = 1 + rng() % (size - at);
                        auto data = state.write(a + at, length);
                        auto model = expected.write(a + at, length, nullptr);
                        check(data.size() == length && model.size() == length, "write span");
                        const auto value = Byte(rng());
                        std::fill(data.begin(), data.end(), value);
                        std::fill(model.begin(), model.end(), value);
                    }
                }
            }
            if (commit) transaction.commit();
        }
        check(state.heap == (commit ? expected : original), "journal vs full snapshot");
        if (!commit) live = pointers;
    }
}

void workload(const std::filesystem::path& file, const char* reference) {
    std::ifstream results;
    if (reference) results.open(reference);
    GuestProcess p(file, {}, false);
    for (Word i = 0; i < 128; ++i) {
        Word seed = i * 271828183u;
        const AbiValue args[]{AbiValue::integer(seed)};
        const auto value = p.call(p.main_thread(), "workload", args, AbiType::U64).value.lo;
        const unsigned count = 13 + (seed & 63);
        U64 sum = 73;
        for (unsigned j = 0; j < count; ++j) sum = sum * 31 + (seed += 2654435769u);
        check(value == sum * 31 + 42 && p.stats().heap.bytes == 3, "heap workload");
        if (reference) {
            U64 other = 0;
            check((results >> std::hex >> other) && other == value, "Android native workload mismatch");
        }
    }
    check(p.close().closed, "workload finalizer");
    if (reference) std::cout << "PASS: 128 ARM64 runs match Android x86_64 native libc\n";
}
} // namespace

void test_heap(const char* dir, const char* reference) {
    const auto file = std::filesystem::path(dir) / "libheap.so";
    check(!runtime::resolve("libc.so", "LIBC", "aligned_alloc") &&
          !runtime::resolve("libc.so", "LIBC_P", "reallocarray") &&
          !runtime::resolve("libc.so", "LIBC_Q", "malloc"), "import versions");
    services(file, true, GuestProcess::Checkpoint::Journal);
    services(file, false, GuestProcess::Checkpoint::FullCopy);
    services(file, false, GuestProcess::Checkpoint::Journal);
    limits();
    transactions();
    workload(file, reference);
    std::cout << "PASS: guest heap, per-thread errno, lifecycle, 16384 heap journal operations vs snapshots\n";
}
