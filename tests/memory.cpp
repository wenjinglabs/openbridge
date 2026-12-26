#include "journal.hpp"
#include <algorithm>
#include <iostream>
#include <random>

namespace {
using namespace ob;
constexpr Word ret = 0xd65f03c0;
constexpr U64 globals = 0x110000;
struct Access {
    Word code;
    Word size; // total bytes, including both registers for pairs
    int offset = 0;
};

void check(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

unsigned boundary_cases() {
    // Explicit widths and displacements keep the address generator independent
    // of the decoder. x0 is both address and result for the first load.
    constexpr Access forms[] = {
        {0xf9400000,8}, {0xf9000000,8}, {0xa9007c1f,16}, {0xa9404008,16},
        {0x29400c02,8}, {0x29000801,8}, {0xfd40001f,8}, {0xbd00001f,4},
        {0xf940001f,8}, {0x3dc0001f,16}, {0x3d80001f,16}, {0x2d400400,8},
        {0x6d007c1e,16}, {0xf900001f,8}, {0x39c00001,1}, {0x79800001,2},
        {0x69400801,8}, {0x7900000f,2}, {0x79400010,2}, {0x39000011,1},
        {0x39400012,1}, {0x79c00009,2}, {0x3980000f,1}, {0xb9800010,4},
        {0xf87f7801,8}, {0xf90007ab,8,8}, {0xb9000a0f,4,8}, {0xb9400a16,4,8},
        {0xf97ffc07,8,32760}, {0xf93ffc06,8,32760}, {0xf84ffc10,8,255}, {0xf8100c01,8,-256},
        {0xf85f4c01,8,-12}, {0xf800c401,8}, {0xade00c02,32,-1024}, {0xac9f8c02,32},
        {0xada00fe2,32,-1024}, {0xacdf97e4,32}, {0x3d8007fe,16,16}, {0x394007e5,1,1},
        {0xa9bf7bfd,16,-16}, {0xa8c17bfd,16}, {0xf8647811,8}, {0xf8247812,8},
        {0xf8644801,8}, {0xf824f807,8}, {0x3ca46bff,16}, {0xb864d803,4},
        {0x78245803,2}, {0x3ce47800,16}, {0x3ca46801,16}
    };
    std::mt19937_64 rng(50501);
    unsigned count = 0;
    Machine base;
    auto block = base.heap.allocate(1025);
    base.regions.push_back({globals, true, std::vector<Byte>(2048), globals + 128, globals + 192});
    for (auto view : {base.write(block, 1025), std::span<Byte>(base.data), std::span<Byte>(base.stack),
                       std::span<Byte>(base.regions[0].bytes)})
        for (auto& value : view) value = Byte(rng());
    for (auto form : forms) {
        const Word words[] = {0x9100058c, form.code, 0x9100058c, ret}; // ADD X12, X12, #1 before and after
        Execution exec;
        exec.add(words, text_base);
        exec.compile();
        for (unsigned i = 0; i < 320; ++i) {
            Machine initial(base);
            const auto width = form.size;
            for (unsigned j = 0; j < 30; ++j) initial.x[j] = rng();
            for (auto& v : initial.v) v = {rng(), rng()};
            initial.readonly = (rng() & 3) == 0;
            initial.data_size = (i % 13 == 0) ? region_size + 1 : (i % 17 == 0) ? 0 :
                                (i % 9 == 0) ? width - 1 : (rng() & 1) ? region_size : 64;
            const auto reg = (form.code >> 5) & 31;
            U64 start = data_base, size = initial.data_size;
            switch (i / 10 % 8) {
            case 1: case 2: start = stack_base; size = region_size; break;
            case 3: start = block; size = 1025; break;
            case 4: start = globals; size = 2048; break;
            case 5: start = globals + 128; size = 64; break;
            case 6: start = ~U64(15); size = 16; break;
            }
            const U64 positions[] = {start, start - 1, start + size - width, start + size - width + 1,
                                     start + size, start + size - 1, start + (rng() & 15),
                                     start + (rng() % std::max<U64>(size,1)), start + (rng() & 63), start};
            U64 addr = positions[i % 10];
            if (i % 5 == 0) initial.exclusive = {addr, 8};
            if (i % 7 == 0) initial.exclusive = {addr + width, 4};
            if (i % 11 == 0) initial.exclusive = {addr - 4, 8};
            const U64 index = initial.x[4] = i % 10 == 9 ? ~U64(0) - 1 : rng();
            U64 displacement = U64(form.offset);
            switch (form.code) {
            case 0xf8647811: case 0xf8247812: case 0xf824f807: displacement = index << 3; break;
            case 0x3ca46bff: case 0x3ca46801: displacement = index; break;
            case 0x3ce47800: displacement = index << 4; break;
            case 0xf8644801: displacement = Word(index); break;
            case 0x78245803: displacement = U64(Word(index)) << 1; break;
            case 0xb864d803: displacement = U64(std::int32_t(index)) << 2; break;
            }
            if (reg == 31) {
                initial.sp = addr - displacement;
                if (i & 1) initial.sp &= ~U64(15);
            } else initial.x[reg] = addr - displacement;
            initial.remaining = (i % 13 < 4) ? i % 13 : 64;
            Machine expected(initial), actual(initial);
            exec.interpret(expected);
            exec.run(actual);
            if (!(expected == actual)) {
                std::cerr << "memory mismatch, encoding " << std::hex << form.code << " at "
                          << addr << std::dec << " case " << i << '\n';
                throw std::runtime_error("JIT and interpreter memory mismatch");
            }
            ++count;
        }
    }
    return count;
}

void windows() {
    // Every group of eight base registers collides with the previous group.
    // Interleave a complete pass with partial repeats and non-aligned bases.
    std::vector<Word> words;
    for (unsigned pass = 0; pass < 4; ++pass) {
        for (unsigned i = 0; i < 24; ++i) {
            const auto rn = ((i * 7 + pass * 3) % 24) << 5;
            words.push_back(0xf9400019 | rn); // ldr x25,[xn]
            words.push_back(0x91000739);      // add x25,x25,#1
            words.push_back(0xf9000419 | rn); // str x25,[xn,#8]
            words.push_back(0x3dc0001f | rn); // ldr q31,[xn]
            words.push_back(0x3d80041f | rn); // str q31,[xn,#16]
        }
    }
    words.push_back(ret);
    Execution exec;
    exec.add(words, text_base);
    Machine initial;
    initial.data_size = 33;
    initial.x[0] = data_base + 1;
    for (unsigned i = 1; i < 24; ++i) {
        initial.x[i] = initial.heap.allocate(32 + i) + i;
        auto data = initial.write(initial.x[i], 32);
        check(data.size() == 32, "invalid heap fixture");
        for (unsigned n = 0; n < 32; ++n) data[n] = Byte(31 * i + n);
    }
    unsigned count = 0;
    auto compare = [&](const Machine& input) {
        auto expected = input, observed = input;
        exec.interpret(expected);
        exec.run(observed);
        check(expected == observed, "wrong span, register, heap, PC or budget");
        ++count;
    };
    for (unsigned block : {1, 7, 64}) {
        exec.compile(block);
        for (unsigned n = 0; n <= words.size() + 1; ++n) {
            initial.remaining = n;
            compare(initial);
        }
        for (unsigned i = 0; i < 24; ++i) {
            for (unsigned over : {0, 1, 17, 25, 32}) {
                auto s = initial;
                s.remaining = ~U64(0);
                s.x[i] += over;
                compare(s);
            }
        }
        auto readonly = initial;
        readonly.readonly = true;
        readonly.remaining = U64(1) << 63;
        compare(readonly);
    }
    std::cout << "PASS: " << count << " interleaved memory windows and exact budget refunds\n";
}

void vector_loops() {
    // ADD address, ADD offset, LDP, CMP #256, two vector ops, STP, B.NE.
    std::mt19937_64 rng(2187);
    for (Word op : {0x4e208400u, 0x6e608400u, 0x4ea08400u, 0x6ee08400u, 0x4e20d400u}) {
        for (bool alias : {false, true}) {
            // The alias variant uses a loop-carried value instead of an invariant.
            const Word src = alias ? 1u << 16 : 0;
            const Word words[] = {0x8b0802a9, 0x91008108, 0xad400921, 0xf104011f,
                                  op | src | 0x21, op | src | 0x42, 0xad000921, 0x54ffff21, ret};
            Execution exec;
            exec.add(words, text_base);
            exec.compile();
            for (unsigned i = 0; i < 100; ++i) {
                Machine initial;
                initial.data_size = i % 11 ? 300 : 195;
                initial.readonly = i % 17 == 0;
                initial.x[21] = (i % 3 ? data_base : stack_base) + (i % 8);
                if (i % 13 == 0) initial.x[21] = stack_base + region_size - 200;
                initial.x[8] = i % 7 == 0 ? 1 : i % 2 * 32;
                initial.remaining = i < 66 ? i : 80;
                if (i % 19 == 0) initial.exclusive = {initial.x[21], 4};
                initial.v[0] = {rng(), rng()};
                for (auto dst : {initial.data.data(), initial.stack.data()})
                    for (unsigned j = 0; j < 300; ++j) dst[j] = Byte(rng());
                if (i == 80) {
                    initial.v[0] = {0x3f8000003f800000, 0x3f8000003f800000};
                    initial.data.fill(0);
                    initial.data[102] = 0x81; // signaling NaN partway through
                    initial.data[103] = 0x7f;
                }
                Machine expected(initial), actual(initial);
                exec.interpret(expected);
                exec.run(actual);
                check(expected == actual, "vector loop guest state or budget mismatch");
            }
        }
    }
}

void loan_windows() {
    struct Loans final : GuestServices {
        void prepare(Machine&) override {}
        void invoke(Machine& s) override {
            // Invalidate the entire mapping at the service. Reusing
            // the previous span must fault, even at the same register base.
            s.regions.at(loan_region).bytes.clear();
            loan_region = ~std::size_t{};
        }
    } hints;
    constexpr auto base = GuestServices::loan_begin;
    constexpr Word load = 0xf9400001, store = 0xf9000002;
    for (const Word op : {load, store, 0xa9400c01u, 0xa9000c02u, 0xf9400401u, 0xf9000402u}) {
        const Word words[] = {op, ret};
        Execution code;
        code.add(words, text_base);
        code.compile();
        for (const unsigned n : {0u, 1u, 7u, 8u, 15u, 16u}) {
            for (unsigned variant = 0; variant < 6; ++variant) {
                Machine s;
                s.regions.push_back({base, variant != 1, std::vector<Byte>(n, 42)});
                hints.loan_region = variant == 5 ? 1 : 0;
                if (variant == 2) s.regions[0].relro_end = base + 10;
                if (variant == 3) s.exclusive = {base, 8};
                s.x[0] = base + (variant == 4 ? 1 : 0);
                s.x[2] = 71;
                Machine expected(s);
                code.interpret(expected);
                code.run(s, &hints);
                check(s == expected, "returned loan window mismatch");
            }
        }
    }
    Machine s;
    s.regions.push_back({base, true, std::vector<Byte>(8, 3)});
    hints.loan_region = 0;
    WriteJournal log;
    {
        WriteJournal::Transaction tx(log, s);
        // A persistent region cannot bypass rollback even with a bad hint.
        Execution code;
        const Word ops[] = {store, ret};
        code.add(ops, text_base);
        code.compile();
        s.x[0] = base;
        code.run(s, &hints);
        check(s.fault == Fault::None && s.regions[0].bytes[0] == 0, "loan journal write");
    }
    check(s.regions[0].bytes[0] == 3 && log.stats().backup_bytes == 8, "loan journal rollback");
    const Word stale[] = {load, 0xd63f00a0, load, 0xd65f00c0}; // BLR X5, RET X6
    Execution code;
    code.add(stale, text_base);
    code.compile();
    s.x[0] = base;
    s.x[5] = GuestServices::base;
    s.x[6] = exit_pc;
    code.run(s, &hints);
    check(s.fault == Fault::Read && s.pc == text_base + 8 && s.address == base, "stale loan survived release");

    // A derived iterator resolves its span on the first miss. The next
    // access, through the same slot, must still enforce the entire width
    // and the immutable view, even if the backing region says writable.
    const std::array<Byte, 16> values{12, 0, 0, 0, 0, 0, 0, 0, 39};
    for (const auto op : {0xf9400522u, 0xf9400922u, 0xf9000522u}) {
        Machine m;
        m.x[0] = m.x[9] = base;
        hints.loan_region = 0;
        m.regions.push_back({base, true, {}});
        m.regions[0].share(std::shared_ptr<const Byte>{}, values);
        check(m.write(base, 1).empty(), "writable lease");
        const Word cases[] = {0xf9400121, op, ret}; // LDR X1,[X9], then load or store
        Execution reads;
        reads.add(cases, text_base);
        reads.compile();
        auto expected = m;
        reads.interpret(expected);
        reads.run(m, &hints);
        check(m == expected && m.x[1] == 12 && values[8] == 39, "derived loan iterator");
    }
}

void stack_iterators() {
    // LDR X1,[X9] fills a non-SP slot. A subsequent STR through that
    // iterator must still lower stack_floor for a write below the old floor.
    for (const auto store : {0xf9000122u, 0xf81f8122u, 0xf9000522u}) {
        const Word ops[] = {0xf9400121, store, ret};
        Execution code;
        code.add(ops, text_base);
        code.compile();
        for (const auto floor : {0u, 32u, 40u, 64u, 16384u}) {
            for (const auto offset : {0u, 32u, 40u, 16376u}) {
                for (const bool reserved : {false, true}) {
                    Machine m;
                    m.stack_floor = floor;
                    m.x[9] = stack_base + offset;
                    m.x[2] = 0xaabbccdd;
                    if (reserved) m.exclusive = {m.x[9], 8};
                    Machine expected(m);
                    code.interpret(expected);
                    code.run(m);
                    check(m == expected, "stack iterator bounds, erasure floor or reservation");
                }
            }
        }
    }
    // Narrow accesses use the cached suffix. The second store can extend
    // below that suffix, and must then go through the checked path.
    const Word narrow[] = {0x39400121, 0x39000122, 0x381ff122, ret};
    Execution code;
    code.add(narrow, text_base);
    code.compile();
    for (const auto floor : {0u, 1u, 2u, 16384u}) {
        Machine s;
        s.x[9] = stack_base + 1;
        s.x[2] = 91;
        s.stack_floor = floor;
        Machine expected(s);
        code.interpret(expected);
        code.run(s);
        check(s == expected && !s.stack_floor && s.stack[0] == 91 && s.stack[1] == 91, "narrow stack window");
    }
}

void transactions() {
    // Alternate between a preexisting allocation (journaled), a new one,
    // and the input buffer. Store through SP and frame pointer too.
    constexpr Word words[] = {
        0xf9400025, 0xf9000426, 0xf9400047, 0xf9000448, 0xf9000029, 0xf940000a,
        0xf900040b, 0xf9000049, 0xf81f83e9, 0xf90003ac, ret
    };
    Execution exec;
    exec.add(words, text_base);
    exec.compile();
    for (unsigned scenario = 0; scenario < 4; ++scenario) {
        Machine s;
        WriteJournal log;
        const auto old = s.heap.allocate(4104);
        const auto before = s.heap;
        U64 fresh{};
        {
            WriteJournal::Transaction tx(log, s);
            s.data_size = 32;
            s.readonly = scenario == 2;
            fresh = s.heap.allocate(16);
            s.x[0] = data_base;
            s.x[1] = old + 4088;
            s.x[2] = fresh;
            s.x[6] = 11; s.x[8] = 22; s.x[9] = 33; s.x[11] = 44; s.x[12] = 55;
            s.x[29] = stack_base + 32;
            if (scenario == 3) s.remaining = 9;
            exec.run(s);
            check(s.read(old + 4096,1)[0] == 11 && s.read(old + 4088,1)[0] == 33 &&
                  s.read(fresh + 8,1)[0] == 22, "heap switch");
            if (scenario == 2) {
                check(s.fault == Fault::Write && s.pc == text_base + 6 * 4 &&
                      s.address == data_base + 8 && s.remaining == 99993, "readonly after heap access");
            } else if (scenario == 3) {
                check(s.fault == Fault::Budget && s.pc == text_base + 9 * 4 &&
                      s.stack_floor == region_size-8, "stack write budget");
            } else {
                check(s.fault == Fault::None && s.data[8] == 44 && s.stack_floor == 32 &&
                      s.stack[region_size-8] == 33 && s.stack[32] == 55, "stack through SP and FP");
                if (scenario == 1) tx.commit();
            }
        }
        check(log.stats().backup_bytes == 4104, "wrong heap page backup");
        check(s.stack_floor == region_size && std::all_of(s.stack.begin(), s.stack.end(),
              [](Byte b) { return b == 0; }), "uncleared stack bytes");
        if (scenario == 1) {
            check(s.heap.stats().blocks == 2 && s.read(old + 4096,1)[0] == 11 &&
                  s.read(fresh,1)[0] == 33 && s.heap.release(fresh), "heap commit");
        } else check(s.heap == before, "heap rollback");
        s.x[1] = fresh;
        s.remaining = 500;
        exec.run(s);
        check(s.fault == Fault::Read && s.pc == text_base && s.address == fresh && s.remaining == 499,
              "stale heap window reused");
    }
}
} // namespace

void test_memory() {
    const unsigned count = boundary_cases();
    windows();
    vector_loops();
    loan_windows();
    stack_iterators();
    transactions();
    std::cout << "PASS: " << count << " memory comparisons, stack, reservations, heap/loan windows and rollback\n";
}
