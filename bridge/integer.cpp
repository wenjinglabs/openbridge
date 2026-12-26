#include "function.hpp"
#include "wide.hpp"
#include <bit>
#include <limits>

namespace ob {
namespace {
U64 low_mask(unsigned count) {
    return ~U64(0) >> (64 - count);
}

U64 signed_word(U64 value) {
    return (Word(value) ^ U64(0x80000000)) - U64(0x80000000);
}

U64 high_half(U64 a, U64 b, bool is_signed) {
    U64 high = multiply_high(a, b);
    if (is_signed) {
        if (a >> 63) high -= b;
        if (b >> 63) high -= a;
    }
    return high;
}
} // namespace

bool Program::decode_integer(Instruction& op, Word word, std::size_t offset) {
    op.field = {};
    using I = IntegerOp;
    const bool wide = op.width == 8;
    const unsigned bits = op.width * 8;
    if ((word & 0x1f800000) == 0x13000000) {
        const unsigned encoding = (word >> 29) & 3;
        const unsigned r = (word >> 16) & 63, s = (word >> 10) & 63;
        if (encoding == 3 || bool(word & 0x00400000) != wide || r >= bits || s >= bits)
            throw DecodeError(offset, "reserved bitfield encoding");
        op.integer = I(encoding); // SBFM, BFM, UBFM
        // Normalize the two encodings into source shift, field size and
        // destination shift. The field never straddles the register boundary.
        op.shift = Byte(s >= r ? r : 0);
        op.field.condition = Byte(s + 1 - op.shift);
        op.field.extension = Byte(s >= r ? 0 : bits - r);
        op.imm = low_mask(op.field.condition);
    } else if ((word & 0x7fa00000) == 0x13800000) {
        op.integer = I::Extract;
        op.shift = (word >> 10) & 63;
        if (bool(word & 0x00400000) != wide || op.shift >= bits)
            throw DecodeError(offset, "reserved EXTR encoding");
    } else if ((word & 0x7fe0f000) == 0x1ac02000) {
        op.integer = I::Shift;
        op.field.extension = (word >> 10) & 3;
    } else if ((word & 0x7fe0f800) == 0x1ac00800) {
        op.integer = I::Divide;
        op.field.signed_value = (word & 0x400) != 0;
    } else if ((word & 0x7fe00000) == 0x1b000000 || (word & 0xff600000) == 0x9b200000) {
        op.integer = (word & 0x200000) ? I::WideMadd : I::Madd;
        op.addend = Byte((word >> 10) & 31);
        op.field.sub = (word & 0x8000) != 0;
        op.field.signed_value = !(word & 0x800000);
    } else if ((word & 0xff60fc00) == 0x9b407c00) {
        op.integer = I::MulHigh;
        op.field.signed_value = !(word & 0x800000);
    } else if ((word & 0x7fffe000) == 0x5ac00000) {
        const auto encoding = (word >> 10) & 7;
        if (encoding > 5 || (encoding == 3 && !wide))
            throw DecodeError(offset, "unsupported one-source integer operation");
        if (!encoding) op.integer = I::Rbit;
        else if (encoding < 4) {
            op.integer = I::Reverse;
            op.field.extension = 1u << encoding; // REV16, REV32, REV64
        } else op.integer = encoding == 4 ? I::Clz : I::Cls;
    } else {
        return false;
    }
    return true;
}

void Program::integer(Machine& state, const Instruction& op) noexcept {
    using I = IntegerOp;
    if (op.rd == 31) return;
    const unsigned bits = op.width * 8;
    const auto mask = low_mask(bits);
    auto reg = [&](unsigned n) { return n == 31 ? U64(0) : state.x[n] & mask; };
    const U64 a = reg(op.rn), b = reg(op.rm);
    U64 value = 0;
    switch (op.integer) {
        case I::SignedField:
        case I::UnsignedField:
        case I::MergeField: {
            value = (a >> op.shift) & op.imm;
            if (op.integer == I::SignedField) {
                const auto sign = U64(1) << (op.field.condition - 1);
                value = (value ^ sign) - sign;
            }
            value <<= op.field.extension;
            if (op.integer == I::MergeField)
                value |= reg(op.rd) & ~(op.imm << op.field.extension);
            break;
        }
        case I::Extract:
            value = op.shift ? (a << (bits - op.shift)) | (b >> op.shift) : b;
            break;
        case I::Shift: {
            const auto amount = unsigned(b) & (bits-1);
            switch (op.field.extension) {
                case 0: value = a << amount; break;
                case 1: value = a >> amount; break;
                case 2: value = U64(std::bit_cast<std::int64_t>(bits == 64 ? a : signed_word(a)) >> amount); break;
                case 3: value = bits == 64 ? std::rotr(a, int(amount)) : std::rotr(Word(a), int(amount)); break;
            }
            break;
        }
        case I::WideMadd:
        case I::Madd: {
            auto factor = [&](U64 v) -> U64 {
                if (op.integer == I::Madd) return v;
                return op.field.signed_value ? signed_word(v) : Word(v);
            };
            const U64 product = factor(a) * factor(b);
            value = op.field.sub ? reg(op.addend) - product : reg(op.addend) + product;
            break;
        }
        case I::MulHigh:
            value = high_half(a, b, op.field.signed_value);
            break;
        case I::Divide:
            if (!b) break;
            if (!op.field.signed_value) value = a / b;
            else {
                const auto x = std::bit_cast<std::int64_t>(bits == 64 ? a : signed_word(a));
                const auto y = std::bit_cast<std::int64_t>(bits == 64 ? b : signed_word(b));
                value = y == -1 ? U64(0) - a : U64(x / y);
            }
            break;
        case I::Rbit:
            for (unsigned i = 0; i < bits; ++i) value = (value << 1) | ((a >> i) & 1);
            break;
        case I::Reverse:
            for (unsigned i = 0; i < op.width; ++i)
                value |= ((a >> (i * 8)) & 255) << ((i ^ (op.field.extension - 1)) * 8);
            break;
        case I::Clz:
        case I::Cls: {
            const bool sign = op.integer == I::Cls;
            const auto v = sign && (a >> (bits - 1)) ? ~a & mask : a;
            value = std::countl_zero(v) - (64 - bits) - sign;
            break;
        }
    }
    state.x[op.rd] = value & mask;
}
} // namespace ob
