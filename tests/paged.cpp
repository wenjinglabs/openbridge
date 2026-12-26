#include "function.hpp"
#include <atomic>
#include <iostream>
#include <thread>

namespace {
using namespace ob;
constexpr U64 base = 0xff00000000000000ULL;
constexpr Word stride = Execution::page_bytes / 4;
constexpr Word add = 0x91000442; // ADD X2, X2, #1
constexpr Word ret = 0xd65f03c0;
constexpr Word done = 0xd65f00a0; // RET X5
constexpr Word br = 0xd61f0000; // BR X0
constexpr Word blr = 0xd63f0000;
constexpr Word jump = 0x14000000;
constexpr Word call = 0x94000000;

void require(bool ok, const char* why) {
    if (!ok) throw std::runtime_error(why);
}
template<class Error, class F> void reject(F f) {
    try { f(); } catch (const Error&) { return; }
    throw std::runtime_error("invalid paged operation accepted");
}

// Compare both flavors of paged execution with one contiguous eager decoder.
// The control has no page exits, uses only in-range targets and never compiles.
void transfers() {
    std::vector<Word> v(3 * stride + 2);
    v[0] = jump + stride - 1;
    v[1] = br;
    v[2] = blr;
    v[3] = add;
    v[4] = done;
    v[5] = jump + 3;
    v[8] = add;
    v[9] = ret;
    v[stride - 2] = add;
    v[stride - 1] = call + stride + 3;
    v[stride] = add;
    v[stride + 1] = done;
    v[2 * stride - 2] = add;
    v[2 * stride - 1] = 0xb4000000 | ((stride + 1) << 5); // CBZ X0, final
    v[2 * stride] = jump | ((5 - 2 * stride) & 0x3ffffff);
    v[2 * stride + 2] = add;
    v[2 * stride + 3] = ret;
    v[3 * stride - 1] = add;
    v[3 * stride] = add;
    v[3 * stride + 1] = ret;
    Execution full, lazy;
    full.add(v, base);
    lazy.add_paged(v, base);
    v.assign(v.size(), 0); // caller storage is not the code cache
    unsigned comparisons = 0;
    for (unsigned n : {1, 7, 64}) {
        lazy.compile(n);
        require(!lazy.size() && !lazy.page_stats().pages, "compiled a cold page");
        for (const auto pc : {0u, 1u, 2u, 3u, 5u, 7u, 8u, stride - 2, stride - 1, stride,
                              2 * stride - 2, 2 * stride - 1, 3 * stride - 1, 3 * stride + 1, 3 * stride + 2}) {
            const U64 targets[] = {0, base + 4, base + 3, base + 4 * (2 * stride + 2),
                                   base + 4 * (3 * stride + 1), exit_pc};
            for (auto dest : targets) for (unsigned budget : {0, 1, 2, 3, 4, 5, 6, 7, 8, 64, 99}) {
                Machine control;
                control.pc = base + 4 * pc;
                control.remaining = budget;
                control.x[0] = dest;
                control.x[5] = exit_pc;
                Machine interpreted = control, compiled = control;
                full.interpret(control);
                lazy.interpret(interpreted);
                lazy.run(compiled);
                require(interpreted == control && compiled == control, "paged branch mismatch");
                ++comparisons;
            }
        }
        const auto s = lazy.page_stats();
        require(s.hits && s.misses && s.compiles && s.resident() == s.peak_bytes &&
                !s.evictions && s.regions == 1 && s.blocks == lazy.block_count(), "page stats");
        reject<std::invalid_argument>([&] { lazy.compile(0); });
        require(s.pages == lazy.page_stats().pages, "invalid compile cleared pages");
    }
    std::cout << "PASS: " << comparisons << " paged control flow, budget and fault comparisons\n";
}

void boundaries() {
    constexpr Word code[] = {add, 0xffffffff, jump + 2, 0, ret, jump + 20, add};
    constexpr Word other[] = {add, br};
    Execution lazy;
    lazy.add_paged(code, base);
    lazy.add(other, text_base);
    reject<DecodeError>([&] { lazy.add(other, base + 8); });
    reject<DecodeError>([&] { lazy.add_paged(code, base - 4); });
    reject<DecodeError>([&] { lazy.add_paged(code, text_base - 8); });
    reject<DecodeError>([&] { lazy.add_paged(code, base + 42); });
    reject<DecodeError>([&] { lazy.add_paged(code, exit_pc - 4); });
    reject<DecodeError>([&] { lazy.add_paged(code, ~U64(3)); });
    reject<DecodeError>([&] { lazy.add_paged({}, base); });
    lazy.compile(64, 0);
    reject<std::logic_error>([&] { lazy.add_paged(code, base + 128); });
    for (bool native : {false, true}) {
        auto run = [&](U64 pc, unsigned steps, Fault fault, U64 stop) {
            Machine m;
            m.pc = pc;
            m.x[0] = base + 8;
            m.remaining = 100;
            if (native) lazy.run(m);
            else lazy.interpret(m);
            require(m.pc == stop && m.fault == fault && 100 - m.remaining == steps, "unexpected page fault");
            if (fault != Fault::None) require(m.address == stop, "wrong fault address");
            require(!lazy.page_stats().resident(), "zero-limit cache grew");
        };
        run(base, 2, Fault::Undefined, base + 4);
        run(base + 8, 2, Fault::None, exit_pc);
        run(base + 12, 1, Fault::Undefined, base + 12);
        run(base + 20, 1, Fault::Undefined, base + 20);
        run(base + 24, 1, Fault::Return, base + 28);
        run(base + 2, 0, Fault::Return, base + 2);
        run(text_base, 4, Fault::None, exit_pc);
    }
}

void hot_edges() {
    // A loop split exactly at a 16 KiB boundary. The dispatcher may rebuild
    // a combined chunk between any two guest instructions, even near a fault.
    std::vector<Word> v(stride + 2);
    v[stride - 1] = 0xf1000400; // SUBS X0, X0, #1
    v[stride] = 0xb5ffffe0;     // CBNZ X0, -4
    v[stride + 1] = ret;
    Execution control, lazy;
    control.add(v, base);
    lazy.add_paged(v, base);
    for (unsigned limit : {1, 7, 64}) {
        for (unsigned budget : {2047, 2048, 2049, 2050, 2051, 2399, 2400, 2401, 3000}) {
            lazy.compile(limit);
            Machine m;
            m.pc = base + 4 * (stride - 1);
            m.x[0] = 1200;
            m.remaining = budget;
            auto expected = m;
            control.interpret(expected);
            lazy.run(m);
            require(m == expected, "merged code changed a boundary state");
            const auto s = lazy.page_stats();
            if (budget > 2050)
                require(s.merges == 1 && s.compiles == 3 && s.pages == 1 && !s.evictions &&
                        s.resident() < s.peak_bytes, "no hot edge merge");
        }
    }
    // Adjacent addresses in separate areas cannot be decoded as one array.
    constexpr Word a[] = {0xf1000400, br | (1 << 5)};
    constexpr Word b[] = {0xb4000040, br | (2 << 5), ret};
    Execution other;
    other.add_paged(a, base);
    other.add_paged(b, base + 8);
    other.compile();
    Machine m;
    m.pc = m.x[2] = base;
    m.x[1] = base + 8;
    m.x[0] = 3000;
    other.run(m);
    require(!m.x[0] && m.pc == exit_pc && !other.page_stats().merges &&
            other.page_stats().hits > 4096, "joined unrelated areas");
}

void concurrent() {
    Execution lazy;
    constexpr Word body[] = {add, add, ret};
    for (unsigned i = 0; i < 9; ++i) lazy.add_paged(body, base + i * Execution::page_bytes);
    lazy.compile(64, 8192);
    std::atomic<bool> ok{true};
    std::array<std::thread, 4> workers;
    for (unsigned t = 0; t < workers.size(); ++t) workers[t] = std::thread([&, t] {
        try {
            for (unsigned n = 0; n < 120; ++n) {
                Machine m;
                m.pc = base + ((n + t) % 9) * Execution::page_bytes;
                m.x[2] = n;
                lazy.run(m);
                if (m.x[2] != n + 2 || m.pc != exit_pc || m.fault != Fault::None) ok = false;
            }
        } catch (...) { ok = false; }
    });
    for (auto& worker : workers) worker.join();
    const auto s = lazy.page_stats();
    require(ok && s.hits + s.misses == 480 && s.regions == 9 && s.pages == 1 &&
            s.compiles == s.misses && s.evictions + 1 == s.compiles &&
            s.resident() <= s.peak_bytes && s.peak_bytes <= s.limit_bytes, "concurrent page eviction");
}
} // namespace

void test_paged() {
    transfers();
    boundaries();
    hot_edges();
    concurrent();
    std::cout << "PASS: sparse RX, region boundaries, hot merges, lazy traps, no-cache and 480 concurrent calls\n";
}
