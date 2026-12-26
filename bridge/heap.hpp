#pragma once
#include "block.hpp"

namespace ob {
using Byte = std::uint8_t;
class WriteJournal;

// Allocation addresses never alias a previously freed block in a live image.
// Only guest offsets cross the ABI. No host allocation metadata is guest-visible.
class GuestHeap {
public:
    static constexpr U64 base = 0x900000000000ULL, end = 0xa00000000000ULL;
    static constexpr std::size_t limit = 16 * 1024 * 1024, max_blocks = 4096;
    struct Stats {
        std::size_t bytes{}, peak{}, blocks{};
        U64 allocations{}, frees{};
        bool operator==(const Stats&) const = default;
    };

    Stats stats() const noexcept { return stats_; }
    U64 allocate(U64 length, U64 alignment = 16) noexcept;
    U64 resize(U64 address, U64 length) noexcept;
    bool release(U64 address) noexcept;
    std::size_t size(U64 address) const noexcept;
    std::span<const Byte> read(U64 address, std::size_t length, bool partial) const noexcept;
    std::span<Byte> write(U64 address, std::size_t length, WriteJournal* journal) noexcept;
    bool operator==(const GuestHeap&) const = default;

private:
    friend class WriteJournal;
    friend class NativeFunction;
    struct Block {
        U64 base;
        std::vector<Byte> data;
        // Most allocations need a single journal flag, stored inline.
        std::vector<Byte> marks;
        Byte first{};
        bool retired{};
        std::span<Byte> flags() noexcept {
            return marks.empty() ? std::span<Byte>(&first, 1) : std::span<Byte>(marks);
        }
        bool operator==(const Block&) const = default;
    };
    struct Mark {
        U64 next;
        Stats stats;
    };
    U64 next_ = base;
    Stats stats_{};
    std::vector<Block> blocks_;
    // The prefix remains index-stable until the transaction finishes.
    std::size_t protected_{};

    std::size_t find(U64 address) const noexcept;
    U64 create(U64 length, U64 alignment, std::size_t replace) noexcept;
    void erase(std::size_t index) noexcept;
    Mark begin() noexcept;
    void finish(Mark before, bool committed) noexcept;
};
} // namespace ob
