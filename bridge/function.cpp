#include "function.hpp"
#include "journal.hpp"
#include "fp_env.hpp"
#include "fp_convert.hpp"
#include "fp_fma.hpp"
#include <bit>
#include <cmath>
#include <cerrno>
#include <limits>
#include <cstring>

namespace ob {
const char* describe(Fault fault) {
    switch (fault) {
        case Fault::None: return "ok";
        case Fault::Budget: return "instruction budget exhausted";
        case Fault::Read: return "invalid read";
        case Fault::Write: return "invalid write";
        case Fault::StackAlignment: return "unaligned stack pointer";
        case Fault::Return: return "invalid guest PC";
        case Fault::Undefined: return "undefined instruction";
        case Fault::Runtime: return "guest runtime fault";
        case Fault::AtomicAlignment: return "unaligned atomic access";
        case Fault::StackCheck: return "guest stack check failed";
        case Fault::Fortify: return "guest FORTIFY check failed";
    }
    return "unknown fault";
}

namespace {
template<bool writing, bool partial = false, typename State>
auto guest_bytes(State& state, U64 addr, std::size_t count) noexcept {
    using View = std::span<std::conditional_t<writing, Byte, const Byte>>;
    if (!count) return View{};
    auto fits = [&count](U64 offset, std::size_t size) {
        if constexpr (partial) {
            if (offset >= size) return false;
            count = std::min(count, size - offset);
            return true;
        }
        return count <= size && offset <= size - count;
    };
    if (state.data_size <= region_size && fits(addr - data_base, state.data_size)) {
        if constexpr (writing) {
            if (state.readonly) return View{};
        }
        return View(state.data).subspan(addr - data_base, count);
    }
    if (fits(addr - stack_base, region_size)) {
        if constexpr (writing) {
            state.stack_floor = std::min(state.stack_floor, Word(addr - stack_base));
        }
        return View(state.stack).subspan(addr - stack_base, count);
    }
    if (addr - GuestHeap::base < GuestHeap::end - GuestHeap::base) {
        if constexpr (writing) return state.heap.write(addr, count, state.journal);
        else return state.heap.read(addr, count, partial);
    }
    for (auto& region : state.regions) {
        const U64 off = addr - region.base;
        const auto size = region.view().size();
        if (!fits(off, size)) continue;
        if constexpr (writing) {
            if (!region.can_write() ||
                (addr < region.relro_end && addr + count > region.relro_start)) return View{};
            if (state.journal && !state.journal->save(region, &region - state.regions.data(), off, count))
                return View{};
            return View(region.bytes).subspan(off, count);
        } else {
            return region.view().subspan(off, count);
        }
    }
    return View{};
}
} // namespace

std::span<const Byte> Machine::read(U64 addr, std::size_t length) const noexcept {
    return guest_bytes<false>(*this, addr, length);
}

std::span<const Byte> Machine::read_window(U64 addr, std::size_t maximum) const noexcept {
    return guest_bytes<false, true>(*this, addr, maximum);
}

std::span<Byte> Machine::write(U64 addr, std::size_t length) noexcept {
    auto bytes = guest_bytes<true>(*this, addr, length);
    if (exclusive.size && !bytes.empty() &&
        (addr - exclusive.address < exclusive.size || exclusive.address - addr < length)) exclusive = {};
    return bytes;
}

static U64 sign_extend(Word v, unsigned bits) {
    const U64 sign = U64(1) << (bits - 1);
    return ((v & (2 * sign - 1)) ^ sign) - sign;
}

Program::Program(std::span<const Word> words, U64 base) : Program(words, base, 0, 0, 0) {}

Program::Program(std::span<const Word> words, U64 base, U64 region_base,
                 std::size_t region_bytes, std::size_t first_entry)
    : base_(base), first_entry_(first_entry), paged_(region_bytes != 0) {
    if (words.empty() || words.size() > max_program_words || first_entry >= words.size())
        throw DecodeError(0, "invalid function size");
    if ((base & 3) || base > ~U64(0) - words.size_bytes() || exit_pc - base < words.size_bytes())
        throw DecodeError(0, "invalid guest text base");
    code_.reserve(words.size());
    for (std::size_t i = 0; i < words.size(); ++i) {
        try {
            auto op = decode_word(words[i], i, words.size(), region_base, region_bytes);
#ifdef OB_DISABLE_JIT_LAZY_FP
            if (op.kind == Kind::Floating || (op.kind == Kind::Status && !op.scalar.flags)) uses_fp_ = true;
#else
            if (op.needs_fp()) uses_fp_ = true;
#endif
            code_.push_back(op);
        } catch (const DecodeError&) {
            if (!paged_) throw;
            // Large ELF pages can also contain embedded data and optional
            // instructions. A reached unsupported word faults at its own PC.
            code_.emplace_back().kind = Kind::Undefined;
        }
    }
    if (!paged_ && code_.back().kind != Kind::Ret && code_.back().kind != Kind::B &&
        code_.back().kind != Kind::Br && code_.back().kind != Kind::Undefined)
        throw DecodeError(words.size() * 4, "function falls off text");
}

Program::Instruction Program::decode_word(Word w, std::size_t i, std::size_t count,
                                          U64 region_base, std::size_t region_bytes) const {
    Instruction op;
    op.rd = w & 31;
    op.rn = (w >> 5) & 31;
    op.rm = (w >> 16) & 31;
    op.width = (w >> 31) ? 8 : 4;
    auto fail = [i](const char* msg) { throw DecodeError(i * 4, msg); };
    auto target = [&](U64 delta) {
        const U64 dest = i + delta;
        if (dest < count) {
            op.imm = dest;
            return;
        }
        const U64 address = base_ + 4 * dest;
        if (!paged_ || address - region_base >= region_bytes) fail("branch outside text");
        op.imm = address;
        op.scalar.external = true;
    };
    if ((w & 0x1f000000) == 0x10000000) {
        op.kind = Kind::Address;
        const U64 pc = base_ + i * 4;
        const U64 delta = sign_extend(((w >> 5) << 2) | ((w >> 29) & 3), 21);
        op.imm = (w >> 31) ? (pc & ~U64(4095)) + (delta << 12) : pc + delta;
    } else if ((w & 0xffffffe0) == 0xd53bd040) {
        op.kind = Kind::ThreadPointer; // MRS Xt, TPIDR_EL0
    } else if ((w & 0xffdfffe0) == 0xd51b4420 || (w & 0xffdfffe0) == 0xd51b4200) {
        op.kind = Kind::Status; // MRS/MSR FPSR or NZCV
        op.scalar.flags = (w & 0x200) != 0;
        op.scalar.load = (w & 0x200000) != 0;
    } else if (!w || (w & 0xffffffe0) == 0xd5380620 ||
               (w & 0xffe0fc00) == 0x1ac04000 || (w & 0xffe0fc00) == 0x1ac04400 ||
               (w & 0xffe0fc00) == 0x1ac04800 || (w & 0xffe0fc00) == 0x9ac04c00 ||
               (w & 0xbfe0fc00) == 0x0ee0e000) {
        // UDF #0, ID_AA64ISAR1_EL1, CRC32B/H/W/X and 64-bit PMULL/2.
        // A DSO may contain optional paths guarded by AT_HWCAP. We do not
        // advertise CPUID, CRC32 or PMULL, so execution traps at that PC.
        op.kind = Kind::Undefined;
    } else if ((w & 0xfffffc1f) == 0xd61f0000 || (w & 0xfffffc1f) == 0xd63f0000) {
        op.kind = (w & 0x00200000) ? Kind::Blr : Kind::Br;
    } else if ((w & 0xfffffc1f) == 0xd65f0000) {
        op.kind = Kind::Ret;
    } else if ((w & 0x7c000000) == 0x14000000) {
        op.kind = (w >> 31) ? Kind::Bl : Kind::B;
        target(sign_extend(w, 26));
    } else if ((w & 0xff000010) == 0x54000000) {
        op.kind = Kind::Cond;
        op.scalar.condition = w & 15;
        target(sign_extend(w >> 5, 19));
    } else if ((w & 0x7e000000) == 0x34000000) {
        op.kind = Kind::CompareZero;
        op.scalar.condition = (w >> 24) & 1;
        target(sign_extend(w >> 5, 19));
    } else if ((w & 0x7e000000) == 0x36000000) {
        op.kind = Kind::TestBit;
        op.scalar.condition = (w >> 24) & 1;
        op.shift = ((w >> 26) & 32) | ((w >> 19) & 31);
        target(sign_extend(w >> 5, 14));
    } else if ((w & 0x3fe00800) == 0x1a800000) {
        op.kind = Kind::Select;
        op.scalar.condition = (w >> 12) & 15;
        op.scalar.extension = ((w >> 29) & 2) | ((w >> 10) & 1); // CSEL, CSINC, CSINV, CSNEG
    } else if ((w & 0x7f800000) == 0x72000000 || (w & 0x1f000000) == 0x0a000000) {
        op.kind = Kind::Logic;
        op.scalar.condition = (w >> 29) & 3; // AND, ORR, EOR, ANDS
        op.scalar.flags = op.scalar.condition == 3;
        op.scalar.immediate = (w >> 28) & 1;
        if (op.scalar.immediate) op.imm = Block::logical_mask(w, i * 4);
        else {
            op.shift = (w >> 10) & 63;
            if (op.shift >= op.width * 8) fail("reserved logic shift");
            op.scalar.extension = (w >> 22) & 3;
            op.scalar.sub = (w >> 21) & 1; // complement the shifted operand
        }
    } else if ((w & 0x1fe0fc00) == 0x1a000000) {
        op.kind = Kind::Arithmetic; // ADC(S), SBC(S)
        op.scalar.with_carry = true;
        op.scalar.sub = (w & 0x40000000) != 0;
        op.scalar.flags = (w & 0x20000000) != 0;
    } else if ((w & 0x3fe00410) == 0x3a400000) {
        op.kind = Kind::Arithmetic; // CCMN, CCMP
        op.scalar.conditional = op.scalar.flags = true;
        op.scalar.condition = (w >> 12) & 15;
        op.scalar.sub = (w & 0x40000000) != 0;
        op.scalar.immediate = (w & 0x800) != 0;
        op.imm = op.rm;
        op.addend = Byte(w & 15);
        op.rd = 31;
    } else if ((w & 0x1f800000) == 0x11000000 || (w & 0x1f200000) == 0x0b000000 ||
               (w & 0x1fe00000) == 0x0b200000) {
        op.scalar.immediate = (w & 0x10000000) != 0;
        op.scalar.extended = !op.scalar.immediate && (w & 0x00200000);
        op.scalar.extension = op.scalar.immediate ? 0 : op.scalar.extended ? (w >> 13) & 7 : (w >> 22) & 3;
        op.shift = op.scalar.immediate ? 0 : ((w >> 10) & (op.scalar.extended ? 7 : 63));
        if (op.scalar.extended && op.shift > 4) fail("reserved extended-register shift");
        if (!op.scalar.extended && op.scalar.extension == 3) fail("reserved shifted-register operation");
        if (op.shift >= op.width * 8) fail("reserved arithmetic shift");
        op.scalar.flags = (w & 0x20000000) != 0;
        op.scalar.sub = (w & 0x40000000) != 0;
        op.imm = U64((w >> 10) & 4095) << ((w & 0x00400000) ? 12 : 0);
        if (op.scalar.extended || op.scalar.extension || op.scalar.flags || op.shift || op.rn == 31 || op.rd == 31)
            op.kind = Kind::Arithmetic;
    } else if (decode_atomic(op, w, i * 4)) {
        op.kind = Kind::Atomic;
    } else if (decode_integer(op, w, i * 4)) {
        op.kind = Kind::Integer;
    } else if ((w & 0x9f20fc00) == 0x0e204400) {
        const unsigned size = (w >> 22) & 3;
        op.width = (w & 0x40000000) ? 16 : 8;
        if (size == 3 && op.width != 16) fail("reserved SIMD shift arrangement");
        op.kind = Kind::ShiftLanes;
        op.vec = {};
        op.vec.lane_log2 = Byte(size);
        op.vec.signed_value = !(w & 0x20000000);
    } else if (decode_simd(op, w, i * 4)) {
        op.kind = Kind::Simd;
    } else if ((w & 0x9f000000) == 0x0e000000) {
        decode_neon(op, w, i * 4);
    } else if ((w & 0xffa01fe0) == 0x1e201000) {
        // FMOV #imm8. A signed 5-bit significand with exponent -3..4.
        op.set_floating();
        op.fp = FloatOp::Constant;
        op.width = w & 0x00400000 ? 8 : 4;
        const U64 raw = (w >> 13) & 255;
        const auto exponent = ((raw >> 4) & 7) ^ 4;
        const unsigned frac = op.width == 4 ? 23 : 52, bias = op.width == 4 ? 127 : 1023;
        op.imm = (raw >> 7) << (op.width * 8 - 1) |
                 (exponent + bias - 3) << frac | (raw & 15) << (frac - 4);
    } else if ((w & 0xffa0fc07) == 0x1e202000 || (w & 0xffa00c00) == 0x1e200400) {
        // FCMP[E] and FCCMP[E]. Bit 4 selects signaling comparison.
        op.set_floating();
        op.fp = FloatOp::Compare;
        op.real.signaling = (w >> 4) & 1;
        op.width = w & 0x00400000 ? 8 : 4;
        op.real.conditional = (w & 0x400) != 0;
        op.real.condition = Byte((w >> 12) & 15);
        op.addend = Byte(w & 15);
        op.real.immediate = !op.real.conditional && (w & 8);
        if (op.real.immediate && op.rm) fail("reserved floating comparison");
    } else if ((w & 0xffa00c00) == 0x1e200c00) {
        op.set_floating();
        op.fp = FloatOp::Select;
        op.width = w & 0x00400000 ? 8 : 4;
        op.real.condition = Byte((w >> 12) & 15);
    } else if ((w & 0xff800000) == 0x1f000000) {
        op.set_floating();
        op.width = w & 0x00400000 ? 8 : 4;
        if (w & 0x200000) op.fp = w & 0x8000 ? FloatOp::Fnms : FloatOp::Fnma;
        else op.fp = w & 0x8000 ? FloatOp::Fms : FloatOp::Fma;
        op.addend = Byte((w >> 10) & 31);
    } else if ((w & 0xffa0fc00) == 0x1e208800 || (w & 0xffbffc00) == 0x1e21c000) {
        op.set_floating();
        op.width = w & 0x00400000 ? 8 : 4;
        op.fp = w & 0x4000 ? FloatOp::Sqrt : FloatOp::Nmul;
    } else if ((w & 0xffa0cc00) == 0x1e200800) {
        op.set_floating();
        op.width = w & 0x00400000 ? 8 : 4;
        op.fp = static_cast<FloatOp>((w >> 12) & 3); // FMUL, FDIV, FADD, FSUB
    } else if ((w & 0xffbffc00) == 0x1e204000 || (w & 0xffbffc00) == 0x1e20c000 ||
               (w & 0xffbffc00) == 0x1e214000) {
        op.set_floating();
        op.width = w & 0x00400000 ? 8 : 4;
        op.fp = w & 0x10000 ? FloatOp::Neg : (w & 0x8000 ? FloatOp::Abs : FloatOp::Move);
    } else if ((w & 0xfffffc00) == 0x1e22c000 || (w & 0xfffffc00) == 0x1e624000) {
        op.set_floating();
        op.width = w & 0x00400000 ? 4 : 8; // destination precision
        op.fp = FloatOp::Convert;
    } else if ((w & 0x7fbefc00) == 0x1e220000 || (w & 0x7fbe0000) == 0x1e020000 ||
               (w & 0x7fa6fc00) == 0x1e200000 || (w & 0x7fbefc00) == 0x1e240000 ||
               (w & 0x7fbe0000) == 0x1e180000) {
        // SCVTF/UCVTF, FCVT[NPMZA][SU], and fixed-point forms of FCVTZ.
        op.set_floating();
        op.width = w & 0x00400000 ? 8 : 4;
        op.real.integer64 = w >> 31;
        op.real.is_unsigned = (w >> 16) & 1;
        op.fp = w & 0x20000 ? FloatOp::FromInt : FloatOp::ToInt;
        op.real.condition = w & 0x40000 ? 4 : (w >> 19) & 3;
        if (!(w & 0x200000)) {
            op.shift = 64 - ((w >> 10) & 63);
            if (op.shift > 32 && !op.real.integer64) fail("reserved fixed-point scale");
        }
    } else if ((w & 0xfffefc00) == 0x1e260000 || (w & 0xfffefc00) == 0x9e660000) {
        op.set_floating();
        op.fp = w & 0x10000 ? FloatOp::FromBits : FloatOp::ToBits;
    } else if ((w & 0x3b200c00) == 0x38200800) {
        // LDR/STR (register offset), optionally scaled by the access size.
        op.kind = Kind::Memory;
        op.mem = {};
        op.mem.extended = true;
        op.mem.extension = (w >> 13) & 7;
        if (!(op.mem.extension & 2)) fail("reserved index extension");
        op.mem.vector = (w & 0x04000000) != 0;
        const unsigned size = w >> 30, opc = (w >> 22) & 3;
        if (op.mem.vector && opc >= 2 && size) fail("reserved vector load/store");
        if (!op.mem.vector && opc >= 2 && (size == 3 || (size == 2 && opc == 3)))
            fail("unsupported signed load or prefetch");
        op.mem.signed_value = !op.mem.vector && opc >= 2;
        op.mem.integer64 = opc == 2;
        op.mem.load = op.mem.signed_value || (opc & 1);
        const unsigned scale = op.mem.vector && opc >= 2 ? 4 : size;
        op.width = 1u << scale;
        op.shift = Byte((w & 0x1000) ? scale : 0);
    } else if ((w & 0x3f000000) == 0x39000000 || (w & 0x3f200000) == 0x38000000 ||
               (w & 0xbf800000) == 0xbd000000 || (w & 0xbfa00000) == 0xbc000000 ||
               (w & 0xff800000) == 0x3d800000 || (w & 0xffa00000) == 0x3c800000) {
        // Integer or S/D/Q LDR/STR, including unscaled, pre- and post-index.
        op.kind = Kind::Memory;
        op.mem = {};
        op.mem.vector = (w & 0x04000000) != 0;
        const auto opc = (w >> 22) & 3;
        op.mem.signed_value = !op.mem.vector && opc >= 2;
        op.mem.integer64 = opc == 2;
        op.mem.load = op.mem.signed_value || (opc & 1);
        op.width = op.mem.vector && opc >= 2 ? 16 : 1u << (w >> 30);
        if (op.mem.signed_value && (op.width == 8 || (op.width == 4 && !op.mem.integer64)))
            fail("unsupported signed load or prefetch");
        if (w & 0x01000000) {
            op.imm = ((w >> 10) & 4095) * op.width;
        } else {
            const unsigned mode = (w >> 10) & 3;
            if (mode == 2) fail("unprivileged addressing unsupported");
            op.mem.post = mode == 1;
            op.mem.writeback = mode != 0;
            op.imm = sign_extend(w >> 12, 9);
        }
    } else if ((w & 0x7e000000) == 0x28000000 || (w & 0x3e000000) == 0x2c000000 ||
               (w & 0xfe400000) == 0x68400000) {
        op.kind = Kind::Memory;
        op.mem = {};
        op.mem.vector = (w & 0x04000000) != 0;
        if (op.mem.vector) {
            if ((w >> 30) == 3) fail("reserved SIMD pair size");
            op.width = 4u << (w >> 30);
        } else if ((w >> 30) == 1) {
            op.mem.signed_value = op.mem.integer64 = true; // LDPSW
            op.width = 4;
        }
        op.mem.pair = true;
        op.rm = (w >> 10) & 31;
        op.mem.load = (w & 0x00400000) != 0;
        const unsigned mode = (w >> 23) & 3;
        if (!mode || (op.mem.load && op.rd == op.rm)) fail("unsupported pair encoding");
        op.mem.post = mode == 1;
        op.mem.writeback = mode != 2;
        op.imm = sign_extend(w >> 15, 7) * op.width;
    }
    if (op.kind == Kind::Alu) {
        const auto inst = Block::decode(w, i * 4);
        op.alu = inst.op;
        op.scalar = {};
        op.rn = Byte(inst.lhs);
        op.scalar.immediate = inst.immediate;
        op.imm = inst.imm;
        op.shift = Byte(((w >> 21) & 3) * 16);
    }
    if (op.kind == Kind::Memory && !op.mem.vector && op.mem.writeback && op.rn != 31 &&
        (op.rd == op.rn || (op.mem.pair && op.rm == op.rn)))
        fail("overlapping writeback");
    return op;
}

bool Program::condition(Word flags, unsigned cond) noexcept {
    const bool n = flags & 8, z = flags & 4, c = flags & 2, v = flags & 1;
    const bool tests[] = {z, c, n, v, c && !z, n == v, !z && n == v, true};
    return tests[cond / 2] != ((cond & 1) && cond != 15);
}

void Program::logical(Machine& s, const Instruction& op) noexcept {
    auto read = [&](unsigned r) -> U64 { return r == 31 ? 0 : s.x[r]; };
    const U64 mask = op.width == 8 ? ~U64(0) : 0xffffffff;
    const U64 a = read(op.rn), b = read(op.rm) & mask;
    U64 value;
    if (op.kind == Kind::Select) {
        value = op.scalar.extension & 2 ? ~b : b;
        value += op.scalar.extension & 1;
        if (condition(s.nzcv, op.scalar.condition)) value = a;
    } else {
        U64 right = op.imm;
        if (!op.scalar.immediate) {
            switch (op.scalar.extension) {
                case 0: right = b << op.shift; break;
                case 1: right = b >> op.shift; break;
                case 2: right = op.width == 4 ? std::int32_t(b) >> op.shift : std::int64_t(b) >> op.shift; break;
                case 3: right = op.width == 4 ? std::rotr(Word(b), op.shift) : std::rotr(b, op.shift); break;
            }
            if (op.scalar.sub) right = ~right;
        }
        value = (op.scalar.condition == 1 ? a | right : op.scalar.condition == 2 ? a ^ right : a & right) & mask;
        if (op.scalar.flags) s.nzcv = value == 0 ? 4 : (value & ((mask >> 1) + 1)) ? 8 : 0;
    }
    if (op.rd != 31) s.x[op.rd] = value & mask;
}

void Program::fp_status(Machine* state, const Instruction* op) noexcept {
    if (op->scalar.load) {
        state->fpsr |= GuestFpEnv::accrued();
        if (op->rd != 31) state->x[op->rd] = state->fpsr;
    } else {
        GuestFpEnv::clear();
        state->fpsr = op->rd == 31 ? 0 : Word(state->x[op->rd]) & Machine::fpsr_mask;
    }
}

// FPCR=0 subset. Preserve the first signaling NaN (otherwise the first quiet
// NaN) and use a positive default NaN for invalid arithmetic on non-NaNs.
void Program::floating(Machine* state, const Instruction* instruction) noexcept {
    const auto& op = *instruction;
    auto& s = *state;
    const U64 integer = op.rn == 31 ? 0 : s.x[op.rn];
    if (op.fp == FloatOp::Constant) {
        s.v[op.rd] = {op.imm, 0};
        return;
    }
    if (op.fp == FloatOp::Select) {
        const U64 value = s.v[condition(s.nzcv, op.real.condition) ? op.rn : op.rm].lo;
        s.v[op.rd] = {op.width == 4 ? Word(value) : value, 0};
        return;
    }
    if (op.fp == FloatOp::Compare) {
        if (op.real.conditional && !condition(s.nzcv, op.real.condition)) {
            s.nzcv = op.addend;
            return;
        }
        // Unordered, equal (including opposite signed zeros), less, greater.
        auto compare = [&]<class F, class U>(U a, U b) -> Word {
            constexpr U sign = U(1) << (sizeof(U) * 8 - 1);
            constexpr U inf = std::bit_cast<U>(std::numeric_limits<F>::infinity());
            constexpr U quiet = (sign - inf) >> 1;
            const bool na = (a & ~sign) > inf, nb = (b & ~sign) > inf;
            if (na || nb) {
                if (op.real.signaling || (na && !(a & quiet)) || (nb && !(b & quiet))) s.fpsr |= 1;
                return 3;
            }
            if (a == b || !((a | b) & ~sign)) return 6;
            auto ordered = [=](U value) { return (value & sign) ? ~value : (value ^ sign); };
            return ordered(a) < ordered(b) ? 8 : 2;
        };
        const U64 a = s.v[op.rn].lo, b = op.real.immediate ? 0 : s.v[op.rm].lo;
        s.nzcv = op.width == 4 ? compare.operator()<float>(Word(a), Word(b))
                               : compare.operator()<double>(a, b);
        return;
    }
    if (op.fp == FloatOp::FromInt) {
        const auto value = conversion::from_integer(integer, op.real.integer64 ? 64 : 32, op.real.is_unsigned,
                                                     op.shift, op.width == 8, s.fpsr);
        s.v[op.rd] = {value, 0};
        return;
    }
    if (op.fp == FloatOp::ToInt) {
        const auto value = conversion::to_integer(s.v[op.rn].lo, op.real.integer64 ? 64 : 32, op.real.is_unsigned,
                                                  op.shift, op.width == 8, op.real.condition, s.fpsr);
        if (op.rd != 31) s.x[op.rd] = value;
        return;
    }
    if (op.fp == FloatOp::ToBits) {
        const U64 source = s.v[op.rn].lo;
        if (op.rd != 31) s.x[op.rd] = op.width == 4 ? Word(source) : source;
        return;
    }
    auto evaluate = [&]<class F, class U>(U64 source, U b, U c) -> U {
        constexpr U sign = U(1) << (sizeof(U) * 8 - 1);
        constexpr U inf = std::bit_cast<U>(std::numeric_limits<F>::infinity());
        constexpr U quiet = (sign - inf) >> 1;
        const U a = op.fp == FloatOp::Fms || op.fp == FloatOp::Fnma ? U(source) ^ sign : U(source);
        if (op.fp == FloatOp::Fnma || op.fp == FloatOp::Fnms) c ^= sign;
        if (op.fp == FloatOp::Sqrt) b = 0;
        switch (op.fp) {
            case FloatOp::FromBits: return U(integer);
            case FloatOp::Move: return a;
            case FloatOp::Neg: return a ^ sign;
            case FloatOp::Abs: return a & ~sign;
            case FloatOp::Convert:
                if constexpr (sizeof(F) == 4) {
                    if ((source & 0x7fffffffffffffffULL) > 0x7ff0000000000000ULL) {
                        if (!(source & (U64(1) << 51))) s.fpsr |= 1;
                        return (Word(source >> 32) & sign) | inf | quiet | (Word(source >> 29) & 0x7fffff);
                    }
                    const U converted = std::bit_cast<U>(F(std::bit_cast<double>(source)));
                    if ((converted & ~sign) == sign - inf &&
                        (source & 0x7fffffffffffffffULL) < 0x3810000000000000ULL) s.fpsr |= 0x18;
                    return converted;
                } else {
                    if ((source & 0x7fffffff) > 0x7f800000) {
                        if (!(source & (1u << 22))) s.fpsr |= 1;
                        return ((source & 0x80000000) << 32) | inf | quiet | ((source & 0x7fffff) << 29);
                    }
                    return std::bit_cast<U>(F(std::bit_cast<float>(Word(source))));
                }
            default: break;
        }
        const bool fused = op.fp >= FloatOp::Fma && op.fp <= FloatOp::Fnms;
        const bool na = (a & ~sign) > inf, nb = (b & ~sign) > inf, nc = fused && (c & ~sign) > inf;
        // FPMulAdd processes NaNs in addend, first, second order. A quiet
        // NaN addend with zero times infinity yields the default NaN.
        if ((na && !(a & quiet)) || (nb && !(b & quiet)) || (nc && !(c & quiet))) s.fpsr |= 1;
        if (nc && !(c & quiet)) return c | quiet;
        if (na && !(a & quiet)) return a | quiet;
        if (nb && !(b & quiet)) return b | quiet;
        if (nc) {
            if (((a & ~sign) == inf && !(b & ~sign)) || ((b & ~sign) == inf && !(a & ~sign))) {
                s.fpsr |= 1;
                return inf | quiet;
            }
            return c;
        }
        if (na || nb) return na ? a : b;
        if (fused && ((a & ~sign) == inf || (b & ~sign) == inf)) {
            const U product = inf | ((a ^ b) & sign);
            if (!(a & ~sign) || !(b & ~sign) || c == (product ^ sign)) {
                s.fpsr |= 1;
                return inf | quiet;
            }
            return product;
        }
        if (fused) return (c & ~sign) == inf ? c : fp::Finite<U>::multiply_add(a, b, c, s.fpsr);
        const F x = std::bit_cast<F>(a), y = std::bit_cast<F>(b);
        F value;
        switch (op.fp) {
            case FloatOp::Nmul:
            case FloatOp::Mul: value = x * y; break;
            case FloatOp::Sqrt: {
                const int saved = errno;
                value = std::sqrt(x);
                errno = saved;
                break;
            }
            case FloatOp::Div: value = x / y; break;
            case FloatOp::Add: value = x + y; break;
            default: value = x - y; break;
        }
        const U raw = std::bit_cast<U>(value);
        if ((raw & ~sign) > inf) {
            s.fpsr |= 1;
            return inf | quiet;
        }
        // ARM FPCR.AH=0 detects tininess before rounding. Check exactly
        // at the boundary where SSE can miss this underflow.
        if ((raw & ~sign) == sign - inf) {
            if (op.fp == FloatOp::Mul || op.fp == FloatOp::Nmul)
                return fp::Finite<U>::multiply_add(a, b, 0, s.fpsr);
            if (op.fp == FloatOp::Div && fp::Finite<U>::tiny_quotient(a, b)) s.fpsr |= 0x18;
        }
        return raw;
    };
    // Read every input before updating the destination. A scalar or .2S
    // write clears unused bits even if the destination aliases an input.
    auto lanes = [&]<class F, class U>() {
        using Values = std::array<U, sizeof(Vector128) / sizeof(U)>;
        const auto a = std::bit_cast<Values>(s.v[op.rn]);
        const auto b = std::bit_cast<Values>(s.v[op.rm]);
        const auto c = std::bit_cast<Values>(s.v[op.addend]);
        Values out{};
        for (unsigned i = 0; i < op.real.lanes; ++i) {
            const U64 source = op.fp == FloatOp::Convert ? s.v[op.rn].lo : a[i];
            out[i] = evaluate.operator()<F, U>(source, b[i], c[i]);
            // FNMUL negates *after* multiply, including a propagated or default NaN.
            if (op.fp == FloatOp::Nmul) out[i] ^= U(1) << (sizeof(U) * 8 - 1);
        }
        return std::bit_cast<Vector128>(out);
    };
    s.v[op.rd] = op.width == 4 ? lanes.operator()<float, Word>() : lanes.operator()<double, U64>();
}

// Shared checked helpers. No exceptions or guest pointers cross the generated frame.
U64 Program::updated_address(const Machine& s, const Instruction& op, U64 base) noexcept {
    if (!op.mem.extended) return base + op.imm;
    U64 displacement = op.rm == 31 ? 0 : s.x[op.rm];
    if (op.mem.extension == 2) displacement = Word(displacement); // UXTW
    if (op.mem.extension == 6) displacement = sign_extend(Word(displacement), 32); // SXTW
    return base + (displacement << op.shift);
}

bool Program::slow(Machine* state, const Instruction* instruction) noexcept {
    auto& s = *state;
    const auto& op = *instruction;
    auto read = [&](unsigned r) -> U64 { return r == 31 ? 0 : s.x[r]; };
    if (op.kind == Kind::Undefined) {
        s.fault = Fault::Undefined;
        s.address = s.pc;
        return false;
    }
    if (op.kind == Kind::Br || op.kind == Kind::Blr) {
        const U64 dest = read(op.rn); // BLR X30 reads its target before writing LR
        if (dest == exit_pc) {
            s.fault = Fault::Return;
            s.address = dest;
            return false;
        }
        if (op.kind == Kind::Blr) s.x[30] = s.pc + 4;
        s.pc = dest;
        return true;
    }
    auto& base = op.rn == 31 ? s.sp : s.x[op.rn];
    if (op.kind == Kind::Arithmetic) {
        const U64 mask = op.width == 8 ? ~U64(0) : 0xffffffff;
        const U64 sign = (mask >> 1) + 1;
        if (op.scalar.conditional && !condition(s.nzcv, op.scalar.condition)) {
            s.nzcv = op.addend;
            return true;
        }
        const bool use_sp = (op.scalar.immediate && !op.scalar.conditional) || op.scalar.extended;
        const U64 a = (use_sp ? base : read(op.rn)) & mask;
        U64 b = op.scalar.immediate ? op.imm : read(op.rm);
        if (op.scalar.extended) {
            const unsigned bits = 8u << (op.scalar.extension & 3);
            if (bits < 64) {
                if (op.scalar.extension & 4) b = sign_extend(Word(b), bits);
                else b &= (U64(1) << bits) - 1;
            }
        }
        if (op.scalar.extended || !op.scalar.extension) b = (b << op.shift) & mask;
        else if (op.scalar.extension == 1) b = (b & mask) >> op.shift;
        else {
            const auto source = op.width == 8 ? b : sign_extend(Word(b), 32);
            b = U64(std::bit_cast<std::int64_t>(source) >> op.shift) & mask;
        }
        const U64 input = op.scalar.with_carry ? ((s.nzcv >> 1) & 1) ^ Word(op.scalar.sub) : 0;
        const U64 result = (op.scalar.sub ? a - b - input : a + b + input) & mask;
        if (op.scalar.flags) {
            const bool carry = op.scalar.sub ? (a > b || (a == b && !input)) :
                                       (result < a || (result == a && input));
            const bool overflow = ((op.scalar.sub ? a ^ b : ~(a ^ b)) & (a ^ result) & sign) != 0;
            s.nzcv = ((result & sign) ? 8u : 0u) | (result == 0 ? 4u : 0u) |
                     (carry ? 2u : 0u) | Word(overflow);
        }
        if (op.rd != 31) s.x[op.rd] = result;
        else if (use_sp && !op.scalar.flags) s.sp = result;
        return true;
    }

    const U64 updated = updated_address(s, op, base);
    const U64 addr = op.mem.post ? base : updated;
    const unsigned total = op.width * (op.mem.pair ? 2 : 1);
    auto fail = [&](Fault fault, U64 location) {
        s.fault = fault;
        s.address = location;
        return false;
    };
    if (op.rn == 31 && (base & 15)) return fail(Fault::StackAlignment, base);
    // Check the complete pair before changing either memory or the register file.
    if (op.mem.load) {
        const auto bytes = s.read(addr, total);
        if (bytes.empty()) return fail(Fault::Read, addr);
        auto load = [&](unsigned r, const Byte* p) {
            if (op.mem.vector) {
                Vector128 value{};
                std::memcpy(&value, p, op.width);
                s.v[r] = value;
            } else {
                U64 value = 0;
                std::memcpy(&value, p, op.width);
                if (op.mem.signed_value) {
                    value = sign_extend(Word(value), op.width * 8);
                    if (!op.mem.integer64) value = Word(value);
                }
                if (r != 31) s.x[r] = value;
            }
        };
        load(op.rd, bytes.data());
        if (op.mem.pair) load(op.rm, bytes.data() + op.width);
    } else {
        const auto bytes = s.write(addr, total);
        if (bytes.empty()) return fail(Fault::Write, addr);
        auto store = [&](unsigned r, Byte* p) {
            if (op.mem.vector) std::memcpy(p, &s.v[r], op.width);
            else {
                const U64 value = read(r);
                std::memcpy(p, &value, op.width);
            }
        };
        store(op.rd, bytes.data());
        if (op.mem.pair) store(op.rm, bytes.data() + op.width);
    }
    if (op.mem.writeback) base = updated;
    return true;
}

bool Program::valid_pc(U64 pc) const noexcept {
    return !(pc & 3) && pc - base_ < code_.size() * 4;
}

void Program::interpret(Machine& s) const {
    interpret_region(s);
    if (s.pc != exit_pc && s.fault == Fault::None) { s.fault = Fault::Return; s.address = s.pc; }
}

void Program::interpret_region(Machine& s, std::size_t limit) const {
    GuestFpEnv environment(uses_fp_, s.fpsr);
    while (valid_pc(s.pc) && s.fault == Fault::None && limit) {
        --limit;
        if (!s.remaining) { s.fault = Fault::Budget; return; }
        --s.remaining;
        const auto& op = code_[(s.pc - base_) / 4];
        U64 next = s.pc + 4;
        const auto dest = [&] { return op.scalar.external ? op.imm : base_ + 4 * op.target(); };
        switch (op.kind) {
            case Kind::Address: if (op.rd != 31) s.x[op.rd] = op.imm; break;
            case Kind::ThreadPointer: if (op.rd != 31) s.x[op.rd] = s.tp; break;
            case Kind::Status:
                if (!op.scalar.flags) fp_status(&s, &op);
                else if (op.scalar.load) {
                    if (op.rd != 31) s.x[op.rd] = s.nzcv << 28;
                } else s.nzcv = op.rd == 31 ? 0 : Word(s.x[op.rd]) >> 28;
                break;
            case Kind::Alu: Block::interpret_one(s.x, op.as_alu()); break;
            case Kind::Select:
            case Kind::Logic: logical(s, op); break;
            case Kind::Integer: integer(s, op); break;
            case Kind::Atomic: if (!atomic(&s, &op)) return; break;
            case Kind::ShiftLanes: shift_lanes(&s, &op); break;
            case Kind::Floating: floating(&s, &op); break;
            case Kind::Neon: interpret_neon(s, op); break;
            case Kind::Simd: interpret_simd(s, op); break;
            case Kind::Br:
            case Kind::Blr:
            case Kind::Undefined: slow(&s, &op); continue;
            case Kind::Arithmetic:
            case Kind::Memory: if (!slow(&s, &op)) return; break;
            case Kind::Bl: s.x[30] = next; [[fallthrough]];
            case Kind::B: next = dest(); break;
            case Kind::Cond: if (condition(s.nzcv, op.scalar.condition)) next = dest(); break;
            case Kind::CompareZero: {
                const U64 value = op.rd == 31 ? 0 : s.x[op.rd];
                if (((op.width == 8 ? value : Word(value)) != 0) == bool(op.scalar.condition)) next = dest();
                break;
            }
            case Kind::TestBit: {
                const U64 value = op.rd == 31 ? 0 : s.x[op.rd];
                if (((value >> op.shift) & 1) == op.scalar.condition) next = dest();
                break;
            }
            case Kind::Ret: next = op.rn == 31 ? 0 : s.x[op.rn]; break;
        }
        s.pc = next;
    }
}
} // namespace ob
