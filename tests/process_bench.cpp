#include "process.hpp"
#include <array>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <string>
#include "../examples/hotcalls.c"

namespace {
using namespace ob;
using Clock = std::chrono::steady_clock;
using Path = std::filesystem::path;
enum class Work { Add, Counter, Bytes, Sparse };
struct Case {
    const char* name;
    const char* symbol;
    Work work;
    unsigned threads;
    bool large;
    unsigned iterations;
};
constexpr Case cases[] = {
    {"add", "hot_add", Work::Add, 1, false, 20000},
    {"add32", "hot_add", Work::Add, 32, false, 12000},
    {"counter", "hot_counter", Work::Counter, 1, false, 10000},
    {"counter32", "hot_counter", Work::Counter, 32, false, 8000},
    {"bytes4096", "hot_bytes", Work::Bytes, 1, false, 500},
    {"add_bss", "hot_add", Work::Add, 1, true, 1024},
    {"sparse_bss", "hot_store", Work::Sparse, 1, true, 1024},
};

long long elapsed(Clock::time_point start) {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
}

void benchmark(const Path& dir, Case task, int samples, GuestProcess::Checkpoint mode) {
    const Path path = dir / (task.large ? "libhot_bss.so" : "libhot.so");
    const auto start = Clock::now();
    GuestProcess process(path, {}, false, 100000, mode);
    const auto load_ns = elapsed(start);
    auto tid = process.main_thread();
    for (unsigned i = 1; i < task.threads; ++i) tid = process.attach();
    const auto address = process.image().root().exports().at(task.symbol).address;
    const auto initial = process.stats();
    auto count = task.iterations;
    constexpr unsigned block = 4096;
    std::array<Byte, block> in{}, reference{};
    for (unsigned i = 0; i < block; ++i) in[i] = reference[i] = Byte(i * 13 + 7);
    U64 x = 173, expected = x;
    per_thread = 7;
    total = 19;
    arena[0] = 0;
    arena[131071] = 0;

    const auto native = [&](unsigned n) {
        const auto t = Clock::now();
        switch (task.work) {
        case Work::Add:
            for (unsigned i = 0; i < n; ++i) expected = hot_add(expected, i + 1);
            break;
        case Work::Counter:
            for (unsigned i = 0; i < n; ++i) expected = hot_counter(expected);
            break;
        case Work::Bytes:
            for (unsigned i = 0; i < n; ++i) hot_bytes(reference.data(), block, Byte(i + 1));
            break;
        case Work::Sparse:
            for (unsigned i = 0; i < n; ++i) expected = hot_store(expected);
            break;
        }
        return elapsed(t);
    };
    const auto translated = [&](unsigned n) {
        const auto t = Clock::now();
        switch (task.work) {
        case Work::Add:
            for (unsigned i = 0; i < n; ++i) {
                const std::array args{AbiValue::integer(x), AbiValue::integer(U64(i + 1))};
                x = process.call_at(tid, address, args, AbiType::U64).value.lo;
            }
            break;
        case Work::Counter:
        case Work::Sparse:
            for (unsigned i = 0; i < n; ++i) {
                const std::array args{AbiValue::integer(x)};
                x = process.call_at(tid, address, args, AbiType::U64).value.lo;
            }
            break;
        case Work::Bytes:
            for (unsigned i = 0; i < n; ++i) {
                const std::array args{AbiValue{AbiType::Ptr, data_base}, AbiValue::integer(block),
                                      AbiValue::integer(Byte(i + 1))};
                process.call_at(tid, address, args, AbiType::Void, in);
            }
            break;
        }
        return elapsed(t);
    };
    for (int sample = -1; sample < samples; ++sample) {
        const unsigned iterations = sample == -1 ? 32 : count;
        const auto before = process.stats();
        long long host, guest;
        if (sample % 2) {
            guest = translated(iterations);
            host = native(iterations);
        } else {
            host = native(iterations);
            guest = translated(iterations);
        }
        const auto after = process.stats();
        if (x != expected || in != reference || after.calls - before.calls != iterations)
            throw std::runtime_error(std::string("benchmark result mismatch in ") + task.name);
        const bool journal = mode == GuestProcess::Checkpoint::Journal;
        if (after.journal.completed - before.journal.completed != (journal ? iterations : 0))
            throw std::runtime_error("unexpected checkpoint policy");
        if (sample < 0) continue;
        const auto backup = journal ? after.journal.backup_bytes - before.journal.backup_bytes :
            iterations * (initial.tls_bytes + initial.shared_data_bytes);
        std::cout << "{\"case\":\"" << task.name << "\",\"sample\":" << sample
                  << ",\"threads\":" << task.threads << ",\"calls\":" << iterations
                  << ",\"host_ns\":" << host << ",\"guest_ns\":" << guest
                  << ",\"load_ns\":" << load_ns << ",\"steps\":" << after.steps - before.steps
                  << ",\"mapped\":" << initial.code_bytes << ",\"tls\":" << initial.tls_bytes
                  << ",\"shared\":" << initial.shared_data_bytes << ",\"backup_bytes\":" << backup
                  << ",\"journal_capacity\":" << after.journal.retained_bytes
                  << ",\"check\":" << (task.work == Work::Bytes ? in[0] : x) << "}\n";
    }
    process.close();
}
} // namespace

int main(int argc, char** argv) {
    try {
        if (argc < 2 || argc > 4) throw std::runtime_error("ob-bench library_dir [samples [journal|copy]]");
        const int samples = argc >= 3 ? std::stoi(argv[2]) : 15;
        const std::string_view mode = argc >= 4 ? argv[3] : "journal";
        if (mode != "journal" && mode != "copy") throw std::runtime_error("invalid checkpoint mode");
        if (samples < 1 || samples > 100) throw std::runtime_error("samples outside 1..100");
        for (const auto& task : cases) benchmark(argv[1], task, samples,
            mode == "copy" ? GuestProcess::Checkpoint::FullCopy : GuestProcess::Checkpoint::Journal);
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
