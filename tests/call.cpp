#include "call.hpp"
#include <cstring>
#include <iostream>
#include <xmmintrin.h>

namespace {
using namespace ob;
using T = AbiType;

void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

template<class F> void rejects(F test) {
    try { test(); }
    catch (const AbiError&) { return; }
    throw std::runtime_error("invalid call accepted");
}

U64 slot(const Machine& s, unsigned i) {
    U64 value;
    std::memcpy(&value, s.stack.data() + (s.sp - stack_base) + i * 8, 8);
    return value;
}

void general_arguments() {
    Machine typed;
    typed.x.fill(101);
    typed.v.fill({47, 99});
    const CallFrame::General values{0x50000, 0x7000000000010001ULL, ~U64(0), 0x123456789ULL};
    const AbiValue args[]{AbiValue::integer(values[0]), AbiValue::integer(values[1]),
                          AbiValue::integer(-1), AbiValue::integer(values[3])};
    Machine direct = typed;
    const auto a = CallFrame::prepare(typed, args, T::I32);
    const auto b = CallFrame::prepare_general(direct, values, T::I32);
    check(direct == typed && !b.stack_bytes(), "integer frame differs from typed frame");
    direct.x[0] = typed.x[0] = 0x80000001;
    direct.pc = typed.pc = exit_pc;
    check(a.result(typed) == b.result(direct), "integer return mismatch");
    ++direct.v[9].lo;
    rejects([&] { b.result(direct); });
    --direct.v[9].lo;
    ++direct.x[18];
    rejects([&] { b.result(direct); });
    rejects([&] { CallFrame::prepare_general(direct, values, T::I32); });
    direct.pc = text_base;
    --direct.sp;
    rejects([&] { CallFrame::prepare_general(direct, values, T::I32); });
}

void layout() {
    static_assert(AbiValue::integer(std::int8_t(-1)) == AbiValue{T::I8, ~U64(0)});
    static_assert(AbiValue::integer(std::uint32_t(42)) == AbiValue{T::U32, 42});
    Machine s;
    s.stack.fill(0xaa);
    std::vector<AbiValue> args(7, {T::U64, 10});
    args.push_back({T::Pair64, 20, 21});
    args.push_back({T::I8, ~U64(0)});
    args.push_back({T::U128, 30, 31});
    const auto frame = CallFrame::prepare(s, args, T::Pair64);
    check(frame.stack_bytes() == 48 && (s.sp & 15) == 0 && s.x[6] == 10 && s.x[7] == 0, "spill");
    check(slot(s, 0) == 20 && slot(s, 1) == 21 && slot(s, 2) == ~U64(0) &&
          slot(s, 3) == 0 && slot(s, 4) == 30 && slot(s, 5) == 31, "stack layout");
    check(s.stack[s.sp - stack_base - 1] == 0xaa, "write below argument area");
    rejects([&] { frame.result(s); });
    s.pc = exit_pc;
    check(frame.result(s) == AbiValue{T::Pair64, 10, 10}, "return values");
    for (unsigned r = 18; r <= 29; ++r) {
        ++s.x[r];
        rejects([&] { frame.result(s); });
        --s.x[r];
    }
    s.sp -= 16;
    rejects([&] { frame.result(s); });
    s = Machine{};
    const AbiValue wide[] = {{T::U64, 8}, {T::U128, 9, 10}, {T::Pair64, 11, 12}};
    CallFrame::prepare(s, wide, T::Void);
    check(s.x[0] == 8 && s.x[1] == 0 && s.x[2] == 9 && s.x[3] == 10 &&
          s.x[4] == 11 && s.x[5] == 12, "even register alignment");
    s.sp = stack_base + 16;
    auto prior = s;
    rejects([&] { CallFrame::prepare(s, args, T::Void); });
    check(s == prior, "stack failure state");
    s.sp = stack_base + 8;
    rejects([&] { CallFrame::prepare(s, {}, T::Void); });
    s = Machine{};
    args.assign(CallFrame::max_arguments, {T::U128, 42, 1});
    auto largest = CallFrame::prepare(s, args, T::U128);
    check(largest.stack_bytes() == (args.size() - 4) * 16, "argument cap");
    args.push_back({T::U64, 1});
    rejects([&] { CallFrame::prepare(s, args, T::Void); });
}

void floating() {
    static_assert(AbiValue::floating(1.0f) == AbiValue{T::F32, 0x3f800000});
    static_assert(AbiValue::floating(-0.0) == AbiValue{T::F64, 1ULL << 63});
    Machine s;
    std::vector<AbiValue> args(9, AbiValue::floating(1.5f));
    args.push_back(AbiValue::integer(7));
    args.push_back(AbiValue::floating(-2.0));
    s.v[8] = {11, 12};
    const auto frame = CallFrame::prepare(s, args, T::F32);
    check(s.v[7].lo == 0x3fc00000 && s.x[0] == 7 && frame.stack_bytes() == 16 &&
          slot(s, 0) == 0x3fc00000 && slot(s, 1) == 0xc000000000000000ULL, "float spill before integer");
    s.pc = exit_pc;
    s.v[8].hi++;
    s.v[0].lo |= 0xffff000000000000ULL;
    check(frame.result(s) == AbiValue::floating(1.5f), "ignore upper lanes");
    for (unsigned i = 8; i <= 15; ++i) {
        ++s.v[i].lo;
        rejects([&] { frame.result(s); });
        --s.v[i].lo;
    }
    s = Machine{};
    args.assign(9, AbiValue::integer(9));
    args.push_back(AbiValue::floating(2.0));
    CallFrame::prepare(s, args, T::F64);
    check(s.v[0].lo == 0x4000000000000000ULL && slot(s, 0) == 9, "integer spill before float");

    auto execute = [](Machine& state, std::initializer_list<Word> words) {
        Execution code;
        code.add({words.begin(), words.size()}, text_base);
        code.compile();
        Machine expected = state;
        code.interpret(expected);
        code.run(state);
        check(state == expected, "floating-point JIT mismatch");
    };
    s = Machine{};
    s.v[0] = {1, 42}; // minimum positive subnormal
    s.v[1] = {1, 99};
    s.v[31] = {~U64(0), ~U64(0)};
    const auto previous = _mm_getcsr();
    const unsigned custom = 0xbf81; // round down, flush results to zero, invalid sticky
    _mm_setcsr(custom);
    execute(s, {0x1e21281f, 0x1e2043e0, 0xd65f03c0}); // fadd s31,s0,s1; fmov s0,s31
    const unsigned restored = _mm_getcsr();
    _mm_setcsr(previous);
    check(restored == custom && !s.fpsr && s.v[0] == Vector128{2, 0} && s.v[31] == s.v[0], "MXCSR or upper lanes");
    // A mixed region can begin with plain memory and enter an FP block
    // through BR, including an interior target or an interpreter tail.
    for (unsigned dest : {2u, 3u, 4u, 6u, 7u}) {
        for (unsigned budget = 0; budget <= 10; ++budget) {
            s = Machine{};
            s.remaining = budget;
            s.x[0] = stack_base;
            s.x[5] = text_base + 4 * dest;
            s.v[0].lo = 0x3f800000;
            s.fpsr = Machine::fpsr_qc;
            _mm_setcsr(custom);
            execute(s, {0xf9400004, 0xd61f00a0, 0x1e211802, 0xd53b4422,
                        0xd51b443f, 0x14000001, 0xd53b4423, 0xd65f03c0});
            const auto caller = _mm_getcsr();
            _mm_setcsr(previous);
            check(caller == custom, "mixed-region JIT leaked MXCSR");
        }
    }
    s = Machine{};
    s.v[0] = {0x7f800001, 37};
    s.v[1] = {0x80000000, 53};
    // Unordered comparison, choose the raw signaling NaN with VS and
    // install NZCV=9 instead of comparing because GT is false for NaN.
    execute(s, {0x1e212000, 0x1e216c01, 0x1e21c409, 0xd65f03c0});
    check(s.v[1] == Vector128{0x7f800001, 0} && s.nzcv == 9 && s.fpsr == 1, "FCMP, FCSEL or FCCMP");
    s = Machine{};
    // A direct branch into an incomplete final block transfers control
    // to the interpreter. Collect flags before switching and never resurrect
    // flags from an outer region after the guest has cleared them.
    for (const U64 budget : {U64(6), U64(5), U64(2), U64(1000)}) {
        s = Machine{};
        s.v[0].lo = 0x3f800000;
        s.remaining = budget;
        s.fpsr = Machine::fpsr_qc;
        _mm_setcsr(custom);
        execute(s, {0x1e211802, 0x14000001, 0xd53b4422, 0xd51b443f, 0xd53b4423, 0xd65f03c0});
        const auto returned = _mm_getcsr();
        _mm_setcsr(previous);
        check(returned == custom, "leaked floating status to caller");
        check(s.fault == (budget < 6 ? Fault::Budget : Fault::None), "FPSR budget mismatch");
        const auto saved = Machine::fpsr_qc | 2u;
        check(s.fpsr == (budget == 2 ? saved : 0) && s.x[2] == (budget == 2 ? 0 : saved)
              && !s.x[3], "FPSR clear or merge at interpreter fallback");
    }
    s = Machine{};
    s.v[1] = {0x8000000000000000ULL, 53};
    execute(s, {0x1e602028, 0x1e77f011, 0x1e281000, 0xd65f03c0});
    check(s.nzcv == 6 && s.v[17] == Vector128{std::bit_cast<U64>(-31.), 0} &&
          s.v[0] == Vector128{std::bit_cast<Word>(0.125f), 0}, "negative zero or FMOV immediate");
    s = Machine{};
    s.x[0] = 0x7ff0000000000042ULL;
    s.x[1] = 9;
    execute(s, {0x9e67001f, 0x9e6603e0, 0x1e2703ff, 0x1e2603e1, 0xd65f03c0});
    check(s.x[0] == 0x7ff0000000000042ULL && !s.x[1] && s.v[31] == Vector128{}, "FMOV GPR");
    s = Machine{};
    s.x[0] = data_base + 8;
    s.data_size = 8;
    s.v[0] = {0x3f800000, 1};
    s.v[1] = {0x40000000, 2};
    execute(s, {0x2dbf0400, 0x2cc17c1e, 0xd65f03c0}); // stp s0,s1,[x0,#-8]!; ldp s30,s31,[x0],#8
    check(s.fault == Fault::None && s.x[0] == data_base + 8 && s.v[30] == Vector128{0x3f800000, 0}
          && s.v[31] == Vector128{0x40000000, 0}, "S pair writeback");
    s.pc = text_base;
    s.x[0] = data_base;
    const auto old = s.data;
    execute(s, {0x6d000400, 0xd65f03c0}); // stp d0,d1,[x0]
    check(s.fault == Fault::Write && old == s.data, "partial D pair write");
    s = Machine{};
    s.v[8].lo = 10;
    Execution corrupt;
    const Word clobber[] = {0x6d000400, 0x1e604008, 0xd65f03c0};
    corrupt.add(clobber, text_base);
    corrupt.compile();
    s.data_size = 16;
    const auto snapshot = s;
    const AbiValue values[] = {{T::Ptr, data_base}, AbiValue::floating(3.0)};
    rejects([&] { invoke(corrupt, s, values, T::F64); });
    check(s == snapshot, "D8 clobber rollback");
}

void transaction() {
    Machine s;
    s.data_size = 8;
    s.x[30] = 0x1234;
    s.x[19] = 0x55;
    const AbiValue args[] = {{T::Ptr, data_base}, {T::U64, 42}};
    const Word good[] = {0xf9000001, 0xd65f03c0}; // str x1,[x0]; ret
    Execution code;
    code.add(good, text_base);
    code.compile();
    auto out = invoke(code, s, args, T::Void);
    check(out.type == T::Void && s.data[0] == 42 && s.x[30] == 0x1234 && s.x[19] == 0x55,
          "commit and restore LR");
    s.pc = text_base;
    s.data[0] = 1;
    const auto prior = s;
    const Word bad[] = {0xf9000001, 0xd2800013, 0xd65f03c0}; // clobber X19 after store
    Execution clobber;
    clobber.add(bad, text_base);
    clobber.compile();
    rejects([&] { invoke(clobber, s, args, T::Void); });
    check(s == prior, "contract failure must not commit memory");
    s.readonly = true;
    rejects([&] { invoke(code, s, args, T::Void); });
    check(s.data[0] == 1, "fault must not commit memory");
    const Word spilled[] = {0xf94003e0, 0xd65f03c0}; // ldr x0,[sp]; ret
    Execution ninth;
    ninth.add(spilled, text_base);
    ninth.compile();
    std::vector<AbiValue> many(9, {T::I32, ~U64(0)});
    auto result = invoke(ninth, s, many, T::I32);
    check(result.lo == ~U64(0) && s.sp == prior.sp && s.x[30] == prior.x[30], "restore caller stack");
}
} // namespace

void test_call() {
    general_arguments();
    layout();
    floating();
    transaction();
    std::cout << "OK: AAPCS64 register allocation, aligned stack, return checks and rollback\n";
}
