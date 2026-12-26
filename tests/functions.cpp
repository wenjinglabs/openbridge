#include "elf.hpp"
#include "call.hpp"
#include <atomic>
#include <cstring>
#include <iostream>
#include <thread>

namespace {
using namespace ob;
constexpr Word ret = 0xd65f03c0;

void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

Machine run(std::initializer_list<Word> words, Machine state = {}) {
    auto program = std::make_shared<const Program>(std::span<const Word>(words.begin(), words.size()));
    NativeFunction jit(program);
    auto expected = state;
    program->interpret(expected);
    jit.run(state);
    check(expected == state, "interpreter/JIT disagreement");
    return state;
}

void reject(std::initializer_list<Word> words) {
    try { run(words); }
    catch (const DecodeError&) { return; }
    throw std::runtime_error("unexpected decode success, first word " +
                             (words.size() ? std::to_string(*words.begin()) : std::string("none")));
}

void control() {
    Machine indirect;
    indirect.x[0] = data_base;
    check(run({0xd61f0000}, indirect).fault == Fault::Return, "BR into data");
    indirect.x[0] = text_base + 1;
    check(run({0xd63f0000, ret}, indirect).fault == Fault::Return, "unaligned BLR");
    check(run({0xd61f03c0}).fault == Fault::Return, "BR cannot use RET sentinel");
    check(run({0, ret}).fault == Fault::Undefined, "linker gap is not a NOP");
    for (Word optional : {0x1ac24020u, 0x1ac24420u, 0x1ac24820u, 0x9ac24c20u, 0x0ee2e020u, 0x4ee2e020u}) {
        const auto fault = run({0xd503201f, optional, ret});
        check(fault.fault == Fault::Undefined && fault.pc == text_base + 4 && fault.remaining == 99998,
              "optional instruction trap PC");
        check(run({0x14000002, optional, ret}).fault == Fault::None, "skipped optional instruction");
    }
    indirect.x[30] = text_base + 8;
    indirect.x[1] = exit_pc;
    auto via_lr = run({0xd63f03c0, 0xd65f0020, 0x91000442, ret}, indirect);
    check(via_lr.x[2] == 1 && via_lr.x[30] == text_base + 4 && via_lr.fault == Fault::None,
          "BLR X30 must read before writing");
    reject({});
    reject({0x14000002, ret}); // b beyond text
    reject({0x54ffffe0, ret}); // b.eq before text
    reject({0xd503201f}); // implicit fallthrough
    reject({0xf8408400, ret}); // overlapping writeback
    reject({0xa9400020, ret}); // duplicate pair destination
    reject({0x3ce00800, ret}); // reserved index extension
    reject({0x7ce06800, ret}); // reserved indexed vector width
    reject({0xd51bd040, ret}); // MSR TPIDR_EL0 is not a guest read
    reject({0x2f00f400, ret}); // FMOV .1D
    reject({0x0e003c00, ret}); // UMOV imm5=0
    reject({0x4e143c00, ret}); // UMOV X from S
    reject({0x0e042c00, ret}); // SMOV W from S
    reject({0x0e080400, ret}); // DUP .1D
    reject({0x2ee14800, ret}); // UQXTN size=3
    reject({0x2ee02800, ret}); // UADDLP size=3
    reject({0x0ee0bc00, ret}); // ADDP .1D
    reject({0x2ee02c00, ret}); // UQSUB .1D
    reject({0x0ee12800, ret}); // XTN size=3
    reject({0x6ee0c000, ret}); // UMULL2 size=3
    reject({0x0f400400, ret}); // SSHR .1D
    reject({0x6f40a400, ret}); // USHLL2 on D
    Machine m;
    m.remaining = 17;
    auto r = run({0x91000400, 0x17ffffff}, m);
    check(r.fault == Fault::Budget && r.x[0] == 9 && r.pc == text_base + 4 && !r.remaining, "loop budget");
    m.remaining = 0;
    check(run({ret}, m).fault == Fault::Budget, "zero budget");
    m.remaining = 1;
    check(run({ret}, m).fault == Fault::None, "last instruction");
    m.x[30] = text_base + 1;
    check(run({ret}, m).fault == Fault::Return, "unaligned return");
    m.x[30] = data_base;
    check(run({ret}, m).fault == Fault::Return, "data return");
    m = Machine{};
    m.x[0] = 0x7fffffff;
    r = run({0x31000401, ret}, m); // adds w1,w0,#1
    check(r.x[1] == 0x80000000 && r.nzcv == 9, "32-bit positive overflow");
    m.x[0] = 0x8000000000000000ULL;
    r = run({0xf1000401, ret}, m); // subs x1,x0,#1
    check(r.x[1] == 0x7fffffffffffffffULL && r.nzcv == 3, "64-bit negative overflow");
    m.x[0] = ~U64(0);
    m.x[1] = 1;
    r = run({0xab010002, ret}, m);
    check(!r.x[2] && r.nzcv == 6, "64-bit carry");
    m.x[0] = 0x100000000ULL;
    check(run({0x34000040, 0x91000421, ret}, m).x[1] == 1, "cbz w0 truncation");
    check(run({0xb4000040, 0x91000421, ret}, m).x[1] == 2, "cbz x0");
    m.x[0] = 1025;
    r = run({0xb40000e0, 0xa9bf7bf3, 0xaa0003f3, 0xd1000400, 0x97fffffc,
             0x8b130000, 0xa8c17bf3, ret}, m);
    check(r.fault == Fault::Write && r.sp == stack_base && r.address == stack_base - 16,
          "guest recursion overflow");
}

void memory() {
    Machine m;
    m.tp = 0x123456780000;
    m.x[0] = data_base / 2;
    m.data_size = 16;
    m.data[0] = 1;
    m.data[8] = 2;
    m.x[1] = ~U64(0);
    const auto status = run({0xd51b4201, 0xd53b4202, 0xd51b4421, 0xd53b4423,
                             0xd51b443f, 0xd53b4424, ret}, m);
    check(status.x[2] == 0xf0000000 && status.x[3] == Machine::fpsr_mask &&
          !status.fpsr && !status.x[4], "MRS/MSR NZCV or FPSR");
    m.v[1].hi = ~U64(0);
    const auto quiet = run({0x2e222c40, ret}, m); // UQSUB v0.8b,v2.8b,v2.8b
    check(!quiet.fpsr, "unselected lanes affect QC");
    m.v[2].hi = ~U64(0);
    m.v[1].hi = 0;
    const auto sat = run({0x2e222c20, 0xd53b4422, 0x6e222c20, 0x2e222c20, 0xd53b4423, ret}, m);
    check(sat.x[2] == 0 && sat.x[3] == Machine::fpsr_qc && sat.fpsr == Machine::fpsr_qc,
          "saturation QC ignores high half and sticks");
    m.v[2] = {};
    m.x[1] = 0;
    const auto indexed = run({0x3ce06800, 0xd53bd043, ret}, m); // LDR Q0,[X0,X0]; MRS X3,TPIDR_EL0
    check(indexed.fault == Fault::None && indexed.v[0] == Vector128{1, 2} && indexed.x[3] == m.tp,
          "indexed Q load or thread pointer read");
    m.data_size = 15;
    check(run({0x3ce06800, ret}, m).fault == Fault::Read, "indexed Q load overrun");
    m.data_size = 4104;
    m.x[0] = data_base + 4095;
    m.x[1] = 0x0123456789abcdef;
    auto r = run({0xf9000001, 0xf9400002, ret}, m);
    check(r.fault == Fault::None && r.x[2] == m.x[1] && r.data[4095] == 0xef, "unaligned cross-page");
    r = run({0x39000001, 0x39400002, 0x79000001, 0x79400003, ret}, m);
    check(r.x[2] == 0xef && r.x[3] == 0xcdef, "narrow transfers");
    m.readonly = true;
    r = run({0xf9000001, ret}, m);
    check(r.fault == Fault::Write && r.data == m.data, "readonly");
    m.readonly = false;
    m.x[0] = ~U64(0) - 2;
    check(run({0xf9400001, ret}, m).fault == Fault::Read, "wrapping read");
    m.x[0] = data_base + 4096;
    r = run({0xa8810801, ret}, m); // stp x1,x2,[x0],#16
    check(r.fault == Fault::Write && r.data == m.data && r.x == m.x, "pair atomic bounds");
    m.sp -= 8;
    check(run({0xf94003e0, ret}, m).fault == Fault::StackAlignment, "SP alignment");
    Machine module;
    module.regions.push_back(Region{0x100000, true, std::vector<Byte>(32), 0x100010, 0x100018});
    module.x[1] = 9;
    module.x[0] = 0x10000c;
    auto overlap = run({0xf9000001, ret}, module);
    check(overlap.fault == Fault::Write && overlap.regions == module.regions, "RELRO overlap");
    module.x[0] = 0x100008;
    auto store = run({0xf9000001, 0xf9400002, ret}, module);
    check(store.fault == Fault::None && store.x[2] == 9 && module.regions[0].bytes[8] == 0,
          "independent writable module state");
}

void neon() {
    reject({0x0e60d400, ret}); // reserved FADD .1D
    reject({0x0e60cc00, ret}); // reserved FMLA .1D
    reject({0x1fc00000, ret}); // unsupported FMADD H
    reject({0x53207c00, ret}); // reserved W shift
    reject({0x53407c00, ret}); // N and sf disagree in W bitfield
    reject({0x33c00000, ret}); // reserved N in BFM
    reject({0xf3400000, ret}); // reserved bitfield operation
    reject({0x13808000, ret}); // EXTR W, #32
    reject({0x5ac00c00, ret}); // REV64 of W
    reject({0x8bc10000, ret}); // ADD shifted register cannot rotate
    reject({0xb9c00000, ret}); // signed load W from 32-bit is reserved
    reject({0xf9800000, ret}); // PRFM is not a signed 64-bit load
    reject({0x69400401, ret}); // duplicate LDPSW destinations
    reject({0x0ee08400, ret}); // ADD .1D
    reject({0x0e080c00, ret}); // DUP .1D
    reject({0x4e100c00, ret}); // DUP reserved imm5
    reject({0xed400400, ret}); // reserved pair width
    reject({0xad400000, ret}); // duplicate Q pair destination
    reject({0x0b008000, ret}); // LSL #32 on W registers
    reject({0x6a00801f, ret}); // ANDS W with shift 32
    reject({0x72401c1f, ret}); // TST W with reserved N
    reject({0x1a800800, ret}); // reserved conditional-select encoding
    reject({0x36000060, ret}); // TBZ outside region
    Machine m;
    m.data_size = 32;
    m.x[0] = data_base;
    m.v[0] = {0x0123456789abcdef, 42};
    m.v[1] = {~U64(0), 0xfedcba9876543210};
    auto out = run({0xac810400, ret}, m); // stp q0,q1,[x0],#32
    check(out.fault == Fault::None && out.x[0] == data_base + 32 &&
          out.data[0] == 0xef && out.data[8] == 42 && out.data[31] == 0xfe, "Q pair store");
    out.x[0] = data_base;
    out.v = {};
    out.pc = text_base;
    out = run({0xacc10400, ret}, out);
    check(out.v == m.v && out.x[0] == data_base + 32, "Q pair load");
    m.data_size = 31;
    out = run({0xac810400, ret}, m);
    check(out.fault == Fault::Write && out.data == m.data && out.x == m.x, "partial Q pair write");
    out = run({0xacc10400, ret}, m);
    check(out.fault == Fault::Read && out.v == m.v && out.x == m.x, "partial Q pair read");
    m.data_size = 15;
    m.v[31] = m.v[1];
    out = run({0x3c81041f, ret}, m);
    check(out.fault == Fault::Write && out.data == m.data && out.x == m.x, "short STR Q");
    out = run({0x3cc1041f, ret}, m);
    check(out.fault == Fault::Read && out.v == m.v && out.x == m.x, "short LDR Q");
    m.data_size = 17;
    m.x[0] = data_base + 2;
    out = run({0x3c9ff01f, 0x4e080fff, 0x3cdff01f, ret}, m); // STUR, clear Q31, LDUR
    check(out.fault == Fault::None && out.v == m.v && out.data[1] == 0xff, "unaligned Q31");
    m.x[0] = 1ULL << 63;
    out = run({0xb6f80040, 0x91000421, 0x37000040, 0x91000421, ret}, m);
    check(out.x[1] == 2, "TBZ high bit and TBNZ low bit");
    m.v[2] = m.v[0];
    out = run({0xadbf0be1, 0x4e080fe1, 0x4e080fe2, 0xacc10be1, ret}, m);
    check(out.fault == Fault::None && out.sp == m.sp && out.v == m.v, "stack Q pair restore");
    m.remaining = 1;
    out = run({0x4e080fff, 0x4e080fe1, ret}, m);
    check(out.fault == Fault::Budget && out.v[31] == Vector128{} && out.v[1] == m.v[1], "NEON budget");
    m.remaining = 1;
    m.v[0] = {0x3f8000003f800000, 1};
    m.v[1] = {0x4000000040000000, 2};
    m.v[2] = {0x4040000040400000, 3};
    out = run({0x0e22cc20, 0x0e22cc20, ret}, m); // fmla v0.2s,v1.2s,v2.2s
    check(out.fault == Fault::Budget && out.v[0] == Vector128{0x40e0000040e00000, 0}
          && out.pc == text_base + 4, "FMLA .2S clearing and budget");
    m.remaining = 2;
    m.v[1] = {0x7f8000003f800000, 0x8000000000000000};
    m.v[2] = {0x0000000040000000, 0x3f8000003f800000};
    out = run({0x6e22dc21, ret}, m); // fmul v1.4s,v1.4s,v2.4s
    check(out.fault == Fault::None && out.v[1] == Vector128{0x7fc0000040000000, 0x8000000000000000},
          "NaN lane fixup with aliased destination");
}

void cache() {
    Word a[]{0x91000400, ret};
    Word b[]{0x91000800, ret};
    FunctionCache initial;
    const Word adr[]{0x10000000, 0xf0ffffe1, ret}; // adr x0, . ; adrp x1, previous page
    auto low = initial.get(adr);
    auto high = initial.get(adr, 0x100004000ULL);
    Machine relocated;
    relocated.pc = 0x100004000ULL;
    high->run(relocated);
    check(low != high && relocated.x[0] == 0x100004000ULL && relocated.x[1] == 0x100003000ULL,
          "guest base cache key and signed ADRP");
    initial.clear();
    auto size = initial.get(a)->mapped_size();
    check(size >= initial.get(a)->size() && initial.stats().bytes == size, "page accounting");
    FunctionCache cache(size);
    auto pinned = cache.get(a);
    check(cache.get(a) == pinned && cache.stats().hits == 1, "cache hit");
    a[0] = b[0];
    auto changed = cache.get(a);
    check(cache.stats().evictions == 1 && changed != pinned, "modified text");
    Machine x, y;
    pinned->run(x);
    changed->run(y);
    check(x.x[0] == 1 && y.x[0] == 2, "old code handle");
    cache.clear();
    check(cache.stats().entries == 0 && cache.stats().invalidations == 1 && cache.get(a) != changed,
          "explicit invalidation");
    FunctionCache tiny(1);
    tiny.get(a);
    check(!tiny.stats().entries, "oversize bypass");
    std::atomic<bool> ok{true};
    std::thread worker([&] {
        for (int i = 0; i < 200; ++i) {
            auto f = cache.get(b);
            Machine local;
            f->run(local);
            if (local.x[0] != 2 || local.fault != Fault::None) ok = false;
        }
    });
    for (int i = 0; i < 200; ++i) {
        cache.clear();
        cache.get(a);
    }
    worker.join();
    check(ok && cache.stats().bytes <= size, "concurrent invalidation");
}
} // namespace

void test_blocks();
void test_functions() {
    control();
    test_blocks();
    memory();
    neon();
    cache();
    std::cout << "OK: functions, flags, bounds, recursion, budget and cache invalidation\n";
}

void test_link_session(const char* dir, const char* broken) {
    const auto entry = std::filesystem::path(dir) / "libconsumer.so";
    LinkedImage graph;
    graph.load(entry, dir);
    Machine before;
    before.x[0] = 5;
    graph.initialize(before, "chain");
    bool rejected = false;
    try { graph.load(entry, broken); }
    catch (const ElfError&) { rejected = true; }
    check(rejected && graph.modules().size() == 2 && graph.bindings().size() == 3, "rollback graph");
    Machine after;
    after.x[0] = 5;
    graph.initialize(after, "chain");
    check(before == after, "rollback memory");
    Execution exec;
    for (const auto& mod : graph.modules()) exec.add(mod.text(), mod.text_address());
    exec.compile();
    exec.interpret(before);
    exec.run(after);
    check(before == after && after.fault == Fault::None && after.x[0] == 15, "rollback execution");
    std::cout << "PASS: previous graph remained executable after failed reload\n";
}

static void test_fini_session(const char* dir, const LinkedImage& other, const Execution& other_code) {
    LinkedImage graph;
    graph.load(std::filesystem::path(dir) / "libfini_root.so", dir);
    auto code = graph.decode();
    code.compile();
    Machine s;
    s.data_size = 16;
    s.data.fill(0x55);
    s.stack.fill(0xaa);
    const AbiValue args[] = {parse_argument("ptr:data"), AbiValue::integer(U64(5))};
    auto open = [&] {
        graph.initialize(s, "capture_trace", code);
        check(s.pending_fini && invoke(code, s, args, AbiType::U64).lo == 0123456 + 5, "fresh capture");
    };
    open();
    Machine before = s;
    auto reject = [&](auto action) {
        bool caught = false;
        try { action(); } catch (const ElfError&) { caught = true; }
        check(caught && s == before, "live destructor session replaced");
    };
    reject([&] { other.initialize(s, "next_trace", other_code); });
    reject([&] { other.close(s, other_code); });
    reject([&] { graph.close(s, other_code); });
    auto failed_close = [&](const char* reason) {
        before = s;
        bool failed = false;
        try { graph.close(s, code, true); }
        catch (const FiniError& e) {
            failed = e.index == 5 && e.module == 2 && std::string_view(e.what()).find(reason) != std::string_view::npos;
        }
        check(failed && s == before, "failed close did not roll back");
    };
    s.readonly = true;
    failed_close("invalid write");
    s.readonly = false;
    Machine copy = s;
    auto closed = graph.close(copy, code, true);
    check(closed.closed && closed.steps && !closed.final_regions.empty(), "missing final snapshot");
    U64 trace;
    std::memcpy(&trace, copy.data.data(), sizeof(trace));
    check(trace == ((U64(0123456 + 5) << 18) | 0654321) && copy.data[8] == 0x55, "destructor order");
    check(copy.regions.empty() && !copy.image_id && !copy.pending_fini && copy.pc == exit_pc &&
          copy.x == s.x && copy.v == s.v && copy.nzcv == s.nzcv && copy.sp == s.sp && copy.stack == s.stack,
          "close leaked cleanup registers or retained mapping");
    s.remaining = closed.steps - 1;
    failed_close("budget");
    s.remaining = closed.steps;
    check(graph.close(s, code).closed && !s.remaining && s.data == copy.data, "retry after late fault");
    before = s;
    check(!graph.close(s, code).closed && s == before, "close ran twice");
    bool stale = false;
    try { code.run(s); } catch (const std::logic_error&) { stale = true; }
    check(stale, "closed session executable");
    s.remaining = 100000;
    open();
    check(graph.close(s, code).closed && s.data == copy.data, "reopen did not reset globals");
    std::cout << "PASS: destructor rollback, retry, double close, stale code, fresh reopen\n";
}

void test_init_session(const char* dir) {
    const auto file = std::filesystem::path(dir) / "libinit_root.so";
    LinkedImage graph;
    graph.load(file, dir);
    check(graph.constructors().size() == 6, "initializer count");
    auto exec = graph.decode();
    exec.compile();
    Machine s;
    s.x[0] = 41;
    s.x[30] = 0x2000;
    s.v[0] = {7, 8};
    s.nzcv = 4;
    s.stack.fill(0xaa);
    s.data_size = 16;
    s.data.fill(0x55);
    const auto original = s;
    graph.initialize(s, "next_trace", exec);
    const auto cost = original.remaining - s.remaining;
    check(cost && s.x == original.x && s.v == original.v && s.nzcv == original.nzcv &&
          s.sp == original.sp && s.stack == original.stack && s.data == original.data,
          "constructor leaked startup state");
    const AbiValue args[] = {AbiValue::integer(U64(5))};
    auto call = [&](Machine& m) { return invoke(exec, m, args, AbiType::U64).lo; };
    check(call(s) == 0123456 + 5, "dependency order");
    const U64 remaining = s.remaining;
    graph.initialize(s, "next_trace", exec);
    check(s.remaining == remaining && call(s) == 0123456 + 10, "reran constructors or lost globals");
    Machine fresh;
    graph.initialize(fresh, "next_trace");
    check(call(fresh) == 0123456 + 5, "new session did not start fresh");

    // A failed reload leaves this session callable and does not reset its globals.
    bool rejected = false;
    try { graph.load(file, std::filesystem::path(dir) / "missing"); }
    catch (const ElfError&) { rejected = true; }
    check(rejected, "missing dependencies accepted");
    graph.initialize(s, "next_trace", exec);
    check(call(s) == 0123456 + 15, "failed reload damaged previous session");

    graph.load(file, dir);
    auto replacement = graph.decode();
    replacement.compile();
    s.remaining = cost - 1;
    const auto before = s;
    rejected = false;
    try { graph.initialize(s, "next_trace", exec); }
    catch (const ElfError&) { rejected = true; }
    check(rejected && s == before, "stale compiled graph accepted");
    rejected = false;
    try { graph.initialize(s, "next_trace", replacement); }
    catch (const InitError& e) { rejected = e.index == 5 && e.module == 0 && e.steps == cost - 1; }
    check(rejected && s == before, "late constructor failure was not atomic");
    s.remaining = 100000;
    graph.initialize(s, "next_trace", replacement);
    check(invoke(replacement, s, args, AbiType::U64).lo == 0123456 + 5, "retry did not initialize");
    const auto closed = graph.close(s, replacement);
    check(closed.closed && !closed.steps && s.regions.empty(), "close without destructors");
    test_fini_session(dir, graph, replacement);
    std::cout << "PASS: constructor order, session reuse, fresh state, stale code, rollback and retry\n";
}
