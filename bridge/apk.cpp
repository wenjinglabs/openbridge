#include "apk.hpp"
#include <algorithm>
#include <array>
#include <cstring>
#ifdef __ANDROID__
#include <unistd.h>
#endif

namespace ob {
namespace {
namespace fs = std::filesystem;
using View = std::span<const Byte>;
constexpr std::string_view prefix = "lib/arm64-v8a/";
constexpr std::string_view suffix = "!/lib/arm64-v8a";
constexpr U64 max_directory = 16 * 1024 * 1024;
constexpr Word local_tag = 0x04034b50, central_tag = 0x02014b50, end_tag = 0x06054b50;

void require(bool ok, const char* detail) {
    if (!ok) throw ElfError(detail);
}

unsigned u16(View b, std::size_t offset) {
    if (offset > b.size() || b.size() - offset < 2) throw ElfError("truncated APK field");
    return b[offset] | (unsigned(b[offset + 1]) << 8);
}

Word u32(View b, std::size_t offset) {
    return u16(b, offset) | (Word(u16(b, offset + 2)) << 16);
}

// ZIP's CRC is an integrity check only. Android verifies APK signatures at install.
Word zip_crc(View data) {
    static constexpr auto table = [] {
        std::array<Word, 256> values{};
        for (Word i = 0; i < values.size(); ++i) {
            Word value = i;
            for (int bit = 0; bit < 8; ++bit)
                value = (value >> 1) ^ ((value & 1) ? 0xedb88320u : 0);
            values[i] = value;
        }
        return values;
    }();
    Word result = ~Word(0);
    for (Byte byte : data) result = (result >> 8) ^ table[Byte(byte ^ result)];
    return ~result;
}

U64 page_size() {
#ifdef __ANDROID__
    const auto bytes = sysconf(_SC_PAGESIZE);
    if (bytes <= 0) throw ElfError("cannot query APK page alignment");
    return U64(bytes);
#else
    return 4096;
#endif
}
} // namespace

std::optional<fs::path> Apk::archive_path(const fs::path& dir) {
    auto raw = dir.generic_string();
    while (raw.ends_with('/')) raw.pop_back();
    if (raw.find('!') == raw.npos) return std::nullopt;
    require(raw.ends_with(suffix) && raw.find('!') == raw.size() - suffix.size(),
            "invalid APK library directory");
    auto apk = fs::path(raw.substr(0, raw.size() - suffix.size()));
    require(apk.extension() == ".apk" && raw.find('\0') == raw.npos, "expected .apk archive");
    for (const auto& part : apk) require(part != "..", "invalid APK parent component");
    return apk;
}

bool valid_library_name(std::string_view name) noexcept {
    return name.starts_with("lib") && name.ends_with(".so") && name.size() <= 128 &&
           name.find("..") == name.npos &&
           name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._+-") == name.npos;
}

void Apk::read_at(U64 offset, std::span<Byte> bytes) {
    require(offset <= length_ && bytes.size() <= length_ - offset, "APK read outside archive");
    file_.seekg(static_cast<std::streamoff>(offset));
    if (!file_.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size())))
        throw ElfError("short APK read");
}

Apk::Apk(const fs::path& path) {
    std::error_code ec;
    require(!fs::is_symlink(path, ec) && fs::is_regular_file(path, ec), "APK file unavailable");
    file_.open(path, std::ios::binary | std::ios::ate);
    const auto end = file_.tellg();
    require(file_ && end >= 22 && U64(end) <= 0xffffffffu, "invalid ZIP32 length");
    length_ = U64(end);
    std::vector<Byte> tail(static_cast<std::size_t>(std::min<U64>(length_, 65535 + 22)));
    read_at(length_ - tail.size(), tail);
    std::size_t pos = tail.size() - 22;
    for (;;) {
        if (u32(tail, pos) == end_tag && pos + 22 + u16(tail, pos + 20) == tail.size()) break;
        if (!pos) throw ElfError("missing APK central directory");
        --pos;
    }
    const auto eocd = View(tail).subspan(pos);
    const unsigned count = u16(eocd, 10);
    require(!u32(eocd, 4) && u16(eocd, 8) == count && count && count != 65535,
            "unsupported multi-disk, empty or ZIP64 archive");
    const U64 size = u32(eocd, 12);
    directory_ = u32(eocd, 16);
    require(size <= max_directory && size >= U64(count) * 46 &&
            directory_ + size == length_ - eocd.size(), "invalid APK directory extent");
    std::vector<Byte> central(static_cast<std::size_t>(size));
    read_at(directory_, central);
    View rest(central);
    offsets_.reserve(count);
    for (unsigned i = 0; i < count; ++i) {
        require(rest.size() >= 46 && u32(rest, 0) == central_tag && !u16(rest, 34),
                "invalid APK central record");
        const unsigned names = u16(rest, 28), extra = u16(rest, 30), comment = u16(rest, 32);
        const unsigned record = 46 + names + extra + comment;
        require(names && record <= rest.size(), "truncated APK central record");
        const Word local = u32(rest, 42);
        require(U64(local) + 30 <= directory_, "invalid APK local offset");
        offsets_.push_back(local);
        const std::string_view path_name(reinterpret_cast<const char*>(rest.data() + 46), names);
        require(path_name.find('\0') == path_name.npos, "embedded NUL in ZIP file name");
        if (path_name.starts_with(prefix)) {
            const auto name = path_name.substr(prefix.size());
            if (valid_library_name(name)) {
                require(entries_.size() < 2048, "too many ARM64 entries in APK");
                Entry entry{local, u32(rest, 24), u32(rest, 16), u32(rest, 20), u16(rest, 8), u16(rest, 10)};
                require(entries_.emplace(std::string(name), entry).second, "duplicate ARM64 library in APK");
            }
        }
        rest = rest.subspan(record);
    }
    require(rest.empty(), "APK directory count mismatch");
    std::sort(offsets_.begin(), offsets_.end());
    require(std::adjacent_find(offsets_.begin(), offsets_.end()) == offsets_.end(), "duplicate ZIP local offset");
}

U64 Apk::locate(std::string_view name, const Entry& entry) {
    require(!entry.method && !(entry.flags & ~0x808u) && entry.size == entry.compressed,
            "APK library must be uncompressed and unencrypted");
    require(entry.size >= 64 && entry.size <= ElfImage::limit, "invalid APK library size");
    std::array<Byte, 30> header{};
    read_at(entry.local, header);
    const auto names = u16(header, 26);
    require(u32(header, 0) == local_tag && u16(header, 6) == entry.flags && u16(header, 8) == entry.method
            && names == prefix.size() + name.size(), "inconsistent APK local header");
    const bool descriptor = entry.flags & 8;
    const auto matches = [descriptor](Word a, Word b) { return a == b || (descriptor && !a); };
    require(matches(u32(header, 14), entry.crc) && matches(u32(header, 18), entry.size)
            && matches(u32(header, 22), entry.size), "inconsistent APK local dimensions");
    std::array<Byte, 128 + prefix.size()> bytes{};
    const U64 start = U64(entry.local) + header.size();
    read_at(start, std::span(bytes).first(names));
    const std::string_view local_name(reinterpret_cast<const char*>(bytes.data()), names);
    require(local_name.starts_with(prefix) && local_name.substr(prefix.size()) == name,
            "APK local name differs from directory");
    const U64 data = start + names + u16(header, 28);
    const auto next = std::upper_bound(offsets_.begin(), offsets_.end(), entry.local);
    const U64 limit = next == offsets_.end() ? directory_ : *next;
    require(data + entry.size <= limit, "overlapping APK library data");
    require(data % page_size() == 0, "APK library data is not page aligned");
    if (descriptor) {
        const U64 end = data + entry.size;
        require(end + 12 <= limit, "truncated APK data descriptor");
        std::array<Byte, 16> record{};
        const auto n = end + record.size() <= limit ? 16 : 12;
        read_at(end, std::span(record).first(n));
        const auto same = [&](unsigned off) {
            return u32(record, off) == entry.crc && u32(record, off + 4) == entry.size
                   && u32(record, off + 8) == entry.size;
        };
        require(same(0) || (n == 16 && u32(record, 0) == 0x08074b50 && same(4)),
                "invalid APK data descriptor");
    }
    return data;
}

bool Apk::supports(std::string_view name) {
    const auto it = entries_.find(name);
    if (it == entries_.end()) return false;
    std::array<Byte, 20> header{};
    read_at(locate(name, it->second), header);
    return !std::memcmp(header.data(), "\x7f" "ELF\x02\x01", 6) && u16(header, 16) == 3 &&
           u16(header, 18) == 183;
}

std::vector<Byte> Apk::read(std::string_view name) {
    const auto it = entries_.find(name);
    if (it == entries_.end()) throw ElfError("missing ARM64 library in APK: " + std::string(name));
    const auto& entry = it->second;
    const auto data = locate(name, entry);
    std::vector<Byte> bytes(entry.size);
    read_at(data, bytes);
    require(zip_crc(bytes) == entry.crc, "APK library CRC mismatch");
    return bytes;
}
} // namespace ob
