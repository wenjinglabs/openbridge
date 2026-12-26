#include "function.hpp"
#include "runtime.hpp"
#include "fp_env.hpp"
#include "journal.hpp"
#include "x64_encoding.hpp"
#include <algorithm>
#include <cstddef>
#include <cstring>
#include <type_traits>
#ifdef _MSC_VER
#include <intrin.h>
#endif

namespace ob {
bool NativeFunction::has_sse41() noexcept {
#ifdef _MSC_VER
    static const bool available = [] {
        int cpu[4]{};
        __cpuid(cpu, 1);
        return (cpu[2] & (1 << 19)) != 0;
    }();
    return available;
#else
    return __builtin_cpu_supports("sse4.1");
#endif
}

bool NativeFunction::jit_sse41() noexcept {
#ifdef OB_DISABLE_JIT_SSE41
    return false;
#else
    return has_sse41();
#endif
}

bool NativeFunction::has_fma3() noexcept {
#ifdef _MSC_VER
    static const bool available = [] {
        int cpu[4]{};
        __cpuid(cpu, 1);
        constexpr int required = (1 << 12) | (1 << 27) | (1 << 28); // FMA, OSXSAVE, AVX
        return (cpu[2] & required) == required && (_xgetbv(0) & 6) == 6;
    }();
    return available;
#else
    return __builtin_cpu_supports("avx") && __builtin_cpu_supports("fma");
#endif
}

bool NativeFunction::jit_fma3() noexcept {
#ifdef OB_DISABLE_JIT_FMA3
    return false;
#else
    return has_fma3();
#endif
}

NativeFunction::NativeFunction(std::shared_ptr<const Program> program, unsigned block_limit, bool compile_leaves)
    : program_(std::move(program)), block_limit_(block_limit), executable_(lower(compile_leaves)) {}

std::vector<Byte> NativeFunction::lower(bool compile_leaves) {
    using Kind = Program::Kind;
    static_assert(std::is_standard_layout_v<Machine> && offsetof(Machine, x) == 0);
    if (!program_) throw std::invalid_argument("missing program");
    if (!block_limit_ || block_limit_ > max_block) throw std::invalid_argument("invalid JIT block size");
    const auto& code = program_->code_;
    // All static destinations are known before emitting any code. Transfers
    // through registers can also land in the middle of a block (run_region).
    std::vector<Byte> head(code.size() + 1);
    std::array<std::size_t, 3> continuation{};
    unsigned links = 0;
    bool indirect = false;
    head.front() = head.back() = head[program_->first_entry_] = 1;
    for (std::size_t i = 0; i < code.size(); ++i) {
        const auto& op = code[i];
        if (op.kind == Kind::Br || op.kind == Kind::Blr) indirect = true;
        if (op.kind == Kind::Bl && i + 1 < code.size()) {
            if (links < continuation.size()) continuation[links] = i + 1;
            ++links;
        }
        switch (op.kind) {
            case Kind::B: case Kind::Bl: case Kind::Cond: case Kind::CompareZero: case Kind::TestBit:
                if (!op.scalar.external) head[op.target()] = 1;
                [[fallthrough]];
            case Kind::Ret: case Kind::Br: case Kind::Blr: case Kind::Undefined:
                head[i + 1] = 1; break;
            case Kind::Alu:
                if (op.alu == Block::Op::Nop) head[i] = head[i + 1] = 1;
                break;
            default: break;
        }
    }
    memory_sites_ = std::any_of(code.begin(), code.end(), [](const auto& op) {
        return op.kind == Kind::Memory || op.kind == Kind::Atomic;
    });
#ifndef OB_DISABLE_JIT_LAZY_FP
    // Calls into a service leave this dispatch, even when adjacent guest
    // functions in the same image do not touch floating-point state.
    lazy_fp_ = program_->uses_fp_ && memory_sites_ && indirect;
#endif
    static_assert(alignof(Machine) >= 16 && offsetof(Machine, v) % 16 == 0 && sizeof(Vector128) == 16);
    const bool vectors = std::any_of(code.begin(), code.end(), [](const auto& op) {
        return op.kind == Kind::Neon || op.kind == Kind::Simd || op.kind == Kind::Floating ||
               (op.kind == Kind::Memory && op.mem.vector);
    });
    // Keep dispatch metadata separate from the guest index. The table
    // contains only offsets of emitted ENDBR64 block heads or zero.
    const bool link_returns = links || indirect;
    entries_.resize(code.size());
    std::array<Word, 6> stubs{};
    auto label = [&](std::size_t i) -> Word& {
        return i < code.size() ? entries_[i] : stubs.at(i - code.size());
    };
    std::vector<Byte> out;
    struct Fixup { std::size_t offset, target; };
    std::vector<Fixup> jumps;
    const auto budget = code.size(), finish = budget + 1, access = finish + 1;
    const auto redirect = access + 1, outside = redirect + 1, invalid = outside + 1;
    auto bytes = [&](std::initializer_list<Byte> b) { out.insert(out.end(), b); };
    auto emit = [&](U64 value, unsigned width = 4) {
        for (unsigned i = 0; i < width; ++i) out.push_back(Byte(value >> (i * 8)));
    };
    auto branch = [&](Byte cond, std::size_t target) {
        if (cond) bytes({0x0f, cond});
        else bytes({0xe9});
        jumps.push_back({out.size(), target});
        emit(0);
    };
    auto put = [&](std::size_t field, U64 value) {
        if (value <= 0x7fffffff) {
            bytes({0x48, 0xc7}); x64::state(out, 0, field); emit(value); // signed imm32
        } else {
            bytes({0x48, 0xb8}); emit(value, 8);
            bytes({0x48, 0x89}); x64::state(out, 0, field);
        }
    };

    // Return the low nibble shared by Jcc and CMOVcc. The inverse condition
    // toggles bit 0. Most A64 conditions use one bit of the packed NZCV.
    auto test_condition = [&](unsigned condition) -> Byte {
        if (condition < 8 || condition / 2 == 5) {
            constexpr Byte masks[] = {4, 2, 8, 1}; // Z, C, N, V
            const bool sign_overflow = condition >= 8;
            bytes({0xf6, 0x82}); emit(offsetof(Machine, nzcv));
            emit(sign_overflow ? 9 : masks[condition / 2], 1);
            // Parity of N and V is even exactly when N == V.
            return Byte((sign_overflow ? 10 : 5) ^ (condition & 1));
        }
        if (condition >= 14) {
            bytes({0xf9}); // STC: both AL and NV are unconditional
            return 2;
        }
        // HI/LS and GT/LE need one truth-table bit for each NZCV value.
        Word mask = 0;
        for (Word flags = 0; flags < 16; ++flags)
            if (Program::condition(flags, condition)) mask |= 1u << flags;
        bytes({0xb8}); emit(mask | (mask << 16));
        bytes({0x8b, 0x8a}); emit(offsetof(Machine, nzcv));
        bytes({0x0f, 0xa3, 0xc8}); // bt eax,ecx
        return 2;
    };
    auto helper = [&](const Program::Instruction& op, auto fn) {
#ifdef _WIN32
        bytes({0x48, 0x89, 0xd9, 0x48, 0xba}); // rcx=rbx, rdx=&op
#else
        bytes({0x48, 0x89, 0xdf, 0x48, 0xbe}); // rdi=rbx, rsi=&op
#endif
        emit(reinterpret_cast<U64>(&op), 8);
        bytes({0x48, 0xb8}); emit(reinterpret_cast<U64>(fn), 8);
        bytes({0xff, 0xd0, 0x48, 0x89, 0xda}); // call rax, rdx=rbx
    };
    // RBX holds Machine and RBP the live budget across all helper calls.
    // Push a padding word to preserve alignment on both ABIs.
    bytes({0xf3, 0x0f, 0x1e, 0xfa, 0x53, 0x55, 0x50}); // endbr64, push rbx, rbp, rax
    if (vectors) bytes({0x41, 0x56, 0x41, 0x57}); // push r14, r15
    if (memory_sites_) {
        bytes({0x41, 0x54, 0x41, 0x55}); // push r12, r13 (preserve call alignment)
#ifdef _WIN32
        bytes({0x4d, 0x89, 0xc4}); // r12=r8 (Window*)
#else
        bytes({0x49, 0x89, 0xd4}); // r12=rdx
#endif
        static_assert(offsetof(Window, spans) == 0 && Window::center <= 128);
        bytes({0x4d, 0x8d, 0xac, 0x24}); emit(Window::center); // lea r13,[r12+center]
    }
#ifdef _WIN32
    bytes({0x48, 0x83, 0xec, 0x20, 0x48, 0x89, 0xcb, 0x48, 0x89, 0xd0}); // rbx=rcx, rax=rdx
#else
    bytes({0x48, 0x89, 0xfb, 0x48, 0x89, 0xf0}); // rbx=rdi, rax=rsi
#endif
    if (vectors) {
        bytes({0x4c, 0x8d, 0xb3}); emit(offsetof(Machine, v) + 8 * 16); // lea r14,[rbx+V8]
        bytes({0x4c, 0x8d, 0xbb}); emit(offsetof(Machine, v) + 24 * 16); // lea r15,[rbx+V24]
    }
    bytes({0x48, 0x8b, 0xab}); emit(offsetof(Machine, remaining));
    bytes({0x48, 0x89, 0xda, 0xff, 0xe0}); // rdx=rbx, jmp rax
    // Forward a full architectural V register in XMM0 within one block.
    // Both paths still commit to Machine, including the slow NaN/checked paths.
    using F = Program::FloatOp;
    constexpr unsigned empty = 32;
    auto accepts = [&](const Program::Instruction& next, unsigned reg, unsigned width) {
        if (next.kind == Kind::Memory)
            return next.mem.vector && !next.mem.load && next.width >= 4 && next.rd == reg;
        if (next.kind == Kind::Neon) {
            using N = Program::NeonOp;
            switch (next.neon) {
                case N::Dup: case N::Orn: return false;
                case N::Bif: return next.rd == reg;
                case N::Bic: return next.rm == reg;
                case N::Bsl: case N::Bit: case N::Sub: return next.rn == reg;
                default: return next.rn == reg || next.rm == reg;
            }
        }
        if (next.kind != Kind::Floating || next.fp > F::Fnms) return false;
        // Scalar SSE instructions keep upper bytes. A wider previous result
        // must be reloaded using MOVSS/MOVSD, which clears those bytes.
        if (next.real.lanes == 1 && width > next.width) return false;
        if (next.fp <= F::Sqrt) {
            // Commutative arithmetic can consume either source in XMM0.
            // The NaN path below still sees ARM's original operand order.
            return next.rn == reg || (next.rm == reg &&
                   (next.fp == F::Add || next.fp == F::Mul || next.fp == F::Nmul));
        }
        return jit_fma3() && (next.addend == reg || next.rn == reg || next.rm == reg);
    };
    unsigned cached = empty;
    std::size_t consumer = code.size();
    // Adjacent FP operations with identical lane geometry can share one
    // NaN check when every lane of the first result feeds the second.
    // Do not delay a multiply/divide: it has its own tininess boundary.
    auto can_pair = [&](const Program::Instruction& first, const Program::Instruction& next) {
        if (next.kind != Kind::Floating || first.width != next.width ||
            first.real.lanes != next.real.lanes ||
            !accepts(next, first.rd, first.width * first.real.lanes)) return false;
        if (next.fp == F::Sqrt) return true;
        // The other operands are read from Machine, which still holds the
        // pre-pair state. Reject multiple uses of the forwarded register.
        return (next.rn == first.rd) + (next.rm == first.rd) +
               (next.fp >= F::Fma && next.addend == first.rd) == 1;
    };
    const auto replay_pair = +[](Machine* s, const Program::Instruction* second) noexcept {
        Program::floating(s, second - 1);
        Program::floating(s, second);
    };
    std::size_t pair_end = code.size();
    std::size_t end = 0;
    for (std::size_t i = 0; i < code.size(); ++i) {
        const auto& op = code[i];
        const unsigned xmm0 = i == consumer ? cached : empty;
        bool neon_result = false;
        if (i == end) {
            end = i + 1;
            while (end - i < block_limit_ && !head[end]) ++end;
            ++blocks_;
            entries_[i] = Word(out.size());
            bytes({0xf3, 0x0f, 0x1e, 0xfa});
            // A block that finishes normally never needs its own PC stored.
            // Pack the byte offset and instruction count for the underflow stub.
            static_assert(max_program_words <= 0x4000 && max_block <= 127);
            bytes({0xb8}); emit(((end - i) << 16) | (i * 4));
            bytes({0x48, 0x83, 0xed, Byte(end - i)}); // sub rbp,block_length
            branch(0x82, budget); // borrow: restore budget and resume at this block
            if (lazy_fp_ && std::any_of(code.begin() + i, code.begin() + end,
                                        [](const auto& item) { return item.needs_fp(); })) {
                // All direct and indirect edges enter through block heads.
                // Install guest controls before any FP operation, including
                // the vector helper. The outer RAII guard owns restoration.
                static_assert(offsetof(FpControl, previous) == 0 && offsetof(FpControl, defaults) == 4);
                bytes({0x49, 0x8b, 0x84, 0x24}); emit(offsetof(Window, fp)); // mov rax,[r12+fp]
                bytes({0x83, 0x38, 0xff, 0x75, 7}); // cmp [rax],-1; jne ready
                bytes({0x0f, 0xae, 0x18, 0x0f, 0xae, 0x50, 4}); // stmxcsr [rax]; ldmxcsr [rax+4]
            }
            if (end - i == 8 && end < code.size() && op.kind == Kind::Alu) {
                if (auto transform = vector_loop(&op, i)) {
#ifdef _WIN32
                    bytes({0x49, 0x89, 0xe8}); // r8 = remaining budget
#else
                    bytes({0x48, 0x89, 0xea}); // rdx = remaining budget
#endif
                    helper(op, transform);
                    bytes({0x48, 0x29, 0xc5}); // subtract only the extra iterations
                    bytes({0x48, 0x85, 0xc0}); // zero means replay the ordinary block
                    branch(0x85, end);
                }
            }
        }
        // Local fast-path jumps skip only the current instruction's fallback.
        // They must not charge the rest of this block a second time.
        std::size_t local_jump = 0;
        auto local = [&](Byte test) {
            bytes({test, 0});
            return out.size() - 1;
        };
        auto bind = [&](std::size_t at) {
            if (out.size() - at > 128) throw std::logic_error("instruction branch too large");
            out[at] = Byte(out.size() - at - 1);
        };
        auto direct = [&](Byte test) {
            if (!op.scalar.external) {
                if (test || op.target() != i + 1) branch(test, op.target());
                return;
            }
            // External exits contain guest coordinates only. An evicted
            // translation can never leave a cached host code address behind.
            const auto skip = test ? local(Byte((test ^ 1) - 0x10)) : 0;
            put(offsetof(Machine, pc), op.imm);
            branch(0, finish);
            if (test) bind(skip);
        };
        switch (op.kind) {
            case Kind::Address: if (op.rd != 31) put(op.rd * 8, op.imm); break;
            case Kind::ThreadPointer:
                if (op.rd != 31) {
                    bytes({0x48, 0x8b, 0x82}); emit(offsetof(Machine, tp));
                    bytes({0x48, 0x89}); x64::state(out, 0, op.rd * 8);
                }
                break;
            case Kind::Status: {
                if (!op.scalar.flags) {
                    helper(op, &Program::fp_status);
                    break;
                }
                const auto pos = offsetof(Machine, nzcv);
                if (op.scalar.load) {
                    if (op.rd == 31) break;
                    bytes({0x8b, 0x82}); emit(pos);
                    bytes({0xc1, 0xe0, 28});
                    bytes({0x48, 0x89}); x64::state(out, 0, op.rd * 8);
                } else {
                    if (op.rd == 31) bytes({0x31, 0xc0});
                    else {
                        bytes({0x8b}); x64::state(out, 0, op.rd * 8);
                        bytes({0xc1, 0xe8, 28});
                    }
                    bytes({0x89, 0x82}); emit(pos);
                }
                break;
            }
            case Kind::Alu: Block::emit_one(out, op.as_alu()); break;
            case Kind::Select: {
                if (op.rd == 31) break;
                if (op.rm == 31) bytes({0x45, 0x31, 0xc0}); // xor r8d,r8d
                else { bytes({0x4c, 0x8b}); x64::state(out, 8, op.rm * 8); }
                if (op.scalar.extension & 2) bytes({0x49, 0xf7, 0xd0}); // not r8
                if (op.scalar.extension & 1) bytes({0x49, 0xff, 0xc0}); // inc r8
                const Byte cc = test_condition(op.scalar.condition);
                // MOV preserves the flags that select the source.
                if (op.rn == 31) { bytes({0xb8}); emit(0); }
                else { bytes({0x48, 0x8b}); x64::state(out, 0, op.rn * 8); }
                bytes({0x49, 0x0f, Byte(0x41 ^ cc), 0xc0}); // cmov!cc rax,r8
                if (op.width == 4) bytes({0x89, 0xc0}); // zero upper 32 bits
                bytes({0x48, 0x89}); x64::state(out, 0, op.rd * 8);
                break;
            }
            case Kind::Logic: {
                if (op.scalar.immediate) { bytes({0x48, 0xb9}); emit(op.imm, 8); }
                else {
                    if (op.rm == 31) bytes({0x31, 0xc9});
                    else { bytes({0x48, 0x8b}); x64::state(out, 1, op.rm * 8); }
                    if (op.shift) {
                        constexpr Byte shift[] = {0xe1, 0xe9, 0xf9, 0xc9}; // shl, shr, sar, ror
                        if (op.width == 8) bytes({0x48});
                        bytes({0xc1, shift[op.scalar.extension], Byte(op.shift)});
                    }
                    if (op.scalar.sub) bytes({0x48, 0xf7, 0xd1});
                }
                if (op.rn == 31) bytes({0x31, 0xc0});
                else { bytes({0x48, 0x8b}); x64::state(out, 0, op.rn * 8); }
                constexpr Byte logic[] = {0x21, 0x09, 0x31, 0x21};
                if (op.width == 8) bytes({0x48});
                bytes({logic[op.scalar.condition], 0xc8}); // op eax,ecx
                if (op.rd != 31) { bytes({0x48, 0x89}); x64::state(out, 0, op.rd * 8); }
                if (op.scalar.flags) {
                    bytes({0x0f, 0x98, 0xc0, 0x0f, 0x94, 0xc1}); // sets al; sete cl
                    bytes({0x0f, 0xb6, 0xc0, 0x0f, 0xb6, 0xc9});
                    bytes({0x8d, 0x04, 0x41, 0xc1, 0xe0, 0x02}); // (2*N + Z) << 2
                    bytes({0x89, 0x82}); emit(offsetof(Machine, nzcv));
                }
                break;
            }
            case Kind::Neon: neon_result = emit_neon(out, op, xmm0); break;
            case Kind::Simd:
                if ((op.simd == Program::SimdOp::Saturated && op.vec.lane_log2 >= 2) ||
                    (op.simd == Program::SimdOp::SaturatedNarrow && op.vec.signed_value))
                    helper(op, &Program::saturate);
                else emit_simd(out, op);
                break;
            case Kind::ShiftLanes: helper(op, &Program::shift_lanes); break;
            case Kind::Integer: emit_integer(out, op); break;
            case Kind::Floating: {
                if (op.fp == F::Constant || op.fp == F::Select) {
                    if (op.fp == F::Constant) {
                        if (op.width == 8) bytes({0x48});
                        bytes({0xb8}); emit(op.imm, op.width);
                    } else {
                        const Byte cc = test_condition(op.real.condition);
                        const Byte rex = op.width == 8 ? 0x49 : 0x41;
                        bytes({rex, 0x8b}); x64::vector_operand(out, 0, op.rn);
                        bytes({rex, 0x0f, Byte(0x41 ^ cc)}); x64::vector_operand(out, 0, op.rm);
                    }
                    bytes({0x66, 0x48, 0x0f, 0x6e, 0xc0}); // movq xmm0,rax
                    x64::vector_op(out, 0, 0x29, 0, op.rd);
                    break;
                }
                if (op.fp == F::Compare) {
                    const Byte compare = op.real.signaling ? 0x2f : 0x2e; // COMIS vs UCOMIS
                    if (op.real.conditional) {
                        const Byte cc = test_condition(op.real.condition);
                        bytes({0xc7, 0x82}); emit(offsetof(Machine, nzcv)); emit(op.addend);
                        local_jump = local(Byte(0x71 ^ cc)); // false: use the literal NZCV
                    }
                    x64::vector_op(out, 0, 0x28, 0, op.rn);
                    if (op.real.immediate) {
                        bytes({0x0f, 0x57, 0xc9}); // xorps xmm1,xmm1
                        if (op.width == 8) bytes({0x66});
                        bytes({0x0f, compare, 0xc1});
                    } else x64::vector_op(out, op.width == 8 ? 0x66 : 0, compare, 0, op.rm);
                    // Preserve flags across all three moves. Unordered sets
                    // CF, ZF and PF simultaneously, so parity takes precedence.
                    bytes({0xb8}); emit(2);
                    bytes({0xb9}); emit(8); bytes({0x0f, 0x42, 0xc1}); // cmovb
                    bytes({0xb9}); emit(6); bytes({0x0f, 0x44, 0xc1}); // cmove
                    bytes({0xb9}); emit(3); bytes({0x0f, 0x4a, 0xc1}); // cmovp
                    bytes({0x89, 0x82}); emit(offsetof(Machine, nzcv));
                    break;
                }
                const bool fused = op.fp >= F::Fma && op.fp <= F::Fnms;
                if (op.fp <= F::Sqrt || (fused && jit_fma3())) {
                    const bool packed = op.real.lanes > 1;
                    const bool half = packed && op.real.lanes * op.width == 8;
                    // For .2S, use a duplicate of the two active lanes in the upper
                    // half. Even zeroing the top two lanes would spuriously signal
                    // invalid operation on 0/0 in a packed divide.
                    auto duplicate = [&](unsigned xmm) {
                        bytes({0x0f, 0x16, Byte(0xc0 + 9 * xmm)}); // movlhps
                    };
                    const Byte prefix = op.width == 4 ? 0xf3 : 0xf2;
                    auto load = [&](unsigned xmm, unsigned reg) {
                        if (packed) x64::vector_op(out, 0, 0x28, xmm, reg);
                        else x64::vector_op(out, prefix, 0x10, xmm, reg); // movss/sd clears upper bits
                    };
                    constexpr Byte arithmetic[] = {0x59, 0x5e, 0x58, 0x5c, 0x59};
                    if (fused) {
                        // 231 uses XMM0 as addend. 213 uses it as a factor.
                        // NaNs are resolved against the original operands below.
                        const bool factor = xmm0 != empty && xmm0 != op.addend;
                        if (xmm0 == empty) load(0, op.addend);
                        load(1, factor && xmm0 == op.rn ? op.rm : op.rn);
                        constexpr Byte offset[]{0, 4, 6, 2}; // +ab+c, -ab+c, -ab-c, +ab-c
                        const Byte opcode = Byte((factor ? 0xa8 : 0xb8) +
                                                 offset[unsigned(op.fp) - unsigned(F::Fma)] + !packed);
                        const auto last = factor ? op.addend : op.rm;
                        if (half) {
                            load(2, last);
                            duplicate(0); duplicate(1); duplicate(2);
                            bytes({0xc4, 0xe2, 0x71, opcode, 0xc2});
                        } else {
                            bytes({0xc4, 0xc2, Byte(op.width == 4 ? 0x71 : 0xf1), opcode});
                            x64::vector_operand(out, 0, last);
                        }
                    } else {
                        const auto other = xmm0 != empty && xmm0 != op.rn ? op.rn : op.rm;
                        if (xmm0 == empty) load(0, op.rn);
                        const Byte kind = packed ? (op.width == 8 ? 0x66 : 0) : prefix;
                        if (op.fp == F::Sqrt) bytes({prefix, 0x0f, 0x51, 0xc0});
                        else if (half) {
                            load(1, other);
                            duplicate(0); duplicate(1);
                            bytes({0x0f, arithmetic[unsigned(op.fp)], 0xc1});
                        } else x64::vector_op(out, kind, arithmetic[unsigned(op.fp)], 0, other);
                        if (op.fp == F::Nmul) {
                            bytes({0xb8}); emit(0x80000000); // scalar sign, all other bits zero
                            bytes({0x66, 0x0f, 0x6e, 0xc8}); // movd xmm1,eax
                            if (op.width == 8) bytes({0x66, 0x0f, 0x73, 0xf9, 4}); // pslldq xmm1,4
                            bytes({0x0f, 0x57, 0xc1}); // xorps xmm0,xmm1
                        }
                    }
                    // A NaN needs ARM payload selection. Rounding a tiny value
                    // to the first normal can hide ARM underflow. Check both
                    // before committing Rd, even when it aliases an input.
                    const bool check_min = fused || op.fp == F::Mul || op.fp == F::Nmul || op.fp == F::Div;
                    if (half) bytes({0xf3, 0x0f, 0x7e, 0xc0}); // movq
                    if (!check_min && i != pair_end && i+1 < end && can_pair(op, code[i+1])) {
                        // Neither instruction can fault or change control flow.
                        // The block budget was checked before the first one.
                        // Preserve a distinct first output until both can be
                        // committed. XMM1 and XMM2 remain scratch registers.
                        if (op.rd != code[i+1].rd) bytes({0x0f, 0x28, 0xd8}); // movaps xmm3,xmm0
                        cached = op.rd;
                        pair_end = consumer = i+1;
                        break;
                    }
                    if (check_min && packed) {
                        // Share the constants across every compiled region.
                        struct alignas(16) Bounds { Vector128 magnitude, minimum; };
                        static constexpr Bounds single{
                            {0x7fffffff7fffffffULL, 0x7fffffff7fffffffULL},
                            {0x0080000000800000ULL, 0x0080000000800000ULL}};
                        static constexpr Bounds wide{
                            {0x7fffffffffffffffULL, 0x7fffffffffffffffULL},
                            {0x0010000000000000ULL, 0x0010000000000000ULL}};
                        bytes({0x48, 0xb8}); emit(reinterpret_cast<U64>(op.width == 4 ? &single : &wide), 8);
                        if (jit_fma3()) bytes({0xc5, 0xf8, 0x54, 0x08}); // vandps xmm1,xmm0,[rax]
                        else bytes({0x0f, 0x28, 0xc8, 0x0f, 0x54, 0x08}); // copy then andps
                    }
                    std::size_t slow, boundary = 0;
                    if (packed) {
                        if (!check_min) {
                            bytes({0x0f, 0x28, 0xc8});
                            if (op.width == 8) bytes({0x66});
                            bytes({0x0f, 0xc2, 0xc8, 3}); // unordered
                        } else if (jit_fma3()) {
                            // AVX EQ_UQ matches equal OR unordered, without signaling quiet NaNs.
                            bytes({0xc5, Byte(op.width == 4 ? 0xf0 : 0xf1), 0xc2, 0x48, 16, 8});
                        } else {
                            bytes({0x0f, 0x28, 0xd0}); // xmm2 = original result
                            if (op.width == 8) bytes({0x66});
                            bytes({0x0f, 0xc2, 0x48, 16, 0}); // magnitude == minimum
                            if (op.width == 8) bytes({0x66});
                            bytes({0x0f, 0xc2, 0xd2, 3, 0x0f, 0x56, 0xca}); // unordered, orps
                        }
                        bytes({0x0f, 0x50, 0xc1, 0x85, 0xc0});
                        slow = local(0x75);
                    } else {
                        if (op.width == 8) bytes({0x66});
                        bytes({0x0f, 0x2e, 0xc0}); // ucomiss/sd xmm0,xmm0
                        slow = local(0x7a);
                        if (check_min) {
                            // Keep scalar checks independent of memory. A
                            // double candidate is confirmed in the helper.
                            if (op.width == 4) bytes({0x66, 0x0f, 0x7e, 0xc0}); // movd eax,xmm0
                            else bytes({0x66, 0x0f, 0xc5, 0xc0, 3, 0xc1, 0xe0, 16}); // high word
                            bytes({0x01, 0xc0, 0x3d}); // discard sign and compare
                            emit(op.width == 4 ? 0x01000000 : 0x00200000);
                            boundary = local(0x74);
                        }
                    }
                    if (i == pair_end && code[i-1].rd != op.rd)
                        x64::vector_op(out, 0, 0x29, 3, code[i-1].rd);
                    x64::vector_op(out, 0, 0x29, 0, op.rd);
                    local_jump = local(0xeb);
                    if (boundary) bind(boundary);
                    bind(slow);
                }
                helper(op, i == pair_end ? replay_pair : &Program::floating);
                break;
            }
            case Kind::Arithmetic: {
                auto wide = [&] { if (op.width == 8) bytes({0x48}); };
                const bool use_sp = op.scalar.extended || (op.scalar.immediate && !op.scalar.conditional);
                if (op.scalar.conditional) {
                    const auto taken = local(Byte(0x70 | test_condition(op.scalar.condition)));
                    bytes({0xc7, 0x82}); emit(offsetof(Machine, nzcv)); emit(op.addend);
                    local_jump = local(0xeb);
                    bind(taken);
                }
                if (op.rn == 31 && !use_sp) bytes({0x31, 0xc0});
                else {
                    wide(); bytes({0x8b});
                    x64::state(out, 0, op.rn == 31 ? offsetof(Machine, sp) : op.rn * 8);
                }
                if (op.scalar.immediate) {
                    wide();
                    if (op.imm < 128) bytes({0x83, Byte(op.scalar.sub ? 0xe8 : 0xc0), Byte(op.imm)});
                    else { bytes({Byte(op.scalar.sub ? 0x2d : 0x05)}); emit(op.imm); }
                } else if (op.rm == 31) bytes({0x31, 0xc9});
                else {
                    const auto field = op.rm * 8;
                    if (op.scalar.extended && (op.scalar.extension & 3) < 2) {
                        // W or X destination, byte or halfword source.
                        wide(); bytes({0x0f, Byte(0xb6 | ((op.scalar.extension & 4) << 1) | (op.scalar.extension & 1))});
                    } else if (op.scalar.extended && op.scalar.extension == 6 && op.width == 8) {
                        bytes({0x48, 0x63}); // movsxd rcx, dword ptr [rdx+field]
                    } else {
                        if (!op.scalar.extended || (op.scalar.extension & 3) == 3) wide();
                        bytes({0x8b});
                    }
                    x64::state(out, 1, field);
                    if (op.shift) {
                        constexpr Byte shifts[] = {0xe1, 0xe9, 0xf9};
                        wide(); bytes({0xc1, shifts[op.scalar.extended ? 0 : op.scalar.extension], Byte(op.shift)});
                    }
                }
                if (op.scalar.with_carry) {
                    bytes({0x0f, 0xba, 0xa2}); emit(offsetof(Machine, nzcv)); emit(1, 1); // bt [nzcv],1
                    if (op.scalar.sub) bytes({0xf5}); // CMC: ARM C=1 means no borrow
                    wide(); bytes({Byte(op.scalar.sub ? 0x19 : 0x11), 0xc8}); // sbb/adc eax,ecx
                } else if (!op.scalar.immediate) {
                    wide(); bytes({Byte(op.scalar.sub ? 0x29 : 0x01), 0xc8});
                }
                if (op.rd != 31 || (use_sp && !op.scalar.flags)) {
                    bytes({0x48, 0x89});
                    x64::state(out, 0, op.rd == 31 ? offsetof(Machine, sp) : op.rd * 8);
                }
                if (op.scalar.flags) {
                    // SETcc and MOV preserve all four flags until captured.
                    bytes({0x0f, 0x98, 0xc0, 0x0f, 0x94, 0xc1}); // N -> AL, Z -> CL
                    bytes({0x41, 0x0f, Byte(op.scalar.sub ? 0x93 : 0x92), 0xc0, 0x41, 0x0f, 0x90, 0xc1});
                    bytes({0x0f, 0xb6, 0xc0, 0x0f, 0xb6, 0xc9});
                    bytes({0x45, 0x0f, 0xb6, 0xc0, 0x45, 0x0f, 0xb6, 0xc9});
                    bytes({0x8d, 0x04, 0x41, 0x43, 0x8d, 0x0c, 0x41}); // 2*N+Z and 2*C+V
                    bytes({0x8d, 0x04, 0x81, 0x89, 0x82}); emit(offsetof(Machine, nzcv));
                }
                break;
            }
            case Kind::Undefined:
                put(offsetof(Machine, pc), program_->base_ + 4 * i);
                helper(op, &Program::slow);
                branch(0, finish);
                break;
            case Kind::Atomic:
            case Kind::Memory: {
                if (op.kind == Kind::Memory) local_jump = emit_memory(out, op, xmm0 != empty);
                static_assert(max_block <= 64 && max_program_words < (1u << 26));
                bytes({0xb8}); emit((i << 6) | (end - i - 1)); // instruction and budget refund
                bytes({0xe8}); jumps.push_back({out.size(), access}); emit(0);
                branch(0x85, finish); // the shared stub tests the result before RET
                break;
            }
            case Kind::Bl:
                put(30 * 8, program_->base_ + (i + 1) * 4);
                [[fallthrough]];
            case Kind::B: direct(0); break;
            case Kind::TestBit:
                if (op.rd == 31) {
                    if (!op.scalar.condition) direct(0);
                } else {
                    bytes({0x48, 0x0f, 0xba}); // bt qword ptr [rdx+disp], imm8
                    x64::state(out, 4, op.rd * 8);
                    emit(op.shift, 1);
                    direct(op.scalar.condition ? 0x82 : 0x83);
                }
                break;
            case Kind::CompareZero:
                if (op.rd == 31) {
                    if (!op.scalar.condition) direct(0);
                } else {
                    if (op.width == 8) bytes({0x48});
                    bytes({0x83}); x64::state(out, 7, op.rd * 8); emit(0, 1);
                    direct(op.scalar.condition ? 0x85 : 0x84);
                }
                break;
            case Kind::Cond: {
                direct(Byte(0x80 | test_condition(op.scalar.condition)));
                break;
            }
            case Kind::Br: case Kind::Blr:
                // Retain the next guest PC in RCX for both the link and
                // the invalid-sentinel fault. BLR X30 reads the old link.
                if (const U64 next = program_->base_ + 4 * (i + 1); next <= UINT32_MAX) {
                    bytes({0xb9}); emit(next);
                } else {
                    bytes({0x48, 0xb9}); emit(next, 8);
                }
                [[fallthrough]];
            case Kind::Ret:
                if (op.rn == 31) bytes({0x31, 0xc0});
                else { bytes({0x48, 0x8b}); x64::state(out, 0, op.rn * 8); }
                if (op.kind != Kind::Ret) {
                    bytes({0x48, 0x3d}); emit(exit_pc); // cmp rax,exit_pc
                    branch(0x84, invalid);
                    if (op.kind == Kind::Blr) {
                        bytes({0x48, 0x89}); x64::state(out, 1, 30 * 8);
                    }
                }
                if (i + 1 != code.size()) branch(0, link_returns ? redirect : outside);
                break;
        }
        const bool loaded = local_jump && op.kind == Kind::Memory && op.mem.vector && op.mem.load;
        const bool computed = local_jump && op.kind == Kind::Floating && op.fp <= F::Fnms;
        if (neon_result || loaded || computed) {
            auto next = i + 1;
            // NDK often schedules SUBS on a loop counter between LDR and ADD.
            // Arithmetic lowering only touches GPRs and never calls a helper.
            if (next < end && code[next].kind == Kind::Arithmetic) ++next;
            const auto reg = loaded && op.mem.pair ? op.rm : op.rd;
            if (next < end && accepts(code[next], reg, computed ? op.real.lanes * op.width : op.width)) {
                consumer = next;
                cached = reg;
                // Slow helpers clobber XMM0. Hot paths jump past this reload.
                if (local_jump) x64::vector_op(out, 0, 0x28, 0, reg);
            }
        }
        if (local_jump) bind(local_jump);
    }
    const auto last = code.back().kind;
    if (program_->paged_ && last != Kind::Ret && last != Kind::Br && last != Kind::Blr &&
        last != Kind::B && last != Kind::Bl && last != Kind::Undefined) {
        // Sequential fall-through, including an untaken final conditional.
        put(offsetof(Machine, pc), program_->base_ + code.size() * sizeof(Word));
        branch(0, finish);
    }
    label(redirect) = Word(out.size());
    if (indirect || links > continuation.size()) {
        // RAX is a guest address. Validate the full 64-bit byte offset,
        // then look up a host offset in the immutable table owned by this
        // NativeFunction. No guest address is used as a host jump target.
        bytes({0x48, 0x89, 0xc1}); // mov rcx,rax
        if (program_->base_ <= 0x7fffffff) {
            bytes({0x48, 0x81, 0xe9}); emit(program_->base_);
        } else {
            bytes({0x49, 0xba}); emit(program_->base_, 8);
            bytes({0x4c, 0x29, 0xd1}); // sub rcx,r10
        }
        bytes({0x48, 0x81, 0xf9}); emit(code.size() * 4); // cmp rcx,text_bytes
        branch(0x83, outside);
        bytes({0xf6, 0xc1, 3}); // test cl,3
        branch(0x85, outside);
        static_assert(sizeof(Word) == 4);
        bytes({0x49, 0xba}); emit(reinterpret_cast<U64>(entries_.data()), 8);
        bytes({0x41, 0x8b, 0x0c, 0x0a, 0x85, 0xc9}); // mov ecx,[r10+rcx]; test ecx,ecx
        branch(0x84, outside); // interpreter handles interiors
        bytes({0x4c, 0x8d, 0x15}); emit(Word(0 - (out.size() + 4))); // lea r10,[rip - position]
        bytes({0x4c, 0x01, 0xd1, 0xff, 0xe1}); // add rcx,r10; jmp rcx
    } else {
        // Small images with only direct calls can test exact return
        // addresses and branch straight to their continuations.
        for (unsigned i = 0; i < links; ++i) {
            const U64 dest = program_->base_ + continuation[i] * 4;
            if (dest <= 0x7fffffff) {
                bytes({0x48, 0x3d}); emit(dest);
            } else {
                bytes({0x48, 0xb9}); emit(dest, 8);
                bytes({0x48, 0x39, 0xc8});
            }
            branch(0x84, continuation[i]);
        }
    }
    label(outside) = Word(out.size());
    bytes({0x48, 0x89, 0x82}); emit(offsetof(Machine, pc)); // save guest target
    branch(0, finish);
    label(budget) = Word(out.size());
    // SUB wrapped modulo 2^64. Adding the full block length recovers the
    // original budget. The interpreter consumes its final 0..63 instructions.
    bytes({0x89, 0xc1, 0xc1, 0xe9, 16}); // mov ecx,eax; shr ecx,16
    bytes({0x48, 0x01, 0xcd}); // add rbp,rcx
    bytes({0x0f, 0xb7, 0xc0, 0x48, 0xb9}); emit(program_->base_, 8);
    bytes({0x48, 0x01, 0xc8, 0x48, 0x89, 0x82}); emit(offsetof(Machine, pc));
    label(finish) = Word(out.size());
    bytes({0x48, 0x89, 0xab}); emit(offsetof(Machine, remaining));
#ifdef _WIN32
    bytes({0x48, 0x83, 0xc4, 0x20});
#endif
    if (memory_sites_) bytes({0x41, 0x5d, 0x41, 0x5c}); // pop r13, r12
    if (vectors) bytes({0x41, 0x5f, 0x41, 0x5e}); // pop r15, r14
    bytes({0x59, 0x5d, 0x5b, 0xc3}); // pop padding, rbp, rbx, ret
    if (memory_sites_) {
        label(access) = Word(out.size());
        // Local CALL leaves the stack misaligned by 8 bytes. Allocate a
        // fresh shadow area below that return address on Win64.
#ifdef _WIN32
        constexpr Byte frame = 40;
        bytes({0x48, 0x89, 0xd9, 0x4c, 0x89, 0xe2, 0x41, 0x89, 0xc0}); // rcx=rbx, rdx=r12, r8d=eax
#else
        constexpr Byte frame = 8;
        bytes({0x48, 0x89, 0xdf, 0x4c, 0x89, 0xe6, 0x89, 0xc2}); // rdi=rbx, rsi=r12, edx=eax
#endif
        bytes({0x48, 0x83, 0xec, frame, 0x48, 0xb8}); emit(reinterpret_cast<U64>(&checked_memory), 8);
        bytes({0xff, 0xd0, 0x48, 0x83, 0xc4, frame});
        bytes({0x48, 0x89, 0xda}); // restore rdx
        // A failing access returns refund+1. LEA and RET preserve the
        // nonzero condition consumed by the caller's JNE to finish.
        bytes({0x85, 0xc0, 0x74, 5, 0x48, 0x8d, 0x6c, 0x05, 0xff, 0xc3});
    }
    if (indirect) {
        label(invalid) = Word(out.size());
        bytes({0x48, 0x83, 0xe9, 4, 0x48, 0x89, 0x8a}); emit(offsetof(Machine, pc));
        bytes({0xc7, 0x82}); emit(offsetof(Machine, fault)); emit(Word(Fault::Return));
        put(offsetof(Machine, address), exit_pc);
        branch(0, finish);
    }
    for (const auto& fix : jumps) {
        if (!label(fix.target)) throw std::logic_error("branch target is not a block head");
        const Word displacement = Word(label(fix.target) - (fix.offset + 4));
        std::memcpy(out.data() + fix.offset, &displacement, sizeof(displacement));
    }
    if (compile_leaves && !program_->paged_) lower_leaves(out, head);
    return out;
}

void NativeFunction::run(Machine& s) const {
    run_region(s);
    if (s.pc != exit_pc && s.fault == Fault::None) { s.fault = Fault::Return; s.address = s.pc; }
}

void NativeFunction::run_region(Machine& s, const GuestServices* services) const {
    GuestFpEnv environment(program_->uses_fp_ && !lazy_fp_, s.fpsr);
    using Entry = void (*)(Machine*, const Byte*, Window*);
    Window window;
    if (memory_sites_) {
        window.program = program_.get();
        window.fp = environment.control();
        Span input{};
        if (!s.data_size && services && services->table_region < s.regions.size()) {
            const auto& table = s.regions[services->table_region];
            if (table.shared && !table.writable && table.base > 32 &&
                table.base <= ~U64{} - table.shared_size)
                input = {table.base, table.shared_size, 0, table.shared.get()};
        } else {
            select_window(s, input, data_base);
        }
        window.spans.fill(input);
#ifndef OB_DISABLE_JIT_LOANS
        // A JNI loan may disappear at the next service call. Reacquire its
        // backing only for this dispatch, after any vector reallocations.
        window.loan.readable = 0;
        if (s.x[0] - GuestServices::loan_begin < GuestServices::loan_end - GuestServices::loan_begin &&
            services && services->loan_region < s.regions.size()) {
            const auto i = services->loan_region;
            const auto& loan = s.regions[i];
            const auto view = loan.view();
            const auto size = view.size();
            if (loan.base == s.x[0] && size <= GuestServices::loan_end - loan.base &&
                size && !loan.relro_end && (!s.journal || s.journal->temporary(i))) {
                window.loan = {loan.base, size, loan.can_write() ? size : 0, view.data()};
                std::fill_n(window.spans.begin(), Window::half, window.loan);
            }
        }
#endif
    }
    const auto start = reinterpret_cast<Entry>(executable_.page_);
    const auto page = static_cast<const Byte*>(executable_.page_);
    while (program_->valid_pc(s.pc) && s.fault == Fault::None) {
        const auto entry = entries_[(s.pc - program_->base_) / 4];
        if (!entry) {
            // Interpreter only until a known entry. Never turn an arbitrary
            // guest-provided offset into a host branch into generated code.
            environment.flush();
            program_->interpret_region(s, 1);
            continue;
        }
        start(&s, page + entry, &window);
        if (s.remaining < block_limit_ && program_->valid_pc(s.pc) && s.fault == Fault::None) {
            environment.flush();
            program_->interpret_region(s);
            break;
        }
    }
}

void Execution::add(std::span<const Word> words, U64 base) {
    validate_range(base, words.size_bytes());
    programs_.push_back(std::make_shared<const Program>(words, base));
}

void Execution::compile(unsigned block_limit, std::size_t page_limit, bool compile_leaves) {
    if (!block_limit || block_limit > NativeFunction::max_block) throw std::invalid_argument("invalid JIT block size");
    std::vector<std::unique_ptr<NativeFunction>> staged;
    std::size_t bytes = 0, mapped = 0;
    for (const auto& program : programs_) {
        auto fn = std::make_unique<NativeFunction>(program, block_limit, compile_leaves && !pages_);
        bytes += fn->size();
        mapped += fn->mapped_size();
        staged.push_back(std::move(fn));
    }
    if (pages_) configure_pages(block_limit, page_limit);
    native_.swap(staged);
    compiled_ = true;
    bytes_ = bytes;
    mapped_ = mapped;
}

std::size_t Execution::block_count() const {
    std::size_t total = pages_ ? page_stats().blocks : 0;
    for (const auto& fn : native_) total += fn->blocks_;
    return total;
}

std::size_t Execution::decoded_bytes() const {
    std::size_t total = pages_ ? page_stats().decoded_bytes : 0;
    for (const auto& p : programs_) total += p->code_.capacity() * sizeof(Program::Instruction);
    return total;
}

std::size_t Execution::entry_bytes() const {
    std::size_t total = pages_ ? page_stats().entry_bytes : 0;
    for (const auto& fn : native_) total += fn->entries_.capacity() * sizeof(fn->entries_[0])
                                        + fn->leaves_.capacity() * sizeof(fn->leaves_[0]);
    return total;
}

void Execution::dispatch(Machine& s, bool native, GuestServices* services, unsigned depth) const {
    if (image_id_ && s.image_id != image_id_) throw std::logic_error("machine belongs to another image");
    if (native && !compiled_) throw std::logic_error("compile before run");
    U64 previous = exit_pc;
    while (s.pc != exit_pc && s.fault == Fault::None) {
        const auto from = previous;
        previous = exit_pc;
        if (s.pc - runtime::base < runtime::slots * 4 && !(s.pc & 3) &&
            runtime_mask_[runtime::slot(s.pc)]) {
            if (!s.remaining) { s.fault = Fault::Budget; return; }
            --s.remaining;
            s.exclusive = {};
            builtin(s, native, services, depth);
            if (s.fault == Fault::None) s.pc = s.x[30];
            continue;
        }
        if (services && !(s.pc & 3) && s.pc - GuestServices::base < GuestServices::size) {
            if (!s.remaining) { s.fault = Fault::Budget; return; }
            --s.remaining;
            s.exclusive = {};
            services->invoke(s);
            s.pc = s.x[30];
            continue;
        }
        std::size_t index = 0;
        while (index < programs_.size() && !programs_[index]->valid_pc(s.pc)) ++index;
        if (index == programs_.size()) {
            const auto pc = s.pc;
            if (pages_ && dispatch_page(s, native, from, services)) {
                previous = pc;
                continue;
            }
            s.fault = Fault::Return;
            s.address = s.pc;
            return;
        }
        if (native) native_[index]->run_region(s, services);
        else programs_[index]->interpret_region(s);
    }
}

// ADR/ADRP and BL embed addresses, so the guest text base is part of the key.
// No hash-only matches or guest pointers. Live handles pin evicted code until RET.
std::shared_ptr<const NativeFunction> FunctionCache::get(std::span<const Word> words, U64 base) {
    std::lock_guard guard(mutex_);
    for (auto it = lru_.begin(); it != lru_.end(); ++it) {
        if (base == it->base && std::equal(words.begin(), words.end(), it->key.begin(), it->key.end())) {
            ++stats_.hits;
            lru_.splice(lru_.begin(), lru_, it);
            return lru_.front().value;
        }
    }
    ++stats_.misses;
    auto value = std::make_shared<const NativeFunction>(std::make_shared<const Program>(words, base));
    const auto charge = value->mapped_size();
    if (charge > limit_) return value;
    while (stats_.bytes > limit_ - charge || lru_.size() >= 256) {
        stats_.bytes -= lru_.back().value->mapped_size();
        lru_.pop_back();
        ++stats_.evictions;
    }
    lru_.push_front({base, std::vector<Word>(words.begin(), words.end()), value});
    stats_.bytes += charge;
    return value;
}

void FunctionCache::clear() {
    std::lock_guard guard(mutex_);
    lru_.clear();
    stats_.bytes = 0;
    ++stats_.invalidations;
}

FunctionCache::Stats FunctionCache::stats() const {
    std::lock_guard guard(mutex_);
    auto result = stats_;
    result.entries = lru_.size();
    return result;
}
} // namespace ob
