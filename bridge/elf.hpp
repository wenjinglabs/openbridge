#pragma once
#include "function.hpp"
#include <filesystem>
#include <map>
#include <string>
#include <string_view>

namespace ob {
constexpr Word stt_tls = 6, r_tls_tprel = 1030, r_tlsdesc = 1031;
struct ElfError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

struct LifecycleError : ElfError {
    std::size_t index, module;
    U64 entry, pc, address, steps;
    LifecycleError(const char* message, std::size_t i, std::size_t owner, U64 target,
                   const Machine& state, U64 budget)
        : ElfError(message), index(i), module(owner), entry(target), pc(state.pc),
          address(state.address), steps(budget - state.remaining) {}
};
struct InitError : LifecycleError { using LifecycleError::LifecycleError; };
struct FiniError : LifecycleError { using LifecycleError::LifecycleError; };

// One AArch64 DSO. Only guest virtual addresses are exposed.
class ElfImage {
public:
    static constexpr std::size_t limit = 8 * 1024 * 1024;
    static constexpr U64 bias = 0x100000;
    struct Symbol { U64 address, size; };
    struct Tls {
        U64 base{}, init_address{}, file_size{}, size{}, alignment{};
        struct Variable { U64 offset, size; };
        std::map<std::string, Variable, std::less<>> variables;
    };
    const Tls& tls() const { return tls_; }
    explicit ElfImage(std::span<const Byte> file);
    void initialize(Machine& machine, std::string_view name) const;
    const auto& exports() const { return exports_; }
    std::vector<Word> text() const;
    std::size_t text_bytes() const { return text_bytes_; }
    U64 text_address() const { return text_address_; }
    std::size_t relocations() const { return relocations_; }
    std::size_t segment_count() const { return segments_.size(); }
    const auto& needed() const { return needed_; }
    const auto& soname() const { return soname_; }
    U64 load_bias() const { return load_bias_; }
private:
    friend class LinkedImage;
    ElfImage(std::span<const Byte> file, U64 load_bias);
    struct DynamicSymbol {
        std::string name;
        unsigned type{};
        bool defined{};
        std::string library, version;
        bool weak_untyped{};
    };
    struct Pending { U64 slot; Word index, kind; U64 addend{}; };
    Tls tls_;
    U64 load_bias_{};
    struct Hooks { U64 single{}, array{}, size{}; };
    Hooks init_, fini_;
    std::string soname_;
    std::vector<std::string> needed_;
    std::vector<DynamicSymbol> symbols_;
    std::vector<Pending> pending_;
    std::map<std::string, Symbol, std::less<>> objects_;
    U64 text_address_{};
    std::size_t text_bytes_{};
    std::shared_ptr<const std::vector<Byte>> text_;
    std::vector<Region> segments_;
    std::map<std::string, Symbol, std::less<>> exports_;
    std::size_t relocations_{};
};

// A load replaces the current graph only after all dependencies and slots pass.
class LinkedImage {
public:
    static constexpr U64 thread_base = 0x80000;
    static constexpr U64 tls_resolver = 0x19000;
    struct Hook {
        std::size_t module;
        U64 address;
        U64 slot; // zero for a single hook, otherwise the relocated array slot
    };
    using Constructor = Hook;
    struct CloseResult {
        bool closed = false;
        U64 steps = 0;
        std::vector<Region> final_regions; // writable regions only, opt-in
    };
    struct Binding {
        std::size_t owner, provider;
        std::string name;
        Word kind;
        U64 slot, address;
        std::string library{}, version{};
    };
    void load(const std::filesystem::path& root, const std::filesystem::path& directory = {});
    Execution decode(bool page_all = false) const;
    void begin(Machine& state, const Execution& code) const;
    void initialize(Machine& state, std::string_view entry) const;
    void initialize(Machine& state, std::string_view entry, const Execution& code) const;
    // Close before reloading this graph. A failed close leaves state unchanged.
    CloseResult close(Machine& state, const Execution& code, bool snapshot = false) const;
    // The span is valid only until the Machine is moved, replaced or closed.
    std::span<Byte> tls_variable(Machine& state, std::size_t module, std::string_view name) const;
    const auto& constructors() const { return constructors_; }
    const auto& destructors() const { return destructors_; }
    const auto& modules() const { return modules_; }
    const auto& bindings() const { return bindings_; }
    const ElfImage& root() const { return modules_.at(0); }
private:
    friend class GuestProcess;
    std::vector<Region> make_tls(U64 tp) const;
    std::span<Byte> tls_at(Machine& state, U64 tp, std::size_t module, std::string_view name) const;
    U64 image_id_ = 0;
    runtime::Imports runtime_mask_;
    std::shared_ptr<runtime::Properties> properties_;
    U64 stack_guard_ = 0;
    bool needs_resolver_ = false;
    std::vector<Hook> constructors_, destructors_;
    std::vector<ElfImage> modules_;
    std::vector<Binding> bindings_;
};
} // namespace ob
