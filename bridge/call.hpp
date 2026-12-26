#pragma once
#include "function.hpp"
#include <bit>
#include <concepts>
#include <string_view>

namespace ob {
struct AbiError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

enum class AbiType { Void, I8, U8, I16, U16, I32, U32, I64, U64, Ptr, Pair64, U128, F32, F64 };

// Pair64 represents struct { uint64_t first, second; } with alignment 8.
// U128 uses the same little-endian words but requires 16-byte alignment.
struct AbiValue {
    AbiType type;
    U64 lo{}, hi{};
    template<std::integral T> requires (!std::same_as<T, bool> && sizeof(T) <= 8)
    static constexpr AbiValue integer(T v) {
        constexpr bool sign = std::signed_integral<T>;
        constexpr auto kind = sizeof(T) == 1 ? (sign ? AbiType::I8 : AbiType::U8) :
                              sizeof(T) == 2 ? (sign ? AbiType::I16 : AbiType::U16) :
                              sizeof(T) == 4 ? (sign ? AbiType::I32 : AbiType::U32) :
                                               (sign ? AbiType::I64 : AbiType::U64);
        return {kind, static_cast<U64>(v)};
    }
    static constexpr AbiValue floating(float v) { return {AbiType::F32, std::bit_cast<Word>(v)}; }
    static constexpr AbiValue floating(double v) { return {AbiType::F64, std::bit_cast<U64>(v)}; }
    bool operator==(const AbiValue&) const = default;
};

std::string_view type_name(AbiType type);
AbiType parse_type(std::string_view name);
AbiValue parse_argument(std::string_view text);

// The supplied machine must already contain an entry PC and mapped guest data.
// Preparing a frame never writes host pointers into the guest.
class CallFrame {
public:
    static constexpr std::size_t max_arguments = 256;
    // Already canonicalized integer arguments, padded with zeros through X7.
    using General = std::array<U64, 8>;
    static CallFrame prepare_general(Machine& state, const General& args, AbiType returns);
    static CallFrame prepare(Machine& state, std::span<const AbiValue> args, AbiType returns);
    AbiValue result(const Machine& state) const;
    U64 entry_sp() const { return entry_sp_; }
    U64 stack_bytes() const { return caller_sp_ - entry_sp_; }
private:
    CallFrame() = default;
    static CallFrame save(const Machine& state, AbiType returns);
    U64 caller_sp_{}, entry_sp_{};
    AbiType returns_{};
    std::array<U64, 12> preserved_{};
    std::array<U64, 8> saved_d_{};
};

// On success commit guest memory, registers and budget, reclaim the argument area,
// and restore the caller's LR. On failure the caller's state is unchanged.
AbiValue invoke(const Execution& code, Machine& state, std::span<const AbiValue> args, AbiType returns);
} // namespace ob
