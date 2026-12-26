#include "call.hpp"
#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string>

namespace ob {
namespace {
struct TypeInfo {
    std::string_view name;
    unsigned bits;
    bool is_signed;
};
constexpr TypeInfo types[] = {
    {"void", 0, false}, {"i8", 8, true}, {"u8", 8, false}, {"i16", 16, true},
    {"u16", 16, false}, {"i32", 32, true}, {"u32", 32, false}, {"i64", 64, true},
    {"u64", 64, false}, {"ptr", 64, false}, {"pair64", 128, false}, {"u128", 128, false},
    {"f32", 32, false}, {"f64", 64, false}
};
bool is_float(AbiType type) { return type == AbiType::F32 || type == AbiType::F64; }
const TypeInfo& info(AbiType type) {
    const auto index = static_cast<std::size_t>(type);
    if (index >= std::size(types)) throw AbiError("invalid ABI type");
    return types[index];
}
U64 canonical(U64 value, TypeInfo t) {
    if (t.bits >= 64) return value;
    if (!t.bits) return 0;
    const auto sign = U64(1) << (t.bits - 1);
    value &= (sign << 1) - 1;
    return t.is_signed ? (value ^ sign) - sign : value;
}
U64 magnitude(std::string_view text) {
    const bool hex = text.starts_with("0x") || text.starts_with("0X");
    if (hex) text.remove_prefix(2);
    U64 value{};
    const auto end = text.data() + text.size();
    const auto parsed = std::from_chars(text.data(), end, value, hex ? 16 : 10);
    if (parsed.ec != std::errc{} || parsed.ptr != end) throw AbiError("invalid integer");
    return value;
}
bool mapped(const Machine& state, U64 address) {
    return !address || !state.read(address, 1).empty();
}
} // namespace

std::string_view type_name(AbiType type) { return info(type).name; }
AbiType parse_type(std::string_view name) {
    for (std::size_t i = 0; i < std::size(types); ++i)
        if (types[i].name == name) return static_cast<AbiType>(i);
    throw AbiError("unsupported ABI type");
}

AbiValue parse_argument(std::string_view text) {
    const auto colon = text.find(':');
    if (colon == text.npos) throw AbiError("expected type:value");
    const auto type = parse_type(text.substr(0, colon));
    const auto t = info(type);
    auto value = text.substr(colon + 1);
    if (!t.bits) throw AbiError("void argument");
    if (is_float(type)) {
        if (value.starts_with("0x") || value.starts_with("0X")) {
            const auto raw = magnitude(value);
            if (raw != canonical(raw, t)) throw AbiError("floating bits outside declared width");
            return {type, raw};
        }
        if (value.empty() || value.find_first_not_of("0123456789.eE+-") != value.npos)
            throw AbiError("expected decimal float or 0x bit pattern");
        // NDK libc++ does not provide floating-point from_chars on all targets.
        const std::string input(value);
        char* end{};
        auto checked = [&](auto x) {
            if (end != input.data() + input.size() || !std::isfinite(x))
                throw AbiError("invalid or overflowing decimal float");
            return AbiValue::floating(x);
        };
        if (type == AbiType::F32) return checked(std::strtof(input.c_str(), &end));
        return checked(std::strtod(input.c_str(), &end));
    }
    if (t.bits == 128) {
        const auto comma = value.find(',');
        if (comma == value.npos) throw AbiError("expected two 64-bit words");
        return {type, magnitude(value.substr(0, comma)), magnitude(value.substr(comma + 1))};
    }
    if (type == AbiType::Ptr && (value == "data" || value.starts_with("data+"))) {
        const U64 offset = value == "data" ? 0 : magnitude(value.substr(5));
        if (offset >= region_size) throw AbiError("data offset out of range");
        return {type, data_base + offset};
    }
    const bool negative = value.starts_with('-');
    if (negative && !t.is_signed) throw AbiError("negative unsigned argument");
    if (negative) value.remove_prefix(1);
    const U64 n = magnitude(value);
    const U64 sign = U64(1) << (t.bits - 1);
    const U64 limit = t.is_signed ? sign - !negative : (sign << 1) - 1;
    if (n > limit) throw AbiError("integer outside declared range");
    return {type, negative ? U64(0) - n : n};
}

CallFrame CallFrame::save(const Machine& s, AbiType returns) {
    info(returns);
    if (s.sp - stack_base > region_size || (s.sp & 15)) throw AbiError("invalid caller SP");
    if (s.fault != Fault::None || s.pc == exit_pc) throw AbiError("missing clean guest entry");
    CallFrame frame;
    frame.returns_ = returns;
    frame.caller_sp_ = s.sp;
    std::copy_n(s.x.begin() + 18, frame.preserved_.size(), frame.preserved_.begin());
    for (unsigned i = 0; i < 8; ++i) frame.saved_d_[i] = s.v[i + 8].lo;
    return frame;
}

CallFrame CallFrame::prepare_general(Machine& s, const General& args, AbiType returns) {
    auto frame = save(s, returns);
    frame.entry_sp_ = s.sp;
    std::copy(args.begin(), args.end(), s.x.begin());
    std::fill_n(s.v.begin(), 8, Vector128{});
    s.exclusive = {};
    s.x[30] = exit_pc;
    return frame;
}

CallFrame CallFrame::prepare(Machine& s, std::span<const AbiValue> args, AbiType returns) {
    if (args.size() > max_arguments) throw AbiError("too many ABI arguments");
    auto frame = save(s, returns);
    std::array<U64, 8> registers{};
    std::array<Vector128, 8> vectors{};
    // Initialize used words and ABI alignment gaps only.
    std::array<U64, max_arguments * 2> slots;
    std::size_t next = 0, nsrn = 0, used = 0;
    for (const auto arg : args) {
        const auto t = info(arg.type);
        const std::size_t words = t.bits == 128 ? 2 : 1;
        if (!t.bits || (words == 1 && arg.hi) || arg.lo != canonical(arg.lo, t))
            throw AbiError("invalid typed argument");
        if (arg.type == AbiType::Ptr && !mapped(s, arg.lo)) throw AbiError("unmapped guest pointer");
        if (is_float(arg.type)) {
            if (nsrn < vectors.size()) vectors[nsrn++].lo = arg.lo;
            else slots[used++] = arg.lo;
            continue;
        }
        if (arg.type == AbiType::U128) next += next & 1;
        if (next + words <= registers.size()) {
            registers[next++] = arg.lo;
            if (words == 2) registers[next++] = arg.hi;
        } else {
            // No splitting across X7 and the stack. Subsequent integers stay on the stack.
            next = registers.size();
            if (arg.type == AbiType::U128 && (used & 1)) slots[used++] = 0;
            slots[used++] = arg.lo;
            if (words == 2) slots[used++] = arg.hi;
        }
    }
    if (used & 1) slots[used++] = 0;
    const U64 bytes = used * sizeof(U64);
    if (s.sp - stack_base < bytes) throw AbiError("insufficient guest argument stack");
    frame.entry_sp_ = s.sp - bytes;
    s.sp = frame.entry_sp_;
    if (bytes) {
        auto area = s.write(s.sp, bytes);
        if (area.empty()) throw AbiError("invalid guest argument area");
        std::memcpy(area.data(), slots.data(), bytes);
    }
    std::copy(registers.begin(), registers.end(), s.x.begin());
    std::copy(vectors.begin(), vectors.end(), s.v.begin());
    s.exclusive = {};
    s.x[30] = exit_pc;
    return frame;
}

AbiValue CallFrame::result(const Machine& s) const {
    if (s.fault != Fault::None) throw AbiError(describe(s.fault));
    if (s.pc != exit_pc) throw AbiError("guest did not return");
    if (s.sp != entry_sp_) throw AbiError("callee changed SP");
    for (std::size_t i = 0; i < preserved_.size(); ++i) {
        if (preserved_[i] != s.x[18 + i])
            throw AbiError("callee changed X" + std::to_string(18 + i));
    }
    for (unsigned i = 0; i < 8; ++i)
        if (s.v[i + 8].lo != saved_d_[i]) throw AbiError("callee changed D" + std::to_string(i + 8));
    const auto t = info(returns_);
    if (is_float(returns_)) return {returns_, canonical(s.v[0].lo, t)};
    return {returns_, canonical(s.x[0], t), t.bits == 128 ? s.x[1] : 0};
}

AbiValue invoke(const Execution& code, Machine& state, std::span<const AbiValue> args, AbiType returns) {
    Machine work = state;
    const auto frame = CallFrame::prepare(work, args, returns);
    code.run(work);
    const auto result = frame.result(work);
    work.sp = state.sp;
    work.x[30] = state.x[30];
    state = std::move(work);
    return result;
}
} // namespace ob
