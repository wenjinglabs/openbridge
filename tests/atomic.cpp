#include "process.hpp"
#include <algorithm>
#include <array>
#include <iostream>
#include <thread>

namespace {
using namespace ob;
constexpr Word ret = 0xd65f03c0, nop = 0xd503201f;
constexpr Word ldxr = 0xc85f7c01, stxr = 0xc8027c03; // [x0], data x1/x3, status w2
constexpr Word ldaxp = 0xc87f8801, stlxp = 0xc8259003;
constexpr Word ldadd = 0xf8240005, ldar = 0xc8dffc01, stlr = 0xc89ffc01;
void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

Machine execute(std::initializer_list<Word> words, const Machine& initial) {
    auto program = std::make_shared<Program>(std::span(words.begin(), words.size()));
    NativeFunction jit(program);
    Machine expected = initial, actual = initial;
    program->interpret(expected);
    jit.run(actual);
    check(expected == actual, "atomic JIT mismatch");
    return actual;
}

void fault_checks() {
    Machine s;
    s.x[0] = data_base;
    s.data_size = 16;
    s.data[0] = 22;
    s.x[2] = 123;
    s.x[3] = 42;
    s.x[4] = 8;
    auto run = [&](std::initializer_list<Word> words) { return execute(words, s); };
    auto got = run({ldxr, 0x39000c04, stxr, ret}); // STRB w4, [x0,#3]
    check(got.x[1] == 22 && got.x[2] == 1 && got.data[0] == 22 && got.data[3] == 8 &&
          !got.exclusive.size, "write did not break overlapping reservation");
    got = run({ldxr, 0xf9000404, stxr, ret}); // STR x4, [x0,#8]
    check(got.x[2] == 0 && got.data[0] == 42 && got.data[8] == 8, "disjoint write broke reservation");
    got = run({0x885ffc01, stxr, ret}); // LDAXR w1, [x0]
    check(got.x[2] == 1 && got.data == s.data, "wrong-width reservation");
    got = run({stxr, ret});
    check(got.x[2] == 1 && got.data == s.data, "exclusive store without reservation");
    got = run({ldaxp, stlxp, ret});
    check(got.x[1] == 22 && got.x[2] == 0 && got.x[5] == 0 && got.data[0] == 42 &&
          got.data[8] == 8, "exclusive pair");
    s.data_size = 12;
    got = run({ldaxp, ret});
    check(got.fault == Fault::Read && got.x == s.x && !got.exclusive.size, "partial pair read");
    s.exclusive = {data_base, 16};
    got = run({stlxp, ret});
    check(got.fault == Fault::Write && got.x == s.x && got.data == s.data, "partial pair write");
    s.exclusive = {};
    s.data_size = 16;
    s.x[0]++;
    got = run({nop, nop, ldadd, nop, ret});
    check(got.fault == Fault::AtomicAlignment && got.pc == text_base + 8 &&
          got.address == data_base + 1 && got.remaining == s.remaining - 3 &&
          got.x == s.x && got.data == s.data, "unaligned RMW PC and budget");
    s.sp -= 8;
    check(run({0x88dfffe1, ret}).fault == Fault::StackAlignment, "misaligned stack");
    s.sp += 8;
    s.x[0]--;
    s.readonly = true;
    check(run({ldar, ret}).x[1] == 22 && run({stlr, ret}).fault == Fault::Write &&
          run({ldadd, ret}).fault == Fault::Write && run({ldxr, stxr, ret}).fault == Fault::Write,
          "read-only atomic page");
    s.readonly = false;
    s.remaining = 1;
    got = run({ldxr, stxr, ret});
    check(got.fault == Fault::Budget && got.pc == text_base + 4 && got.exclusive.size == 8 &&
          got.data == s.data, "budget at reservation");
    got.fault = Fault::None;
    CallFrame::prepare(got, {}, AbiType::Void);
    check(!got.exclusive.size, "reservation survived ABI entry");
    check(run({0xd538062e, ret}).fault == Fault::Undefined, "unsupported CPUID read did not trap");
    for (const Word bad : {0xc8037c03u, 0xc8007c03u, 0xc87f8401u, 0x48217c46u, 0x48247c47u,
                           0xf8249005u, 0xc8df8001u, 0x2e014000u, 0x2ee14400u}) {
        try { run({bad, ret}); }
        catch (const DecodeError&) { continue; }
        throw std::runtime_error("unexpected atomic or SIMD encoding accepted");
    }
}

void concurrent(const std::filesystem::path& file, bool verify) {
    GuestProcess p(file, {}, verify);
    auto call = [&](std::string_view name, U64 a = 0, U64 b = 0) {
        const AbiValue args[] = {AbiValue::integer(a), AbiValue::integer(b)};
        return p.call(p.main_thread(), name, args, AbiType::U64).value.lo;
    };
    check(!call("capabilities"), "ARM64 auxiliary vector, properties or strncmp");
    call("set", 4);
    check(call("next", 2) == 4 && call("exchange", 8) == 6 && call("replace", 7, 15) == 8 &&
          call("get") == 8 && call("replace", 8, 15) == 8 && call("get") == 15, "atomic sequence");
    const AbiValue pair{AbiType::U128, 0xffff0000, 0x1122334455667788ULL};
    const AbiValue zero{AbiType::U128, 0, 0};
    auto change = [&](AbiValue expected, AbiValue desired) {
        const AbiValue args[]{expected, desired};
        return p.call(p.main_thread(), "change_pair", args, AbiType::U128).value;
    };
    check(change(zero, pair) == zero && change(zero, zero) == pair && change(pair, zero) == pair &&
          change(zero, zero) == zero, "128-bit compare-and-swap");
    try { call("bad", 1); throw std::runtime_error("faulting atomic call returned"); }
    catch (const AbiError&) {}
    check(call("get") == 15, "RMW rollback");
    call("set", 0);

    constexpr unsigned workers = 6, count = 200;
    std::array<U64, workers * count> sequence{};
    std::array<std::thread, workers> threads;
    std::array<std::exception_ptr, workers> errors{};
    for (unsigned i = 0; i < workers; ++i) {
        threads[i] = std::thread([&, i] {
            try {
                const auto thread = p.attach();
                const AbiValue one[]{AbiValue::integer(U64(1))};
                for (unsigned j = 0; j < count; ++j)
                    sequence[i * count + j] = p.call(thread, "next", one, AbiType::U64).value.lo;
                p.detach(thread);
            } catch (...) { errors[i] = std::current_exception(); }
        });
    }
    for (auto& thread : threads) thread.join();
    for (auto& e : errors) if (e) std::rethrow_exception(e);
    std::sort(sequence.begin(), sequence.end());
    for (unsigned i = 0; i < sequence.size(); ++i) check(sequence[i] == i, "duplicate or missing ticket");
    check(call("get") == sequence.size() && p.stats().threads == 1 && p.close().closed, "final counter");
}
} // namespace

void test_atomics(const char* dir) {
    fault_checks();
    for (auto name : {"libatomic_default.so", "libatomic_lse.so", "libatomic_llsc.so"})
        for (bool verify : {false, true}) concurrent(std::filesystem::path(dir) / name, verify);
    std::cout << "PASS: NDK default, LSE and LL/SC, 7200 serialized increments, CASP, reservations and RMW rollback\n";
}
