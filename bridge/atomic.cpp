#include "function.hpp"
#include <algorithm>
#include <atomic>
#include <cstring>

namespace ob {
bool Program::decode_atomic(Instruction& op, Word w, std::size_t offset) {
    op.mem = {};
    using A = AtomicOp;
    if ((w & 0xfffff0ff) == 0xd503305f) { op.atomic = A::Cancel; return true; } // CLREX
    if ((w & 0xfffff0ff) == 0xd50330bf || (w & 0xfffff0ff) == 0xd503309f || w == 0xd5033fdf) {
        op.atomic = A::Barrier; // DMB, DSB, ISB
        return true;
    }
    if ((w & 0x3f200c00) == 0x38200000) {
        const unsigned code = (w >> 12) & 15;
        if ((w & 0x3ffffc00) == 0x38bfc000) op.atomic = A::Load; // LDAPR
        else if (code <= unsigned(A::Swap)) op.atomic = A(code);
        else throw DecodeError(offset, "unsupported atomic operation");
        op.width = Byte(1u << (w >> 30));
        return true;
    }
    if ((w & 0x3f000000) != 0x08000000) return false;
    const auto size = w >> 30;
    const bool ordered = w & 0x00800000, load = w & 0x00400000, pair = w & 0x00200000;
    op.width = Byte(1u << size);
    op.addend = Byte((w >> 10) & 31); // second transfer register (Rt2)
    if (ordered && !pair) {
        if (!(w & 0x8000) || op.rm != 31 || op.addend != 31)
            throw DecodeError(offset, "unsupported ordered memory operation");
        op.atomic = load ? A::Load : A::Store; // LDAR, STLR
    } else if (pair && (ordered || size < 2)) {
        if (op.addend != 31) throw DecodeError(offset, "reserved compare-exchange encoding");
        op.atomic = A::CompareSwap;
        if (!ordered) { // CASP uses consecutive register pairs starting at an even register.
            if ((op.rd | op.rm) & 1) throw DecodeError(offset, "invalid CASP register pair");
            op.mem.pair = true;
            op.width = size ? 8 : 4;
        }
    } else {
        op.mem.pair = pair;
        op.atomic = load ? A::ExclusiveLoad : A::ExclusiveStore;
        if ((!pair && op.addend != 31) || (load && op.rm != 31))
            throw DecodeError(offset, "reserved exclusive memory operation");
        if (load && pair && op.rd == op.addend)
            throw DecodeError(offset, "overlapping exclusive load destinations");
        if (!load && (op.rm == op.rd || (pair && op.rm == op.addend) || (op.rm == op.rn && op.rn != 31)))
            throw DecodeError(offset, "overlapping exclusive store status");
    }
    return true;
}

// A GuestProcess has one active guest call. Its mutex orders accesses between
// logical threads. A complete read-modify-write therefore finishes before a
// second guest instruction can observe it, including the two words of CASP.
// This does not support simultaneous unsynchronized host access to a Machine.
bool Program::atomic(Machine* state, const Instruction* instruction) noexcept {
    using A = AtomicOp;
    auto& s = *state;
    const auto& op = *instruction;
    const auto kind = op.atomic;
    if (kind == A::Cancel) { s.exclusive = {}; return true; }
    if (kind == A::Barrier) {
        std::atomic_thread_fence(std::memory_order_seq_cst);
        return true;
    }
    const U64 address = op.rn == 31 ? s.sp : s.x[op.rn];
    const unsigned width = op.width;
    const unsigned length = width * (op.mem.pair ? 2 : 1);
    auto fault = [&](Fault value) {
        s.address = address;
        s.fault = value;
        return false;
    };
    if (op.rn == 31 && (address & 15)) return fault(Fault::StackAlignment);
    if (address & (length - 1)) return fault(Fault::AtomicAlignment);
    const auto mask = ~U64(0) >> (64 - 8 * width);
    auto read = [&](unsigned r) -> U64 { return r == 31 ? 0 : s.x[r] & mask; };
    auto put = [&](unsigned r, U64 value) { if (r != 31) s.x[r] = value; };
    auto load = [width](const Byte* bytes) {
        U64 value = 0;
        std::memcpy(&value, bytes, width);
        return value;
    };
    auto store = [width](Byte* bytes, U64 value) { std::memcpy(bytes, &value, width); };
    if (kind == A::Load || kind == A::ExclusiveLoad) {
        const auto src = s.read(address, length);
        if (src.empty()) return fault(Fault::Read);
        if (kind == A::ExclusiveLoad) s.exclusive = {address, length};
        put(op.rd, load(src.data()));
        if (op.mem.pair) put(op.addend, load(src.data() + width));
        return true;
    }
    if (kind == A::ExclusiveStore) {
        const bool reserved = s.exclusive == Machine::Reservation{address, length};
        s.exclusive = {};
        if (!reserved) { put(op.rm, 1); return true; }
    }
    // Obtain one checked writable span. This also captures every touched
    // journal page before modifying memory, and invalidates overlapping LDXR.
    const auto mem = s.write(address, length);
    if (mem.empty()) return fault(Fault::Write);
    auto* data = mem.data();
    if (kind == A::Store || kind == A::ExclusiveStore) {
        store(data, read(op.rd));
        if (op.mem.pair) store(data + width, read(op.addend));
        if (kind == A::ExclusiveStore) put(op.rm, 0);
        return true;
    }
    const U64 previous = load(data), operand = read(op.rm);
    if (kind == A::CompareSwap) {
        const auto high = op.mem.pair ? load(data + width) : 0;
        if (previous == operand && (!op.mem.pair || high == read(op.rm + 1))) {
            store(data, read(op.rd));
            if (op.mem.pair) store(data + width, read(op.rd + 1));
        }
        put(op.rm, previous);
        if (op.mem.pair) put(op.rm + 1, high);
        return true;
    }
    const auto sign = (mask >> 1) + 1;
    U64 value;
    switch (kind) {
        case A::Add: value = previous + operand; break;
        case A::Clear: value = previous & ~operand; break;
        case A::Xor: value = previous ^ operand; break;
        case A::Set: value = previous | operand; break;
        case A::SMax: value = std::max(previous ^ sign, operand ^ sign) ^ sign; break;
        case A::SMin: value = std::min(previous ^ sign, operand ^ sign) ^ sign; break;
        case A::UMax: value = std::max(previous, operand); break;
        case A::UMin: value = std::min(previous, operand); break;
        case A::Swap: value = operand; break;
        default: return fault(Fault::Undefined);
    }
    store(data, value);
    put(op.rd, previous);
    return true;
}
} // namespace ob
