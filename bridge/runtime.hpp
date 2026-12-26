#pragma once
#include "function.hpp"
#include <string_view>

namespace ob::runtime {
constexpr U64 base = 0x1c000;
constexpr U64 slots = Imports{}.size();
static_assert(base >= GuestServices::base + GuestServices::size && base + slots * 4 <= data_base);
bool library(std::string_view name) noexcept;
// Private guest TCB slot used by __errno, independent of host libc.
constexpr U64 error_offset = 56;
// AArch64 Bionic uses TLS_SLOT_STACK_GUARD == 5. No host TCB is exposed.
constexpr U64 guard_offset = 5 * sizeof(U64);
static_assert(guard_offset + sizeof(U64) <= error_offset);
bool needs_stack_guard(const Imports& mask) noexcept;
bool needs_errno(const Imports& mask) noexcept;
// Zero indicates an unsupported version, library or symbol.
U64 resolve(std::string_view library, std::string_view version, std::string_view name) noexcept;
constexpr U64 slot(U64 address) { return (address - base) / 4; }
std::shared_ptr<Properties> make_properties(const Imports& mask, U64 image_id);
} // namespace ob::runtime
