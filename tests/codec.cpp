#include "process.hpp"
#include <algorithm>
#include <array>
#include <cstring>
#include <iostream>

namespace {
using namespace ob;
using Buffer = std::array<Byte, region_size>;
using Mode = GuestProcess::Checkpoint;
constexpr U64 half = region_size / 2;
constexpr U64 max_steps = 32000000;

void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

void capacity(Buffer& data, U64 count) { std::memcpy(data.data(), &count, sizeof(count)); }

U64 used(const Buffer& data) {
    U64 n;
    std::memcpy(&n, data.data(), sizeof(n));
    check(n <= half - 8, "invalid zlib size");
    return n;
}

GuestProcess::Result run(GuestProcess& p, U64 thread, Buffer& bytes, U64 size,
                         bool compress, U64 budget = max_steps) {
    const AbiValue args[]{AbiValue::integer(data_base+8), AbiValue::integer(data_base),
                          AbiValue::integer(data_base+half), AbiValue::integer(size), AbiValue::integer(6)};
    return p.call(thread, compress ? "deflate_block" : "inflate_block", {args, compress ? 5u : 4u},
                  AbiType::I32, bytes, budget);
}

void trial(const std::filesystem::path& path, bool verify, Mode mode) {
    GuestProcess p(path, {}, verify, 100000, mode);
    const auto t = p.main_thread(), worker = p.attach();
    constexpr U64 raw_size = half - 128;
    Buffer data{};
    for (U64 i = 0; i < raw_size; ++i) data[half + i] = Byte(i * 73 + (i >> 8));
    capacity(data, half - 8);
    const Buffer input = data;
    const auto initial = p.stats();
    auto interrupted = [&](U64 budget) {
        const auto heap = p.stats().heap;
        bool caught = false;
        try { run(p, t, data, raw_size, true, budget); }
        catch (const AbiError& e) {
            if (std::string_view(e.what()) != describe(Fault::Budget)) throw;
            caught = true;
        }
        check(caught && p.stats().heap == heap && data == input, "codec interruption rollback");
    };
    interrupted(100000);
    check(p.stats().calls == initial.calls, "interrupted call counted as committed");
    auto first = run(p, t, data, raw_size, true);
    check(first.value.lo == 0 && !p.stats().heap.blocks && used(data) < raw_size, "compress");
    const Buffer packed = data;
    data = input;
    auto hot = run(p, worker, data, raw_size, true);
    check(hot.value.lo == 0 && data == packed, "repeat on another thread");
    data = input;
    interrupted(hot.steps - 1);
    check(run(p, t, data, raw_size, true, hot.steps).value.lo == 0 && data == packed, "exact codec budget");

    data.fill(0);
    capacity(data, raw_size);
    std::copy_n(packed.begin()+8, used(packed), data.begin()+half);
    auto second = run(p, worker, data, used(packed), false);
    check(second.value.lo == 0 && used(data) == raw_size &&
          std::equal(data.begin()+8, data.begin()+8+raw_size, input.begin()+half), "guest inflate");
    const auto stats = p.stats().heap;
    check(!stats.bytes && !stats.blocks && stats.allocations == stats.frees && stats.allocations >= 4, "heap cleanup");
    p.detach(worker);
    check(p.close().closed, "codec close");
}

void large(const std::filesystem::path& path) {
    GuestProcess p(path, {}, false);
    std::array<Byte, 256> input{};
    for (unsigned i = 0; i < 256; ++i) input[i] = Byte(i);
    const auto original = input;
    const AbiValue args[]{AbiValue::integer(data_base), AbiValue::integer(256), AbiValue::integer(1024)};
    auto result = p.call(p.main_thread(), "repeat_block", args, AbiType::I32, input, max_steps);
    const auto stats = p.stats().heap;
    check(result.value.lo > 0 && result.value.lo < 4096 && input == original && !stats.blocks &&
          stats.allocations == stats.frees, "256 KiB zlib round trip");
    p.close();
    std::cout << "PASS: ARM64 zlib 262144 bytes, packed=" << result.value.lo << " steps=" << result.steps
              << " peak=" << stats.peak << " allocations=" << stats.allocations << " frees=" << stats.frees << "\n";
}
} // namespace

void test_codec(const char* dir) {
    const auto path = std::filesystem::path(dir) / "libcodec.so";
    trial(path, true, Mode::Journal);
    trial(path, false, Mode::FullCopy);
    trial(path, false, Mode::Journal);
    large(path);
    std::cout << "PASS: NDK zlib compress and inflate, thread handoff, exact budgets and heap rollback\n";
}
