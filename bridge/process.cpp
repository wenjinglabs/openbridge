#include "process.hpp"
#include "art_profile.hpp"
#include <algorithm>
#include <atomic>

namespace ob {
namespace {
std::atomic<U64> ids{1};

U64 new_id() {
    const auto id = ids.fetch_add(1, std::memory_order_relaxed);
    if (!id || id >= (U64(1) << 28)) throw ElfError("guest thread id space exhausted");
    return id;
}

void prepare_buffer(Machine& state, std::span<Byte> buffer, U64 budget) {
    if (buffer.size() > region_size) throw AbiError("guest call buffer too large");
    state.data_size = buffer.size();
    std::copy(buffer.begin(), buffer.end(), state.data.begin());
    state.remaining = budget;
}
} // namespace

GuestProcess::GuestProcess(const std::filesystem::path& library, const std::filesystem::path& directory,
                           bool verify, U64 startup_budget, Checkpoint checkpoint)
    : main_(new_id()), verify_(verify), checkpoint_(checkpoint) {
    image_.load(library, directory);
    code_ = image_.decode();
#ifdef OB_DISABLE_JIT_LEAVES
    code_.compile();
#else
    code_.compile(NativeFunction::max_block, Execution::cache_limit, !verify && checkpoint == Checkpoint::Journal);
#endif
    memory_.remaining = startup_budget;
    image_.begin(memory_, code_);
    steps_ = startup_budget - memory_.remaining;
    threads_.emplace(main_, ThreadState{memory_.tp, memory_.fpsr});
}

GuestProcess::ThreadState& GuestProcess::thread_state(Thread thread) {
    const auto found = threads_.find(thread);
    if (found == threads_.end()) throw ElfError("unknown or detached guest thread");
    return found->second;
}

GuestProcess::Thread GuestProcess::attach() {
    std::scoped_lock guard(lock_);
    if (depth_) throw ElfError("cannot attach a thread during a guest callback");
    if (!memory_.image_id) throw ElfError("process is closed");
    if (threads_.size() >= max_threads) throw ElfError("guest thread limit reached");
    const auto id = new_id();
    // Keep detached TLS addresses invalid even when another thread replaces it.
    const auto tp = 0x10000000 + id * LinkedImage::thread_base;
    auto blocks = image_.make_tls(tp);
    memory_.regions.reserve(memory_.regions.size() + blocks.size());
    threads_.emplace(id, ThreadState{tp});
    for (auto& block : blocks) memory_.regions.push_back(std::move(block));
    journal_.invalidate();
    publish();
    return id;
}

void GuestProcess::detach(Thread thread) {
    std::scoped_lock guard(lock_);
    if (depth_) throw ElfError("cannot detach a thread during a guest callback");
    const U64 tp = thread_state(thread).tp;
    if (thread == main_) throw ElfError("close the process to release its main thread");
    std::erase_if(memory_.regions, [tp](const Region& region) {
        return region.is_tls && region.base - tp < LinkedImage::thread_base;
    });
    threads_.erase(thread);
    journal_.invalidate();
    publish();
}

GuestProcess::Result GuestProcess::call(Thread thread, std::string_view name, std::span<const AbiValue> args,
                                        AbiType returns, std::span<Byte> buffer, U64 budget,
                                        GuestServices* services) {
    const auto& exports = image_.root().exports();
    const auto found = exports.find(name);
    if (found == exports.end()) throw ElfError("exported function not found");
    return call_at(thread, found->second.address, args, returns, buffer, budget, services);
}

bool GuestProcess::executable(U64 address) const noexcept {
    if (address & 3) return false;
    for (const auto& module : image_.modules())
        if (address - module.text_address() < module.text_bytes()) return true;
    return false;
}

GuestProcess::IntegerEntry GuestProcess::integer_entry(U64 address, unsigned inputs, unsigned wide, U64 budget) const {
    // The eager text and the associated RX mappings are immutable. Binding
    // already holds the registry lock, so never acquire the process lock here.
    IntegerEntry entry;
    for (const auto& fn : code_.native_) {
        auto code = fn->leaf(address, inputs, wide);
        if (code && code.steps() <= budget) {
            entry.owner = main_;
            entry.code = code;
            break;
        }
    }
    return entry;
}

bool GuestProcess::try_integer(Thread thread, const IntegerEntry& entry, const U64 (&args)[6], U64& value) {
    std::scoped_lock guard(lock_);
    if (depth_ || entry.owner != main_ || !entry.code) return false;
    thread_state(thread); // also rejects detached threads and closed processes
    value = entry.code.run(args);
    ++calls_;
    steps_ += entry.code.steps();
    journal_.commit_read_only();
    publish();
    return true;
}

GuestProcess::Result GuestProcess::call_at(Thread thread, U64 address, std::span<const AbiValue> args,
                                           AbiType returns, std::span<Byte> buffer, U64 budget,
                                           GuestServices* services) {
    return invoke_at(thread, address, {args, nullptr}, returns, buffer, budget, services);
}

GuestProcess::Result GuestProcess::call_general(Thread thread, U64 address, const CallFrame::General& args,
                                                AbiType returns, U64 budget, GuestServices* services) {
    return invoke_at(thread, address, {{}, &args}, returns, {}, budget, services);
}

GuestProcess::Result GuestProcess::invoke_at(Thread thread, U64 address, Inputs args,
                                             AbiType returns, std::span<Byte> buffer, U64 budget,
                                             GuestServices* services) {
    std::scoped_lock guard(lock_);
    auto& context = thread_state(thread);
    const auto tp = context.tp;
    if (!executable(address)) throw ElfError("entry outside aligned guest text");
    if (depth_ >= max_depth) throw AbiError("guest callback nesting limit");
    struct CallDepth {
        GuestProcess& owner;
        ~CallDepth() { if (!--owner.depth_) owner.publish(); }
    } active{*this};
    ++depth_;
    if (command_ && depth_ == 1) apply_cache_command();
    if (depth_ > 1) {
        if (tp != memory_.tp || !memory_.journal || memory_.fault != Fault::None ||
            !buffer.empty() || (services && !services->uses_checked_writes()))
            throw AbiError("nested call requires the active thread and checked guest memory");
        return nested(address, args, returns, budget, services);
    }
    if (verify_ || checkpoint_ == Checkpoint::FullCopy || (services && !services->uses_checked_writes()))
        return staged(context, address, args, returns, buffer, budget, services);
    WriteJournal::Transaction transaction(journal_, memory_);
    memory_.tp = tp;
    memory_.fpsr = context.fpsr;
    memory_.pc = address;
    prepare_buffer(memory_, buffer, budget);
    if (services) services->prepare(memory_);
    const auto frame = args.prepare(memory_, returns);
    OB_SAMPLE_POINT(Frame);
    code_.run(memory_, services);
    OB_SAMPLE_POINT(Execution);
    const Result result{frame.result(memory_), budget - memory_.remaining};
    if (services) services->finish(result.value.lo);
    std::copy_n(memory_.data.begin(), buffer.size(), buffer.begin());
    transaction.commit();
    context.fpsr = memory_.fpsr;
    ++calls_;
    steps_ += result.steps;
    return result;
}

GuestProcess::Result GuestProcess::nested(U64 address, Inputs args,
                                          AbiType returns, U64 budget, GuestServices* services) {
    // No second heap snapshot. A nested call grows the same guest stack and
    // sees its caller's uncommitted globals, TLS and heap. Only the registers
    // and temporary service mappings belong to the inner invocation.
    auto& s = memory_;
    const U64 allowance = std::min(s.remaining, budget);
    struct Suspended {
        Machine& s;
        U64 reserved;
        Registers x = s.x;
        std::array<Vector128, 32> v = s.v;
        U64 pc = s.pc, sp = s.sp, tp = s.tp, address = s.address;
        Word nzcv = s.nzcv;
        std::size_t regions = s.regions.size();
        bool returned = false;
        ~Suspended() {
            s.x = x;
            s.v = v;
            s.pc = pc;
            s.sp = sp;
            s.tp = tp;
            s.address = address;
            s.nzcv = nzcv;
            s.exclusive = {};
            s.remaining += reserved;
            while (s.regions.size() > regions) s.regions.pop_back();
            // Even if Java catches the exception, no failed nested guest
            // transaction may leak writes through a successful outer return.
            if (!returned) s.fault = Fault::Runtime;
        }
    } parent{s, s.remaining - allowance};
    s.remaining = allowance;
    s.pc = address;
    if (services) services->prepare(s);
    const auto frame = args.prepare(s, returns);
    code_.run(s, services);
    const Result result{frame.result(s), allowance - s.remaining};
    if (services) services->finish(result.value.lo);
    parent.returned = true;
    return result;
}

GuestProcess::Result GuestProcess::staged(ThreadState& context, U64 address, Inputs args,
                                          AbiType returns, std::span<Byte> buffer, U64 budget,
                                          GuestServices* services) {
    Machine work;
    work.tp = context.tp;
    work.fpsr = context.fpsr;
    work.image_id = memory_.image_id;
    work.pc = address;
    prepare_buffer(work, buffer, budget);
    work.regions = memory_.regions;
    work.finalizers = memory_.finalizers;
    work.heap = memory_.heap;
    if (services) {
        if (verify_) throw AbiError("external services require single execution");
        services->prepare(work);
    }
    const auto frame = args.prepare(work, returns);
    if (verify_) {
        Machine expected = work;
        code_.interpret(expected);
        code_.run(work);
        if (expected != work) throw std::runtime_error("process interpreter and JIT disagree");
    } else {
        code_.run(work, services);
    }
    const Result result{frame.result(work), budget - work.remaining};
    if (services) services->finish(result.value.lo);
    if (services) work.regions.resize(memory_.regions.size());
    // A failed call commits neither the output buffer nor shared/TLS writes.
    context.fpsr = work.fpsr;
    memory_.regions.swap(work.regions);
    memory_.finalizers.swap(work.finalizers);
    memory_.heap = std::move(work.heap);
    journal_.invalidate();
    std::copy_n(work.data.begin(), buffer.size(), buffer.begin());
    ++calls_;
    steps_ += result.steps;
    return result;
}

std::vector<Byte> GuestProcess::read_tls(Thread thread, std::size_t module, std::string_view name) {
    std::scoped_lock guard(lock_);
    auto bytes = image_.tls_at(memory_, thread_state(thread).tp, module, name);
    return {bytes.begin(), bytes.end()};
}

void GuestProcess::write_tls(Thread thread, std::size_t module, std::string_view name,
                             std::span<const Byte> bytes) {
    std::scoped_lock guard(lock_);
    if (depth_) throw ElfError("cannot replace TLS during a guest callback");
    auto dst = image_.tls_at(memory_, thread_state(thread).tp, module, name);
    if (dst.size() != bytes.size()) throw ElfError("TLS write size mismatch");
    std::copy(bytes.begin(), bytes.end(), dst.begin());
}

void GuestProcess::observe(Counters* counters, PageCounters* paging, const std::atomic<U64>* command) {
    std::scoped_lock guard(lock_);
    if (depth_) throw ElfError("cannot replace observer during a guest callback");
    counters_ = counters;
    paging_ = counters && code_.paged() ? paging : nullptr;
    command_ = paging_ ? command : nullptr;
    applied_ = 0;
    publish();
}

void GuestProcess::apply_cache_command() {
    // One aligned request + its complement. Ignore incomplete writes, the
    // initial zero word and the last applied command. Never read the report
    // back as configuration or act in the middle of a nested JNI call.
    const U64 raw = command_->load(std::memory_order_acquire);
    const Word value = Word(raw);
    if (value == applied_ || Word(raw >> 32) != ~value || !(value & 0x7fff0000)) return;
    const auto kib = value & 0xffff;
    const auto limit = kib == 0xffff ? code_.page_stats().limit_bytes : std::size_t(kib) * 1024;
    code_.resize_pages(limit, (value >> 31) != 0);
    applied_ = value;
}

void GuestProcess::publish() noexcept {
    if (!counters_) return;
    // A forward copy sees the commit marker first and the start marker last.
    // Both must match. Only the host's own generation is ever used as input.
    auto& d = *counters_;
    const auto next = ++generation_;
    d.writing.store(next, std::memory_order_relaxed);
    if (paging_) paging_->writing.store(next, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    d.calls = calls_;
    d.steps = steps_;
    d.threads = threads_.size();
    d.heap = memory_.heap.stats();
    d.journal = journal_.stats();
    if (paging_) {
        paging_->stats = code_.page_stats();
        paging_->applied = applied_;
    }
    d.committed.store(next, std::memory_order_release);
}

GuestProcess::Stats GuestProcess::stats() const {
    std::scoped_lock guard(lock_);
    Stats stats;
    stats.threads = threads_.size();
    stats.calls = calls_;
    stats.steps = steps_;
    stats.journal = journal_.stats();
    stats.heap = memory_.heap.stats();
    stats.code_bytes = code_.mapped_size();
    stats.generated_bytes = code_.size();
    stats.decoded_bytes = code_.decoded_bytes();
    stats.entry_bytes = code_.entry_bytes();
    stats.jit_blocks = code_.block_count();
    stats.paging = code_.page_stats();
    for (const auto& region : memory_.regions) {
        if (region.is_tls) stats.tls_bytes += region.view().size();
        else if (region.writable) stats.shared_data_bytes += region.view().size();
        else stats.immutable_bytes += region.view().size();
    }
    return stats;
}

LinkedImage::CloseResult GuestProcess::close(std::span<Byte> buffer, U64 budget) {
    std::scoped_lock guard(lock_);
    if (depth_) throw ElfError("cannot close an active guest process");
    if (!memory_.image_id) return {};
    prepare_buffer(memory_, buffer, budget);
    memory_.fpsr = thread_state(main_).fpsr;
    auto result = image_.close(memory_, code_);
    std::copy_n(memory_.data.begin(), buffer.size(), buffer.begin());
    threads_.clear();
    journal_.release();
    steps_ += result.steps;
    publish();
    return result;
}
} // namespace ob
