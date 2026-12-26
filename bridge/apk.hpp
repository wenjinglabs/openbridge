#pragma once
#include "elf.hpp"
#include <fstream>
#include <optional>

namespace ob {
bool valid_library_name(std::string_view name) noexcept;
// Read only stored, aligned ARM64 DSOs. Never materialize paths from ZIP names.
// One open stream backs an entire dependency graph.
class Apk {
public:
    explicit Apk(const std::filesystem::path& archive);
    static std::optional<std::filesystem::path> archive_path(const std::filesystem::path& library_dir);
    bool supports(std::string_view name);
    std::vector<Byte> read(std::string_view name);
private:
    struct Entry {
        Word local, size, crc, compressed;
        unsigned flags, method;
    };
    std::ifstream file_;
    U64 length_{}, directory_{};
    std::vector<Word> offsets_;
    std::map<std::string, Entry, std::less<>> entries_;
    void read_at(U64 offset, std::span<Byte> bytes);
    U64 locate(std::string_view name, const Entry& entry);
};
} // namespace ob
