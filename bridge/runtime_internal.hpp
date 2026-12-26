#pragma once
#include "runtime.hpp"

namespace ob::runtime {
enum class Service : Byte {
    AtExit, Finalize, AtFork, StackCheck, Once,
    Allocate, ZeroAllocate, Resize, Free, UsableSize, Memalign, PosixMemalign, Error,
    AlignedAlloc, ResizeArray, Auxiliary,
    Property, PropertyFind, PropertyRead, PropertyCallback, PropertySerial, PropertyArea, ApiLevel,
    Snprintf, Vsnprintf, Sprintf, Vsprintf,
    LogWrite, LogPrint, LogVprint, LogBufferWrite, LogBufferPrint, Loggable, LoggableLength,
    Copy, CopyEnd, Move, Fill, Compare, Find, FindLast,
    Length, BoundedLength, StringCompare, BoundedCompare, Char, LastChar, CharOrEnd,
    StringCopy, StringCopyEnd, Append, BoundedAppend, Pad, PadEnd, Truncate, AppendTruncated
};
enum class Bounds : Byte { None, Object, Both };

inline void fail(Machine& s, Fault fault, U64 address) {
    s.fault = fault;
    s.address = address;
}

inline bool charge(Machine& s, U64 bytes) {
    if (bytes > s.remaining) {
        s.remaining = 0;
        s.fault = Fault::Budget;
        return false;
    }
    s.remaining -= bytes;
    return true;
}

bool imports(const Imports& mask, Service first, Service last) noexcept;
void property_service(Machine& s, Properties* properties, Service service);
struct PropertySnapshot {
    std::vector<Byte> bytes;
    U64 value_offset{};
    Word serial{};
};
PropertySnapshot property_snapshot(Machine& s, Properties* properties);

std::span<const Byte> read_cstring(Machine& s, U64 address, U64 limit = ~U64(0), U64 capacity = ~U64(0));
void format_service(Machine& s, Service service, Bounds bounds);
void log_service(Machine& s, Service service, bool native);
void memory_service(Machine& s, Service service, Bounds bounds);
constexpr U64 math_first = 128;
U64 resolve_math(std::string_view library, std::string_view name) noexcept;
void math_service(Machine& s, U64 index);
} // namespace ob::runtime
