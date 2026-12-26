#include "journal.hpp"
#include <cstring>

namespace ob {
WriteJournal::Transaction::Transaction(WriteJournal& journal, Machine& state)
    : log_(journal), state_(state), tp_(state.tp) {
    log_.begin(state);
}

WriteJournal::Transaction::~Transaction() {
    state_.tp = tp_;
    log_.finish(state_, committed_);
}

void WriteJournal::begin(Machine& state) {
    if (state.journal) throw std::logic_error("nested guest write transaction");
    regions_ = state.regions.size();
    if (first_.size() != regions_) {
        // Build metadata before mutating guest state. A page index is relative
        // to its own mapping, including an unaligned final partial page.
        std::vector<std::size_t> offsets;
        offsets.reserve(regions_);
        std::size_t pages = 0;
        for (const auto& region : state.regions) {
            offsets.push_back(pages);
            if (region.writable) pages += (region.bytes.size() + page_bytes - 1) / page_bytes;
        }
        saved_.assign(pages, 0);
        first_.swap(offsets);
    }
    finalizers_ = state.finalizers;
    heap_mark_ = state.heap.begin();
    state.journal = this;
}

bool WriteJournal::save(const Region& region, std::size_t index, std::size_t offset,
                        std::size_t length) noexcept {
    if (index >= regions_) return true; // JNI tables and borrowed buffers
    return record(region.bytes, std::span<Byte>(saved_).subspan(first_[index]), index, offset, length, false);
}

bool WriteJournal::save_heap(std::span<const Byte> data, std::span<Byte> saved, std::size_t index,
                             std::size_t offset, std::size_t length) noexcept {
    return record(data, saved, index, offset, length, true);
}

bool WriteJournal::record(std::span<const Byte> data, std::span<Byte> saved, std::size_t index,
                          std::size_t offset, std::size_t length, bool heap) noexcept {
    const auto end = offset + length;
    try {
        for (auto at = offset - offset % page_bytes; at < end; at += page_bytes) {
            const auto key = at / page_bytes;
            if (saved[key]) continue;
            const auto bytes = std::min(page_bytes, data.size() - at);
            if (backup_.size() < used_ + bytes) backup_.resize(used_ + bytes);
            undo_.push_back({index, at, bytes, heap});
            std::memcpy(backup_.data() + used_, data.data() + at, bytes);
            saved[key] = 1;
            used_ += bytes;
        }
        return true;
    } catch (const std::exception&) {
        // Machine::write is noexcept and has not returned a writable span.
        // The caller observes a failed write and earlier pages can roll back.
        return false;
    }
}

void WriteJournal::finish(Machine& state, bool committed) noexcept {
    state.journal = nullptr;
    std::size_t pos = 0;
    for (const auto& page : undo_) {
        auto& data = page.heap ? state.heap.blocks_[page.region].data : state.regions[page.region].bytes;
        auto flags = page.heap ? state.heap.blocks_[page.region].flags()
                               : std::span<Byte>(saved_).subspan(first_[page.region]);
        if (!committed) std::memcpy(data.data() + page.offset, backup_.data() + pos, page.length);
        flags[page.offset / page_bytes] = 0;
        pos += page.length;
    }
    state.heap.finish(heap_mark_, committed);
    if (!committed) state.finalizers.swap(finalizers_);
    finalizers_.clear();
    while (state.regions.size() > regions_) state.regions.pop_back();
    if (state.stack_floor < region_size)
        std::memset(state.stack.data() + state.stack_floor, 0, region_size - state.stack_floor);
    state.stack_floor = region_size;
    // The next input buffer overwrites its entire visible range.
    state.data_size = 0;
    state.sp = stack_base + region_size;
    state.pc = text_base;
    state.fault = Fault::None;
    state.address = 0;
    state.exclusive = {};
    state.nzcv = 0;
    state.fpsr = 0;
    state.x.fill(0);
    state.x[30] = exit_pc;
    state.v.fill({});
    if (committed) ++stats_.completed;
    else ++stats_.rolled_back;
    stats_.backup_bytes += used_;
    stats_.peak_bytes = std::max(stats_.peak_bytes, used_);
    used_ = 0;
    undo_.clear();
    if (backup_.capacity() > keep_bytes) {
        std::vector<Byte>().swap(backup_);
        std::vector<Page>().swap(undo_);
    }
}

void WriteJournal::release() noexcept {
    const auto report = stats_;
    *this = WriteJournal{};
    stats_ = report;
}
} // namespace ob
