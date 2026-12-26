#include "call.hpp"
#include "journal.hpp"
#include <algorithm>
#include <iostream>
#include <random>

namespace {
using namespace ob;
void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

void cross_pages() {
    constexpr U64 base = 0x100003;
    constexpr auto page = WriteJournal::page_bytes;
    Machine s;
    s.regions.push_back({base, true, std::vector<Byte>(page * 2 + 21, 0x51)});
    s.regions.push_back({base + 0x10000, false, std::vector<Byte>(5)});
    s.regions[0].relro_start = base + 3;
    s.regions[0].relro_end = base + 15;
    s.finalizers.push_back({0x10000, 1, 2});
    s.tp = 0x345000;
    const Machine original = s;
    WriteJournal journal;
    {
        WriteJournal::Transaction rollback(journal, s);
        check(!s.write(base + 2, 2).size() && !s.write(base + 0x10000, 1).size() &&
              !s.write(base + 2*page + 20, 2).size(), "permissions bypassed journal");
        auto bytes = s.write(base + page - 1, page + 22);
        check(bytes.size() == page + 22, "spanning write failed");
        std::fill(bytes.begin(), bytes.end(), Byte(0x77));
        s.write(base + page, 1)[0] = 0x90;
        s.write(base + page + 1, 1)[0] = 0x91;
        s.finalizers.clear();
        s.tp = 0x1234;
        // Appending per-call mappings can move the persistent region objects.
        for (U64 i = 0; i < 64; ++i)
            s.regions.push_back({base + 0x20000 + i*32, true, std::vector<Byte>(4)});
        s.write(s.regions.back().base, 1)[0] = 1;
        std::vector<Byte>().swap(s.regions.back().bytes);
        s.write(stack_base + 4, 1)[0] = 0xff;
        const std::array<AbiValue, 9> args{AbiValue::integer(1), AbiValue::integer(2), AbiValue::integer(3),
              AbiValue::integer(4), AbiValue::integer(5), AbiValue::integer(6), AbiValue::integer(7),
              AbiValue::integer(8), AbiValue::integer(9)};
        CallFrame::prepare(s, args, AbiType::Void);
        check(s.stack[region_size - 16] == 9 && s.stack[region_size - 8] == 0, "call argument stack");
        s.fault = Fault::Read;
    }
    check(s == original && journal.stats().rolled_back == 1, "rollback lost original machine");
    check(journal.stats().backup_bytes == page * 2 + 21, "journal copied a page twice");
    {
        WriteJournal::Transaction commit(journal, s);
        s.write(base + 2 * page, 1)[0] = 7;
        s.finalizers.push_back({0x20000, 9, 10});
        commit.commit();
    }
    check(s.read(base + 2*page, 1)[0] == 7 && s.finalizers.size() == 2 &&
          journal.stats().backup_bytes == page*2 + 42, "trailing page size");
    {
        WriteJournal::Transaction rollback(journal, s);
        s.write(base + 2 * page, 1)[0] = 8;
    }
    check(s.read(base + 2*page, 1)[0] == 7, "stale page flag on second call");
}

void randomized() {
    constexpr U64 base = 0x240123;
    constexpr std::size_t size = 1024 * 1024 + 1;
    Machine s;
    WriteJournal journal;
    s.regions.push_back({base, true, std::vector<Byte>(size, 7)});
    s.regions.push_back({base + size, true, std::vector<Byte>(21, 4)});
    const Machine saved = s;
    {
        WriteJournal::Transaction tx(journal, s);
        const auto all = s.write(base, size);
        std::fill(all.begin(), all.end(), Byte(1));
    }
    check(s == saved && journal.stats().peak_bytes == size &&
          journal.stats().retained_bytes < WriteJournal::keep_bytes, "large undo log not released");
    std::mt19937 rng(3187);
    for (int test = 0; test < 64; ++test) {
        const bool commit = (rng() & 1) != 0;
        Machine expected = s;
        {
            WriteJournal::Transaction tx(journal, s);
            for (unsigned i = 0; i < 140; ++i) {
                const auto index = rng() % 2;
                auto& region = expected.regions[index];
                const auto offset = rng() % region.bytes.size();
                const auto count = std::min<std::size_t>(rng() % 8989 + 1, region.bytes.size() - offset);
                const auto value = Byte(rng());
                auto bytes = s.write(region.base + offset, count);
                check(bytes.size() == count, "journal span mismatch");
                std::fill(bytes.begin(), bytes.end(), value);
                if (commit) std::fill_n(region.bytes.data() + offset, count, value);
            }
            if (commit) tx.commit();
        }
        check(s == expected, "journal differs from independent whole-image snapshot");
    }
    journal.release();
    check(!journal.stats().retained_bytes, "journal did not release retained memory");
}
} // namespace

void test_journal() {
    cross_pages();
    randomized();
    std::cout << "PASS: page journal, stack and callback rollback, 8960 overlapping writes vs full copies\n";
}
