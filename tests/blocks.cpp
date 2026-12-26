#include "function.hpp"
#include <iostream>

namespace {
using namespace ob;
constexpr Word ret = 0xd65f03c0;
constexpr Word add = 0x91000442; // ADD X2, X2, #1

void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

unsigned checks = 0;
void same(const Execution& jit, const Machine& initial) {
    Machine expected(initial), observed(initial);
    jit.interpret(expected);
    jit.run(observed);
    require(expected == observed, "block accounting, fault or state mismatch");
    ++checks;
}

void budgets() {
    std::array<Word, 133> words{};
    words.fill(add);
    words[14] = 0xf9400003;  // LDR X3,[X0]
    words[31] = 0xf9000022;  // STR X2,[X1]
    words[63] = 0xf94003e4;  // LDR X4,[SP]
    words[64] = 0xfa410000;  // CCMP X0,X1,#0,EQ
    words[65] = 0x1e212800;  // FADD S0,S0,S1
    words[126] = 0x54000040; // B.EQ +8
    words.back() = ret;
    Execution jit;
    jit.add(words, text_base);
    std::size_t single_size = 0;
    for (unsigned limit : {1, 2, 7, 16, 31, 63, 64}) {
        jit.compile(limit);
        if (limit == 1) {
            single_size = jit.size();
            require(jit.block_count() == words.size(), "single step should start every instruction");
        }
        if (limit == 64) require(jit.size() < single_size / 2, "expected compact grouped code");
        for (unsigned scenario = 0; scenario < 6; ++scenario) {
            Machine s;
            s.data_size = 32;
            s.x[0] = scenario == 1 ? data_base + 25 : data_base;
            s.x[1] = scenario == 2 ? ~U64(0) : data_base + 8;
            s.readonly = scenario == 3;
            s.sp -= scenario == 4 ? 4 : 16;
            s.nzcv = scenario == 5 ? 4 : 0;
            s.v[0].lo = scenario == 5 ? 0x7f800123 : 0x3f800000;
            s.v[1].lo = 0x3f800000;
            for (unsigned budget = 0; budget <= words.size() + 1; ++budget) {
                s.remaining = budget;
                same(jit, s);
            }
            // Resume from every instruction, including internal block offsets.
            s.remaining = 500;
            for (unsigned i = 0; i < words.size(); ++i) {
                s.pc = text_base + 4 * i;
                same(jit, s);
            }
        }
    }
    const auto previous = jit.size();
    for (unsigned limit : {0, 65}) {
        try { jit.compile(limit); throw std::runtime_error("accepted invalid block size"); }
        catch (const std::invalid_argument&) {}
    }
    require(jit.size() == previous, "failed recompilation destroyed code");
    same(jit, Machine{});
}

void transfers() {
    // BLR enters the middle of an arithmetic block. RET returns to the
    // post-BLR instruction. The final RET uses X5 as its continuation.
    constexpr Word code[] = {add, add, 0xd63f0000, add, 0xd65f00a0, add, add, add, ret};
    Execution jit;
    jit.add(code, text_base);
    jit.compile();
    Machine initial;
    initial.x[5] = exit_pc;
    for (U64 target : {exit_pc, text_base + 6 * 4, text_base + 7 * 4, text_base + 5, data_base}) {
        initial.x[0] = target;
        for (U64 n : {0, 1, 2, 3, 6, 7, 8, 13, 67, 1024}) {
            initial.remaining = n;
            same(jit, initial);
        }
    }
    constexpr Word trap[] = {add, add, 0};
    Execution undefined;
    undefined.add(trap, text_base);
    undefined.compile();
    same(undefined, Machine{});
}

void register_transfers() {
    constexpr Word br = 0xd61f0000, blr = 0xd63f0000;
    constexpr Word ret5 = 0xd65f00a0;
    const auto first = checks;
    // Test both immediate encodings for the return PC, including a branch
    // across the 4 GiB boundary. Check every possible source, especially LR.
    for (U64 base : std::array<U64, 4>{text_base, 0xfffffff8ULL, 0x140000000ULL, 0xfffffffffffe0000ULL}) {
        for (Word reg = 0; reg < 32; ++reg) {
            for (Word opcode : {br, blr, ret}) {
                Word code[] = {add, (opcode & ~0x3e0u) | (reg << 5), add, ret5, add, add, ret};
                Execution jit;
                jit.add(code, base);
                jit.compile();
                Machine initial;
                initial.pc = base;
                initial.x[5] = exit_pc;
                const std::array<U64, 14> targets = {
                    exit_pc, base, base + 4, base + 8, base + 16, base + 20, base + 24,
                    base - 4, base + 28, base + 9, base + 10, base + 11, base + 8 + (1ULL << 32), ~U64(0)
                };
                for (U64 target : targets) {
                    if (reg != 31) initial.x[reg] = reg == 2 ? target - 1 : target;
                    for (unsigned budget : {0, 1, 2, 3, 4, 5, 7, 64, 65, 150}) {
                        initial.remaining = budget;
                        same(jit, initial);
                    }
                }
            }
        }
        for (unsigned calls = 1; calls <= 5; ++calls) {
            // One to three static continuations use exact comparisons,
            // larger sets use the same lookup as indirect branches.
            std::vector<Word> code;
            for (unsigned i = 0; i < calls; ++i)
                code.push_back(0x94000000 | (calls - i + 1)); // BL to shared ADD + RET
            code.insert(code.end(), {ret5, add, ret});
            Execution jit;
            jit.add(code, base);
            for (unsigned limit : {1, 2, 64}) {
                jit.compile(limit);
                Machine initial;
                initial.pc = base;
                initial.x[5] = exit_pc;
                for (unsigned n = 0; n <= 3 * calls + 2; ++n) {
                    initial.remaining = n;
                    same(jit, initial);
                }
            }
        }
    }
    std::cout << "PASS: " << checks-first << " BR, BLR, RET and linked continuation comparisons\n";
}

void forward_vectors() {
    // LDP Q30,Q31, FSUB, FMLA, STP. Then scalar D and S arithmetic.
    // The last FMADD must clear the high bits of a preceding full Q load.
    constexpr Word words[] = {
        0xad407c1e, 0x4ebed7e1, 0x4e30cc2f, 0xad00782f,
        0xfd400005, 0x1f4580e6, 0xfd000026,
        0xbd400006, 0x1f071884, 0x1e242883, 0xbd000023,
        0x3dc0001d, 0x1f010fa1, 0x3d800021, ret
    };
    constexpr U64 global = 0x110000;
    const auto first = checks;
    Execution jit;
    jit.add(words, text_base);
    for (unsigned limit : {1, 2, 3, 5, 64}) {
        jit.compile(limit);
        for (unsigned scenario = 0; scenario < 8; ++scenario) {
            Machine s;
            s.data_size = 128;
            s.readonly = scenario == 5;
            s.regions.push_back({global, true, std::vector<Byte>(128)});
            for (unsigned i = 0; i < 128; ++i) {
                s.data[i] = Byte(13 * i + 1);
                s.regions[0].bytes[i] = Byte(9 * i + 3);
            }
            for (auto& v : s.v) v = {0x400000003f800000, 0x3f000000bf800000};
            s.x[0] = (scenario == 1 ? global : data_base) + 3;
            s.x[1] = (scenario == 2 ? global : data_base) + 65;
            if (scenario == 3) s.x[0] = data_base + 97; // LDP crosses mapping
            if (scenario == 4) s.x[1] = data_base + 97; // STP crosses mapping
            if (scenario == 6) s.v[16].lo = 0x7fc001237f800abc; // NaN helper
            if (scenario == 7) {
                s.v[7].lo = 0x7ff0000000000123;
                s.x[0] = global + 3;
                s.x[1] = global + 65;
            }
            for (unsigned entry = 0; entry < std::size(words); ++entry) {
                s.pc = text_base + entry * 4;
                for (unsigned budget = 0; budget <= std::size(words); ++budget) {
                    s.remaining = budget;
                    same(jit, s);
                }
            }
        }
    }
    std::cout << "PASS: " << checks-first << " FP forwarding, checked memory, NaNs, faults and budgets\n";
}

void floating_pairs() {
    // Distinct outputs, one output, .2S high lanes, commuted inputs, an
    // aliased second operand, different widths and explicit FPSR barriers.
    constexpr Word ops[] = {
        0x4ea1d400, 0x4e20cc41, 0x0e23d400, 0x2e20dc40, 0xd53b4424, 0xd51b443f,
        0x4ee7d4c5, 0x6e62dca5, 0x4e65d4e5, 0x6e65fca5, 0x1e61c026, 0x1f6988c2,
        0x1e2c296d, 0x1e2a19ab, 0xd53b4428, ret
    };
    const auto start = checks;
    Execution jit;
    jit.add(ops, text_base);
    for (auto limit : {1u, 2u, 3u, 7u, 64u}) {
        jit.compile(limit);
        Machine s;
        for (unsigned mode = 0; mode < 4; ++mode) {
            for (auto& v : s.v) v = {0x3ff000003f800000, 0x4000000040000000};
            s.fpsr = 0x08000080;
            s.v[1].lo = 0x4000000040200000;
            if (mode == 1) s.v[1].lo = 0x7ff400007f800012; // signaling NaNs
            if (mode == 2) {
                s.v[0].lo = 0x7fc000017fc00002;
                s.v[1].lo = 0x7fc000037fc00004; // quiet NaN priority
            }
            if (mode == 3) {
                s.v[6].lo = 0x0010000000000000;
                s.v[7].lo = 0;
                s.v[2].lo = 0x3fefffffffffffff; // rounds up to smallest normal
            }
            for (unsigned entry = 0; entry < std::size(ops); ++entry) {
                s.pc = text_base + 4 * entry;
                for (unsigned budget = 0; budget <= std::size(ops); ++budget) {
                    s.remaining = budget;
                    same(jit, s);
                }
            }
        }
    }
    std::cout << "PASS: " << checks-start << " FP pair boundaries, budgets, aliases and flags\n";
}

void limits() {
    constexpr U64 base = 0x100000;
    std::vector<Word> large(max_program_words, add);
    large.back() = ret;
    Execution jit;
    jit.add(large, base);
    jit.compile();
    Machine s;
    s.pc = base;
    for (U64 offset : {0, 1, 2, 31, 63, 64, 65}) {
        s.remaining = large.size() - offset;
        same(jit, s);
    }
    require(jit.block_count() == large.size() / NativeFunction::max_block, "64 KiB block count");
    large.push_back(ret);
    try { Program p(large, base); throw std::runtime_error("oversized image accepted"); }
    catch (const DecodeError&) {}
}
} // namespace

void test_blocks() {
    budgets();
    transfers();
    limits();
    std::cout << "PASS: " << checks << " grouped JIT comparisons, fault PCs, interior entries, 64 KiB RX\n";
    register_transfers();
    forward_vectors();
    floating_pairs();
}
