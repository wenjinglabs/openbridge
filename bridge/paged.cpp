#include "function.hpp"
#include <algorithm>
#include <cstring>

namespace ob {
// Large immutable ELF mappings share one bounded translation cache per graph.
// A view borrowed during execution pins its code until that dispatch returns.
struct Execution::Pages {
    struct Area {
        U64 start;
        std::shared_ptr<const std::vector<Byte>> text;
        bool padding(std::size_t offset) const {
            Word word;
            std::memcpy(&word, text->data() + offset, sizeof(word));
            return word == 0; // AArch64 UDF #0
        }
    };
    struct View {
        std::shared_ptr<const Program> program;
        std::shared_ptr<const NativeFunction> native;
        unsigned crossings{}; // hot edge at the upper end of this view
        std::size_t decoded() const { return program->code_.capacity() * sizeof(Program::Instruction); }
        std::size_t entries() const { return native ? native->entries_.capacity() * sizeof(Word) : 0; }
        std::size_t mapped() const { return native ? native->mapped_size() : 0; }
        std::size_t cost() const { return decoded() + entries() + mapped(); }
    };
    std::vector<Area> regions;
    std::mutex mutex;
    std::list<View> cache;
    unsigned block_limit = NativeFunction::max_block;
    std::size_t limit = cache_limit;
    PageStats stats;

    void remove(const View& view) {
        --stats.pages;
        stats.decoded_bytes -= view.decoded();
        if (view.native) {
            stats.code_bytes -= view.native->size();
            stats.mapped_bytes -= view.mapped();
            stats.entry_bytes -= view.entries();
            stats.blocks -= view.native->blocks_;
        }
    }

    void retain(const View& view) {
        if (view.cost() > limit) return; // run once without retaining this page
        while (stats.resident() > limit - view.cost()) {
            remove(cache.back());
            cache.pop_back();
            ++stats.evictions;
        }
        cache.push_front(view);
        ++stats.pages;
        stats.decoded_bytes += view.decoded();
        if (view.native) {
            stats.code_bytes += view.native->size();
            stats.mapped_bytes += view.mapped();
            stats.entry_bytes += view.entries();
            stats.blocks += view.native->blocks_;
        }
        stats.peak_bytes = std::max(stats.peak_bytes, stats.resident());
    }

    static std::shared_ptr<const Program> decode(const Area& area, U64 pc,
                                                  std::size_t offset, std::size_t length) {
        const auto start = area.start + offset;
        std::vector<Word> words(length / sizeof(Word));
        std::memcpy(words.data(), area.text->data() + offset, length);
        return std::shared_ptr<const Program>(
            new Program(words, start, area.start, area.text->size(), (pc - start) / 4));
    }

    // Merge only contiguous resident code in one RX mapping. Both original
    // translations remain valid for other threads already running in them.
    bool merge(const Area& area, U64 pc, U64 from, std::list<View>::iterator current) {
        auto other = cache.begin();
        if (current == other || from - area.start >= area.text->size() || !other->native ||
            !other->program->valid_pc(from)) return false;
        auto low = other, high = current;
        if (from > pc) std::swap(low, high);
        const U64 base = low->program->base_;
        const auto first = low->program->code_.size();
        if (base + first * 4 != high->program->base_) return false;
        const auto count = first + high->program->code_.size();
        constexpr unsigned threshold = 2048;
        if (count > max_program_words || low->crossings >= threshold || ++low->crossings < threshold)
            return false;
        View joined;
        joined.program = decode(area, pc, base - area.start, count * sizeof(Word));
        joined.native = std::make_shared<const NativeFunction>(joined.program, block_limit);
        if (joined.cost() > limit) return false;
        remove(*other);
        remove(*current);
        cache.erase(other);
        cache.erase(current);
        retain(joined);
        ++stats.merges;
        ++stats.compiles;
        return true;
    }

    View lookup(const Area& area, U64 pc, bool native, U64 from) {
        std::scoped_lock lock(mutex);
        const auto prior = std::find_if(cache.begin(), cache.end(), [pc](const View& v) {
            return v.program->valid_pc(pc);
        });
        if (prior != cache.end() && (!native || prior->native)) {
            ++stats.hits;
            if (native && from != exit_pc && merge(area, pc, from, prior)) return cache.front();
            cache.splice(cache.begin(), cache, prior);
            return cache.front();
        }
        View view;
        if (prior != cache.end()) {
            view.program = prior->program;
        } else {
            // Stop at UDF #0 on either side of the entry instead of emitting
            // thousands of traps for alignment gaps. Branches past the gap
            // re-enter the dispatcher, including those in the same page.
            static_assert((page_bytes & (page_bytes - 1)) == 0);
            const auto index = std::size_t(pc - area.start);
            const auto lower = index & ~(page_bytes - 1);
            const auto upper = std::min(lower + page_bytes, area.text->size());
            auto offset = index, end = index + 4;
            while (offset > lower && !area.padding(offset - 4)) offset -= 4;
            while (end < upper && !area.padding(end)) end += 4;
            view.program = decode(area, pc, offset, end - offset);
        }
        if (native) {
            view.native = std::make_shared<const NativeFunction>(view.program, block_limit);
            ++stats.compiles;
        }
        ++stats.misses;
        if (prior != cache.end()) {
            remove(*prior);
            cache.erase(prior);
        }
        retain(view);
        return view;
    }
};

void Execution::validate_range(U64 base, std::size_t length) const {
    if (image_id_) throw std::logic_error("linked program is immutable");
    if (compiled_) throw std::logic_error("already compiled");
    if (!length || (length & 3) || (base & 3) || base > ~U64(0) - length || exit_pc - base < length)
        throw DecodeError(0, "invalid guest text base");
    auto check = [&](U64 address, std::size_t bytes) {
        if (base - address < bytes || address - base < length)
            throw DecodeError(0, "overlapping executable regions");
    };
    for (const auto& p : programs_) check(p->base_, p->code_.size() * sizeof(Word));
    if (pages_) for (const auto& r : pages_->regions) check(r.start, r.text->size());
}

void Execution::add_image(const std::shared_ptr<const std::vector<Byte>>& text, U64 base) {
    validate_range(base, text->size());
    if (!pages_) pages_ = std::make_shared<Pages>();
    pages_->regions.push_back({base, text});
    pages_->stats.regions = pages_->regions.size();
    pages_->stats.limit_bytes = pages_->limit;
}

void Execution::add_paged(std::span<const Word> words, U64 base) {
    validate_range(base, words.size_bytes());
    auto bytes = std::make_shared<std::vector<Byte>>(words.size_bytes());
    std::memcpy(bytes->data(), words.data(), words.size_bytes());
    add_image(bytes, base);
}

void Execution::configure_pages(unsigned block_limit, std::size_t page_limit) {
    std::scoped_lock lock(pages_->mutex);
    pages_->cache.clear();
    pages_->block_limit = block_limit;
    pages_->limit = page_limit;
    pages_->stats = {};
    pages_->stats.regions = pages_->regions.size();
    pages_->stats.limit_bytes = page_limit;
}

Execution::PageStats Execution::page_stats() const {
    if (!pages_) return {};
    std::scoped_lock lock(pages_->mutex);
    return pages_->stats;
}

void Execution::resize_pages(std::size_t bytes, bool clear) {
    if (!pages_) return;
    std::scoped_lock lock(pages_->mutex);
    auto& s = pages_->stats;
    if (!clear && bytes == s.limit_bytes) return;
    pages_->limit = s.limit_bytes = bytes;
    while (!pages_->cache.empty() && (clear || s.resident() > bytes)) {
        pages_->remove(pages_->cache.back());
        pages_->cache.pop_back();
        ++s.evictions;
    }
    // Compare the high-water mark with the new retention policy only.
    s.peak_bytes = s.resident();
}

bool Execution::paged_pc(U64 pc) const {
    if (!pages_ || (pc & 3)) return false;
    return std::any_of(pages_->regions.begin(), pages_->regions.end(), [pc](const auto& area) {
        return pc - area.start < area.text->size();
    });
}

bool Execution::dispatch_page(Machine& state, bool native, U64 previous, const GuestServices* services) const {
    if (state.pc & 3) return false;
    for (const auto& area : pages_->regions) {
        if (state.pc - area.start >= area.text->size()) continue;
        if (!state.remaining) {
            state.fault = Fault::Budget;
            return true;
        }
        if (area.padding(std::size_t(state.pc - area.start))) {
            --state.remaining;
            state.fault = Fault::Undefined;
            state.address = state.pc;
            return true;
        }
        auto view = pages_->lookup(area, state.pc, native, previous);
        if (native) view.native->run_region(state, services);
        else view.program->interpret_region(state);
        return true;
    }
    return false;
}
} // namespace ob
