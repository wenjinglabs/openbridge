#include "runtime_internal.hpp"
#include <algorithm>
#include <cstring>

namespace ob::runtime {
// The caller checks s.fault before consuming a result. A search stops at the
// first relevant byte, a supplied limit, or a guest mapping boundary. Neither
// host strlen nor a guest-controlled length may read past that window.
std::span<const Byte> read_cstring(Machine& s, U64 address, U64 limit, U64 capacity) {
    const U64 n = std::min({limit, capacity, s.remaining});
    const auto bytes = s.read_window(address, n);
    const auto end = std::find(bytes.begin(), bytes.end(), Byte(0));
    const auto length = U64(end - bytes.begin());
    charge(s, length + (end != bytes.end()));
    if (end != bytes.end() || length == limit) return bytes.first(length);
    if (length == capacity) fail(s, Fault::Fortify, address);
    else if (!s.remaining) fail(s, Fault::Budget, 0);
    else fail(s, Fault::Read, address + length);
    return {};
}

namespace {
constexpr U64 unlimited = ~U64(0);

bool fits(Machine& s, U64 address, U64 length, U64 capacity) {
    if (length <= capacity) return true;
    fail(s, Fault::Fortify, address);
    return false;
}

void compare_strings(Machine& s, U64 limit) {
    const U64 a = s.x[0], b = s.x[1];
    const auto window = std::min(limit, s.remaining);
    const auto left = s.read_window(a, window);
    const auto right = s.read_window(b, window);
    const auto count = std::min(left.size(), right.size());
    for (std::size_t i = 0; i < count; ++i) {
        if (!left[i] || left[i] != right[i]) {
            charge(s, i + 1);
            s.x[0] = Word(left[i] - right[i]);
            return;
        }
    }
    charge(s, count);
    if (count == limit) s.x[0] = 0;
    else if (!s.remaining) fail(s, Fault::Budget, 0);
    else fail(s, Fault::Read, (count == left.size() ? a : b) + count);
}

void find_character(Machine& s, Service op, U64 capacity) {
    const U64 address = s.x[0];
    const Byte value = Byte(s.x[1]);
    const auto bytes = s.read_window(address, std::min(capacity, s.remaining));
    U64 found = 0;
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        if (bytes[i] == value) found = address + i;
        if (!bytes[i] || (found && op != Service::LastChar)) {
            charge(s, i + 1);
            s.x[0] = found || op != Service::CharOrEnd ? found : address + i;
            return;
        }
    }
    charge(s, bytes.size());
    if (bytes.size() == capacity) fail(s, Fault::Fortify, address);
    else if (!s.remaining) fail(s, Fault::Budget, 0);
    else fail(s, Fault::Read, address + bytes.size());
}

void copy_string(Machine& s, Service op, Bounds bounds) {
    const U64 dst = s.x[0], src = s.x[1], count = s.x[2];
    const bool pad = op == Service::Pad || op == Service::PadEnd;
    const bool truncate = op == Service::Truncate || op == Service::AppendTruncated;
    const bool append = op == Service::Append || op == Service::BoundedAppend || op == Service::AppendTruncated;
    const bool sized = pad || truncate || op == Service::BoundedAppend;
    const U64 capacity = bounds == Bounds::None ? unlimited : s.x[sized ? 3 : 2];
    if ((pad || truncate) && !fits(s, dst, count, capacity)) return;

    U64 prefix = 0;
    if (append) {
        prefix = read_cstring(s, dst, truncate ? count : unlimited, capacity).size();
        if (s.fault != Fault::None) return;
    }
    const U64 source_limit = pad || op == Service::BoundedAppend ? count : unlimited;
    const auto input = read_cstring(s, src, source_limit, bounds == Bounds::Both ? s.x[4] : unlimited);
    if (s.fault != Fault::None) return;
    U64 copied = input.size(), output = pad ? count : copied + 1;
    if (truncate) {
        s.x[0] = prefix + copied; // strlcpy/strlcat return the full attempted length.
        if (prefix == count) return;
        output = std::min(output, count - prefix);
        copied = output - 1;
    }
    if (!fits(s, dst, prefix + output, capacity) || !charge(s, output)) return;
    if (!output) return;
    auto dest = s.write(dst + prefix, output);
    if (dest.empty()) return fail(s, Fault::Write, dst + prefix);
    if (copied) std::memmove(dest.data(), input.data(), copied);
    if (output > copied) std::memset(dest.data() + copied, 0, output - copied);
    if (op == Service::StringCopyEnd || op == Service::PadEnd) s.x[0] = dst + copied;
}

void bytes(Machine& s, Service op, Bounds bounds) {
    const U64 first = s.x[0], second = s.x[1], count = s.x[2];
    if (bounds != Bounds::None && !fits(s, first, count, s.x[3])) return;
    const bool find = op == Service::Find || op == Service::FindLast;
    if (!count) {
        if (op == Service::Compare || find) s.x[0] = 0;
        return;
    }
    if (!charge(s, count)) return;
    if (find || op == Service::Compare) {
        const auto left = s.read(first, count);
        if (left.empty()) return fail(s, Fault::Read, first);
        if (op == Service::Find) {
            const auto it = std::find(left.begin(), left.end(), Byte(second));
            s.x[0] = it == left.end() ? 0 : first + (it - left.begin());
        } else if (op == Service::FindLast) {
            const auto it = std::find(left.rbegin(), left.rend(), Byte(second));
            s.x[0] = it == left.rend() ? 0 : first + count - 1 - (it - left.rbegin());
        } else {
            const auto right = s.read(second, count);
            if (right.empty()) return fail(s, Fault::Read, second);
            const auto mismatch = std::mismatch(left.begin(), left.end(), right.begin());
            s.x[0] = mismatch.first == left.end() ? 0 : Word(*mismatch.first - *mismatch.second);
        }
        return;
    }
    auto dest = s.write(first, count);
    if (dest.empty()) return fail(s, Fault::Write, first);
    if (op == Service::Fill) {
        std::memset(dest.data(), Byte(second), count);
    } else {
        const auto src = s.read(second, count);
        if (src.empty()) return fail(s, Fault::Read, second);
        if (op != Service::Move && first != second && (first - second < count || second - first < count))
            return fail(s, Fault::Runtime, first);
        std::memmove(dest.data(), src.data(), count);
        if (op == Service::CopyEnd) s.x[0] = first + count;
    }
}
} // namespace

void memory_service(Machine& s, Service op, Bounds bounds) {
    switch (op) {
        case Service::Length: case Service::BoundedLength: {
            const auto str = read_cstring(s, s.x[0], op == Service::BoundedLength ? s.x[1] : unlimited,
                                  bounds == Bounds::None ? unlimited : s.x[1]);
            if (s.fault == Fault::None) s.x[0] = str.size();
            return;
        }
        case Service::StringCompare: case Service::BoundedCompare:
            return compare_strings(s, op == Service::BoundedCompare ? s.x[2] : unlimited);
        case Service::Char: case Service::LastChar: case Service::CharOrEnd:
            return find_character(s, op, bounds == Bounds::None ? unlimited : s.x[2]);
        case Service::StringCopy: case Service::StringCopyEnd: case Service::Append: case Service::BoundedAppend:
        case Service::Pad: case Service::PadEnd: case Service::Truncate: case Service::AppendTruncated:
            return copy_string(s, op, bounds);
        case Service::Copy: case Service::Move: case Service::CopyEnd: case Service::Fill:
        case Service::Find: case Service::FindLast: case Service::Compare:
            return bytes(s, op, bounds);
        default:
            return fail(s, Fault::Runtime, s.pc);
    }
}
} // namespace ob::runtime
