#include "heap.hpp"
#include "journal.hpp"
#include <algorithm>
#include <bit>
#include <cstring>

namespace ob {
std::size_t GuestHeap::find(U64 address) const noexcept {
    auto it = std::upper_bound(blocks_.begin(), blocks_.end(), address,
                               [](U64 a, const Block& b) { return a < b.base; });
    if (it == blocks_.begin()) return blocks_.size();
    --it;
    if (it->retired || address - it->base >= it->data.size()) return blocks_.size();
    return std::size_t(it - blocks_.begin());
}

std::size_t GuestHeap::size(U64 address) const noexcept {
    const auto index = find(address);
    return index < blocks_.size() && address == blocks_[index].base ? blocks_[index].data.size() : 0;
}

std::span<const Byte> GuestHeap::read(U64 address, std::size_t length, bool partial) const noexcept {
    const auto index = find(address);
    if (index == blocks_.size()) return {};
    const auto& block = blocks_[index];
    const auto offset = address - block.base;
    const auto available = block.data.size() - offset;
    if (!partial && length > available) return {};
    return std::span<const Byte>(block.data).subspan(offset, std::min(length, available));
}

std::span<Byte> GuestHeap::write(U64 address, std::size_t length, WriteJournal* journal) noexcept {
    const auto index = find(address);
    if (index == blocks_.size()) return {};
    auto& block = blocks_[index];
    const auto offset = address - block.base;
    if (length > block.data.size() - offset) return {};
    if (index < protected_ &&
        (!journal || !journal->save_heap(block.data, block.flags(), index, offset, length))) return {};
    return std::span<Byte>(block.data).subspan(offset, length);
}

U64 GuestHeap::create(U64 length, U64 alignment, std::size_t replace) noexcept {
    const bool replacing = replace < blocks_.size();
    const auto old = replacing ? blocks_[replace].data.size() : 0;
    if (!std::has_single_bit(alignment) || alignment > end - base) return 0;
    alignment = std::max<U64>(16, alignment);
    length = std::max<U64>(1, length);
    if ((!replacing && stats_.blocks == max_blocks) || length > limit - stats_.bytes + old) return 0;
    const auto address = (next_ + alignment - 1) & ~(alignment - 1);
    if (address >= end || length > end - address) return 0;
    try {
        const auto pages = (length + WriteJournal::page_bytes - 1) / WriteJournal::page_bytes;
        Block block{address, std::vector<Byte>(length), std::vector<Byte>(pages > 1 ? pages : 0)};
        if (replacing)
            std::memcpy(block.data.data(), blocks_[replace].data.data(), std::min(old, length));
        // Do not invalidate the old allocation until all fallible work succeeded.
        blocks_.push_back(std::move(block));
    } catch (const std::bad_alloc&) {
        return 0;
    }
    if (replacing) erase(replace);
    next_ = address + length + 16;
    ++stats_.blocks;
    ++stats_.allocations;
    stats_.bytes += length;
    stats_.peak = std::max(stats_.peak, stats_.bytes);
    return address;
}

U64 GuestHeap::allocate(U64 length, U64 alignment) noexcept {
    return create(length, alignment, blocks_.size());
}

U64 GuestHeap::resize(U64 address, U64 length) noexcept {
    if (!address) return allocate(length);
    const auto index = find(address);
    if (index == blocks_.size() || blocks_[index].base != address) return 0;
    if (!length) { erase(index); return 0; }
    if (length == blocks_[index].data.size()) return address;
    return create(length, 16, index);
}

void GuestHeap::erase(std::size_t index) noexcept {
    stats_.bytes -= blocks_[index].data.size();
    --stats_.blocks;
    ++stats_.frees;
    if (index < protected_) blocks_[index].retired = true;
    else blocks_.erase(blocks_.begin() + index);
}

bool GuestHeap::release(U64 address) noexcept {
    if (!address) return true;
    const auto index = find(address);
    if (index == blocks_.size() || blocks_[index].base != address) return false;
    erase(index);
    return true;
}

GuestHeap::Mark GuestHeap::begin() noexcept {
    protected_ = blocks_.size();
    return {next_, stats_};
}

void GuestHeap::finish(Mark before, bool committed) noexcept {
    if (!committed) {
        // Restore the original prefix without allocating during unwinding.
        blocks_.resize(protected_);
        if (stats_.frees != before.stats.frees)
            for (auto& block : blocks_) block.retired = false;
        next_ = before.next;
        stats_ = before.stats;
    } else if (stats_.blocks != blocks_.size()) {
        std::erase_if(blocks_, [](const Block& block) { return block.retired; });
    }
    protected_ = 0;
    if (blocks_.empty() && blocks_.capacity() > 64) std::vector<Block>{}.swap(blocks_);
}
} // namespace ob
