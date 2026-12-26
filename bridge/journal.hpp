#pragma once
#include "function.hpp"
#include <algorithm>

namespace ob {
// One journal per serialized process. Only guest writes to persistent mappings
// need undo records. Stack and call-scoped JNI loans are discarded on return.
class WriteJournal {
public:
    static constexpr std::size_t page_bytes = 4096;
    static constexpr std::size_t keep_bytes = 64 * 1024;
    struct Stats {
        U64 completed{}, rolled_back{}, backup_bytes{};
        std::size_t peak_bytes{}, retained_bytes{};
    };

    class Transaction {
    public:
        Transaction(WriteJournal& journal, Machine& state);
        Transaction(const Transaction&) = delete;
        Transaction& operator=(const Transaction&) = delete;
        ~Transaction();
        void commit() noexcept { committed_ = true; }
    private:
        WriteJournal& log_;
        Machine& state_;
        U64 tp_;
        bool committed_{};
    };

    // The persistent region layout changes on thread attach/detach.
    void invalidate() noexcept { first_.clear(); }
    void release() noexcept;
    void commit_read_only() noexcept { ++stats_.completed; }
    bool temporary(std::size_t index) const noexcept { return index >= regions_; }
    Stats stats() const noexcept {
        auto result = stats_;
        result.retained_bytes = backup_.capacity() + undo_.capacity() * sizeof(Page)
                              + first_.capacity() * sizeof(std::size_t) + saved_.capacity()
                              + finalizers_.capacity() * sizeof(Machine::Finalizer);
        return result;
    }
    bool save(const Region& region, std::size_t index, std::size_t offset, std::size_t length) noexcept;
private:
    friend class GuestHeap;
    GuestHeap::Mark heap_mark_{};
    struct Page {
        std::size_t region, offset, length;
        bool heap;
    };
    bool save_heap(std::span<const Byte> data, std::span<Byte> saved, std::size_t index,
                   std::size_t offset, std::size_t length) noexcept;
    bool record(std::span<const Byte> data, std::span<Byte> saved, std::size_t index,
                std::size_t offset, std::size_t length, bool heap) noexcept;
    std::vector<Page> undo_;
    std::vector<Byte> backup_;
    std::vector<Machine::Finalizer> finalizers_;
    std::vector<std::size_t> first_;
    std::vector<Byte> saved_;
    std::size_t regions_{}, used_{};
    Stats stats_{};
    void begin(Machine& state);
    void finish(Machine& state, bool committed) noexcept;
};
} // namespace ob
