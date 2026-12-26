#pragma once
#include "call.hpp"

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

inline std::string encode_utf(std::u16string_view chars) {
    std::string bytes;
    bytes.reserve(chars.size());
    for (const unsigned value : chars) {
        if (value > 0 && value < 0x80) {
            bytes.push_back(char(value));
        } else {
            if (value >= 0x800) {
                bytes.push_back(char(0xe0 | (value >> 12)));
                bytes.push_back(char(0x80 | ((value >> 6) & 63)));
            } else {
                bytes.push_back(char(0xc0 | (value >> 6)));
            }
            bytes.push_back(char(0x80 | (value & 63)));
        }
    }
    return bytes;
}
} // namespace ob::art
