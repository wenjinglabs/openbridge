#pragma once

// Diagnostic builds only. Never include the sampled calls in release timings.
// Measure one in 32 outer calls, discarding the first 256 per thread and slot.
// Samples include the clock cost. Back-to-back readings provide a local floor.
#ifdef OB_PROFILE_ART
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdint>

namespace ob::profile {
using Tick = std::uint64_t;
inline Tick now() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}
enum Point { Zero, Calibration, Dispatch, Arguments, Frame, Execution, Commit, Return, Count };
struct Sample {
    std::array<Tick,Count> stamp{};
    Tick service_ns{}, services{};
    void mark(Point p) { stamp[p] = now(); }
};
inline thread_local Sample* current;
inline thread_local unsigned depth;
struct Service {
    Sample* sample = depth == 1 ? current : nullptr;
    Tick start = sample ? now() : 0;
    ~Service() {
        if (!sample) return;
        sample->service_ns += now() - start;
        ++sample->services;
    }
};
struct Call {
    unsigned index;
    Sample sample;
    struct Stats {
        Tick calls{}, count{}, service_ns{}, services{};
        std::array<Tick,Count> total{};
    };
    Stats* totals = nullptr;
    explicit Call(unsigned id) : index(id) {
        static thread_local Stats stats[256]{};
        if (++depth != 1 || id >= 256) return;
        auto& row = stats[id];
        if (++row.calls <= 256 || (row.calls % 32) != 0) return;
        totals = &row;
        current = &sample;
        sample.mark(Zero);
        sample.mark(Calibration);
    }
    ~Call() {
        --depth;
        if (!totals) return;
        sample.mark(Return);
        current = nullptr;
        auto& row = *totals;
        for (int i = 1; i < Count; ++i)
            if (sample.stamp[i] < sample.stamp[i-1]) return; // trap or specialized entry
        for (int i = 1; i < Count; ++i)
            row.total[i] += sample.stamp[i] - sample.stamp[i-1];
        row.service_ns += sample.service_ns;
        row.services += sample.services;
        ++row.count;
        if ((row.count & (row.count - 1)) || row.count < 128) return;
        std::fprintf(stderr, "OB_PROFILE %u %llu", index, static_cast<unsigned long long>(row.count));
        for (int i = 1; i < Count; ++i)
            std::fprintf(stderr, " %llu", static_cast<unsigned long long>(row.total[i]));
        std::fprintf(stderr, " %llu %llu\n", static_cast<unsigned long long>(row.service_ns),
                     static_cast<unsigned long long>(row.services));
    }
};
inline void mark(Point p) {
    if (current && depth == 1) current->mark(p);
}
} // namespace ob::profile
#define OB_SAMPLE_CALL(slot) ob::profile::Call sampling(slot)
#define OB_SAMPLE_SERVICE() ob::profile::Service service_sample
#define OB_SAMPLE_POINT(point) ob::profile::mark(ob::profile::point)
#else
#define OB_SAMPLE_CALL(slot) ((void)0)
#define OB_SAMPLE_SERVICE() ((void)0)
#define OB_SAMPLE_POINT(point) ((void)0)
#endif
