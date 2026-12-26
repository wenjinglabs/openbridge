#pragma once
#include "call.hpp"
#include <type_traits>

namespace ob::art {
// JNI modified UTF-8 encodes UTF-16 *units*, including unpaired surrogates.
// The caller handles the trailing NUL in the guest's C string.
inline std::u16string decode_utf(std::string_view bytes) {
    std::u16string chars;
    chars.reserve(bytes.size());
    while (!bytes.empty()) {
        const auto ch = Byte(bytes.front());
        bytes.remove_prefix(1);
        if (ch > 0 && ch < 0x80) {
            chars.push_back(ch);
            continue;
        }
        if (ch < 0xc0 || ch >= 0xf0) throw AbiError("invalid modified UTF-8 lead byte");
        const unsigned count = ch < 0xe0 ? 1 : 2;
        unsigned value = ch & (count == 1 ? 31 : 15);
        for (unsigned i = 0; i < count; ++i) {
            if (bytes.empty() || (Byte(bytes.front()) & 0xc0) != 0x80)
                throw AbiError("invalid modified UTF-8 continuation");
            value = (value << 6) | (Byte(bytes.front()) & 63);
            bytes.remove_prefix(1);
        }
        if (count == 1 ? (value && value < 0x80) : value < 0x800)
            throw AbiError("overlong modified UTF-8 sequence");
        chars.push_back(char16_t(value));
    }
    return chars;
}

// JNI uses 1..3 bytes per UTF-16 unit, including two bytes for NUL.
// Keep this count independent of the host VM's surrogate handling.
template<class Unit>
inline std::size_t utf_bytes(std::span<const Unit> chars) {
    static_assert(sizeof(Unit) == 2 && std::is_unsigned_v<Unit>);
    std::size_t n = chars.size();
    for (const unsigned value : chars)
        n += (value - 1u >= 127u) + (value >= 0x800u);
    return n;
}

template<class Unit>
inline void write_utf(std::span<const Unit> chars, std::span<Byte> bytes) {
    // The caller supplies the exact size from utf_bytes, without a terminator.
    if (bytes.size() == chars.size()) {
        for (std::size_t i = 0; i < chars.size(); ++i) bytes[i] = Byte(chars[i]);
        return;
    }
    std::size_t i = 0;
    for (const unsigned value : chars) {
        if (value > 0 && value < 0x80) {
            bytes[i++] = Byte(value);
        } else {
            if (value >= 0x800) {
                bytes[i++] = Byte(0xe0 | (value >> 12));
                bytes[i++] = Byte(0x80 | ((value >> 6) & 63));
            } else {
                bytes[i++] = Byte(0xc0 | (value >> 6));
            }
            bytes[i++] = Byte(0x80 | (value & 63));
        }
    }
}

inline std::string encode_utf(std::u16string_view chars) {
    const auto units = std::span(chars);
    std::string bytes(utf_bytes(units), '\0');
    write_utf(units, {reinterpret_cast<Byte*>(bytes.data()), bytes.size()});
    return bytes;
}
} // namespace ob::art
