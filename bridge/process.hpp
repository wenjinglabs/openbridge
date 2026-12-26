#pragma once
#include "call.hpp"
#include "elf.hpp"
#include "journal.hpp"
#include <atomic>

namespace ob {
// One loaded dependency graph. Top-level calls are serialized. A synchronous
// Java callback can reenter the same logical thread and its active journal.
// A handle identifies a logical guest thread, independent of the calling host thread.
class GuestProcess {
public:
    using Thread = U64;
    enum class Checkpoint { Journal, FullCopy };
    static constexpr std::size_t max_threads = 32;
    static constexpr unsigned max_depth = 16;
    struct Result { AbiValue value; U64 steps; };
    struct Stats {
        std::size_t threads{}, immutable_bytes{}, shared_data_bytes{}, tls_bytes{}, code_bytes{};
        std::size_t generated_bytes{}, decoded_bytes{}, entry_bytes{}, jit_blocks{};
        U64 calls{}, steps{};
        WriteJournal::Stats journal;
        GuestHeap::Stats heap;
        Execution::PageStats paging;
    };
    // Optional output in embedder-owned storage. One serialized writer,
    // sampled after each outer call (including rollback) or thread change.
    // For bytewise snapshots outside the process. In-process readers use stats().
    struct alignas(64) Counters {
        std::atomic<U64> committed{};
        U64 calls{}, steps{}, threads{};
        GuestHeap::Stats heap;
        WriteJournal::Stats journal;
        U64 reserved{};
        std::atomic<U64> writing{};
    };
    struct alignas(64) PageCounters {
        Execution::PageStats stats;
        U64 applied{};
        std::atomic<U64> writing{};
    };
    explicit GuestProcess(const std::filesystem::path& library,
                          const std::filesystem::path& directory = {},
                          bool verify = true, U64 startup_budget = 100000,
                          Checkpoint checkpoint = Checkpoint::Journal);
    const LinkedImage& image() const { return image_; }
    Thread main_thread() const { return main_; }
    Thread attach();
    void detach(Thread thread);
    Result call(Thread thread, std::string_view name, std::span<const AbiValue> args, AbiType returns,
                std::span<Byte> buffer = {}, U64 budget = 100000, GuestServices* services = nullptr);
    // RegisterNatives can name a static function with no dynamic symbol.
    bool executable(U64 address) const noexcept;
    struct IntegerEntry {
        friend class GuestProcess;
        explicit operator bool() const { return bool(code); }
    private:
        Thread owner{};
        NativeFunction::Leaf code;
    };
    IntegerEntry integer_entry(U64 address, unsigned inputs, unsigned wide, U64 budget) const;
    bool try_integer(Thread thread, const IntegerEntry& entry, const U64 (&arguments)[6], U64& value);
    Result call_general(Thread thread, U64 address, const CallFrame::General& args, AbiType returns,
                        U64 budget, GuestServices* services);
    Result call_at(Thread thread, U64 address, std::span<const AbiValue> args, AbiType returns,
                   std::span<Byte> buffer = {}, U64 budget = 100000, GuestServices* services = nullptr);
    std::vector<Byte> read_tls(Thread thread, std::size_t module, std::string_view name);
    void write_tls(Thread thread, std::size_t module, std::string_view name, std::span<const Byte> bytes);
    Stats stats() const;
    void observe(Counters* counters, PageCounters* paging = nullptr,
                 const std::atomic<U64>* command = nullptr);
    LinkedImage::CloseResult close(std::span<Byte> buffer = {}, U64 budget = 100000);
private:
    void publish() noexcept;
    Counters* counters_{};
    PageCounters* paging_{};
    const std::atomic<U64>* command_{};
    Word applied_{};
    void apply_cache_command();
    U64 generation_{};
    struct ThreadState { U64 tp; Word fpsr{}; };
    ThreadState& thread_state(Thread thread);
    struct Inputs {
        std::span<const AbiValue> typed;
        const CallFrame::General* general;
        CallFrame prepare(Machine& state, AbiType returns) const {
            return general ? CallFrame::prepare_general(state, *general, returns)
                           : CallFrame::prepare(state, typed, returns);
        }
    };
    Result invoke_at(Thread thread, U64 address, Inputs args, AbiType returns,
                     std::span<Byte> buffer, U64 budget, GuestServices* services);
    Result staged(ThreadState& context, U64 address, Inputs args, AbiType returns,
                  std::span<Byte> buffer, U64 budget, GuestServices* services);
    Result nested(U64 address, Inputs args, AbiType returns,
                  U64 budget, GuestServices* services);
    mutable std::recursive_mutex lock_;
    unsigned depth_{};
    LinkedImage image_;
    Execution code_;
    Machine memory_;
    WriteJournal journal_;
    const Thread main_;
    const bool verify_;
    const Checkpoint checkpoint_;
    std::map<Thread, ThreadState> threads_;
    U64 calls_{}, steps_{};
};
} // namespace ob
