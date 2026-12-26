#pragma once
#include "block.hpp"
#include "heap.hpp"
#include <bitset>
#include <list>
#include <memory>
#include <mutex>
#include <stdexcept>

namespace ob {
namespace runtime {
using Imports = std::bitset<256>;
struct Properties;
}
constexpr U64 text_base = 0x10000, exit_pc = 0x18000;
constexpr U64 data_base = 0x20000, stack_base = 0x40000;
constexpr std::size_t region_size = 16384;
constexpr std::size_t max_program_words = 16 * 1024; // 64 KiB eager decode threshold
enum class Fault : Word { None, Budget, Read, Write, StackAlignment, Return, Undefined, Runtime, AtomicAlignment,
                          StackCheck, Fortify };
const char* describe(Fault fault);

struct Region {
    U64 base;
    bool writable;
    std::vector<Byte> bytes;
    U64 relro_start{}, relro_end{};
    bool is_tls = false;
    // The alias owns immutable ELF bytes, a static service table, or a
    // temporary read-only JNI view. The latter is never checkpointed.
    Word shared_size{};
    std::shared_ptr<const Byte> shared{};
    template<class Owner>
    void share(const std::shared_ptr<Owner>& owner, std::span<const Byte> view) {
        if (view.size() > ~Word{}) throw std::length_error("shared region too large");
        shared_size = Word(view.size());
        shared = std::shared_ptr<const Byte>(owner, view.data());
    }
    bool can_write() const noexcept { return writable && !shared; }
    std::span<const Byte> view() const noexcept {
        if (shared) return {shared.get(), shared_size};
        return bytes;
    }
    bool operator==(const Region&) const = default;
};

struct Vector128 {
    U64 lo{}, hi{};
    bool operator==(const Vector128&) const = default;
};

class WriteJournal;
struct Machine {
    struct Finalizer {
        U64 callback, argument, dso;
        bool operator==(const Finalizer&) const = default;
    };
    Registers x{};
    U64 sp = stack_base + region_size;
    // JIT packed memory operands refer only to this aligned register file.
    alignas(16) std::array<Vector128, 32> v{};
    U64 pc = text_base;
    U64 remaining = 100000;
    static constexpr Word fpsr_qc = 1u << 27, fpsr_mask = fpsr_qc | 0x9f;
    Word fpsr = 0;
    Word nzcv = 0; // packed N Z C V in bits 3..0
    Fault fault = Fault::None;
    U64 address = 0;
    struct Reservation {
        U64 address{};
        unsigned size{};
        bool operator==(const Reservation&) const = default;
    } exclusive;
    std::array<Byte, region_size> data{}, stack{};
    std::size_t data_size = 0;
    Word stack_floor = region_size;
    bool readonly = false;
    bool pending_fini = false;
    std::vector<Region> regions; // guest module pages, copied per independent run
    std::vector<Finalizer> finalizers;
    GuestHeap heap;
    U64 image_id = 0; // session identity copied together with the initialized pages
    U64 tp = 0; // guest TPIDR_EL0, never a host pointer
    WriteJournal* journal = nullptr; // active only during serialized in-place calls
    Machine() { x[30] = exit_pc; }
    // Access must fit one guest region. Empty spans represent failed access.
    std::span<const Byte> read(U64 address, std::size_t length) const noexcept;
    // For NUL-terminated data, stop at the first mapping boundary.
    std::span<const Byte> read_window(U64 address, std::size_t maximum) const noexcept;
    std::span<Byte> write(U64 address, std::size_t length) noexcept;
    bool operator==(const Machine&) const = default;
};

// Immutable guest image. One node per legal instruction entry, including RET targets.
class Program {
public:
    explicit Program(std::span<const Word> words, U64 base = text_base);
    Program(const Program&) = delete;
    Program& operator=(const Program&) = delete;
    void interpret(Machine& state) const;
    static constexpr std::size_t instruction_size() { return sizeof(Instruction); }
private:
    friend class NativeFunction;
    friend class Execution;
    Program(std::span<const Word> words, U64 base, U64 region_base, std::size_t region_bytes,
            std::size_t first_entry);
    enum class Kind : Byte { Alu, Arithmetic, Logic, Select, Integer, Address, ThreadPointer, Status, Memory, Atomic, Floating, Neon, Simd,
                      B, Bl, Cond, CompareZero, TestBit, Ret, Br, Blr, ShiftLanes, Undefined };
    enum class IntegerOp : Byte { SignedField, MergeField, UnsignedField, Extract, Shift, Madd, WideMadd,
                                  MulHigh, Divide, Rbit, Reverse, Clz, Cls };
    enum class NeonOp : Byte { And, Bic, Orr, Orn, Eor, Bsl, Bit, Bif, Add, Sub, Dup };
    enum class AtomicOp : Byte {
        Add, Clear, Xor, Set, SMax, SMin, UMax, UMin, Swap,
        CompareSwap, ExclusiveLoad, ExclusiveStore, Load, Store, Cancel, Barrier
    };
    enum class SimdOp : Byte {
        Constant, OrMask, AndMask, Extract, Insert, Copy, Dup, PairSum, Window,
        Mul, MulAdd, Min, Max, Widen, WideMul, WideMulAdd, Narrow,
        ShiftRight, ShiftAcc, ShiftLeft, ShiftLong, PairAdd, PairLong, Saturated, SaturatedNarrow
    };
    enum class FloatOp : Byte { Mul, Div, Add, Sub, Nmul, Sqrt, Fma, Fms, Fnma, Fnms, Neg, Abs, Move,
                                Convert, FromInt, ToInt, FromBits, ToBits, Constant, Compare, Select };
    struct Instruction {
        U64 imm{};
        // Direct branches hold a local word index or an absolute guest
        // address outside this translation window (external == true).
        Word target() const noexcept { return Word(imm); }
        Kind kind = Kind::Alu;
        // The decoder sets one operation for its kind. Never read it for kinds
        // which are specified completely by their flags and operands.
        union {
            Block::Op alu{};
            IntegerOp integer;
            FloatOp fp;
            NeonOp neon;
            SimdOp simd;
            AtomicOp atomic;
        };
        // The active layout follows kind. Keep a full byte for integer
        // field lengths and for lane validation before rejecting bad DUPs.
        struct Scalar {
            Byte condition : 4, extension : 3, external : 1;
            bool sub : 1, flags : 1, immediate : 1, extended : 1, with_carry : 1, conditional : 1, load : 1;
        };
        struct Access {
            Byte extension;
            bool load : 1, pair : 1, writeback : 1, post : 1, extended : 1, signed_value : 1, vector : 1, integer64 : 1;
        };
        struct Field {
            Byte condition;
            Byte extension : 6, sub : 1, signed_value : 1;
        };
        struct Vector {
            Byte lane_log2;
            Byte extension : 4, sub : 1, extended : 1, signed_value : 1;
        };
        struct Floating {
            Byte lanes : 4, signaling : 1;
            Byte condition : 4, conditional : 1, immediate : 1, integer64 : 1, is_unsigned : 1;
        };
        union {
            Scalar scalar{};
            Access mem;  // Memory and Atomic
            Field field; // Integer
            Vector vec;  // Neon, Simd and ShiftLanes
            Floating real;
        };
        Word rd : 5 {}, rn : 5 {}, rm : 5 {}, width : 5 {}, addend : 5 {}, shift : 7 {};
        void set_floating() {
            kind = Kind::Floating;
            real = {};
            real.lanes = 1;
        }
        bool needs_fp() const noexcept {
            if (kind != Kind::Floating) return kind == Kind::Status && !scalar.flags;
            // These use only integer/bit operations, including the software
            // conversions that update FPSR explicitly. Comparisons in the
            // x64 backend use COMIS/UCOMIS and do require guest controls.
            switch (fp) {
                case FloatOp::Constant: case FloatOp::Select: case FloatOp::Move:
                case FloatOp::Neg: case FloatOp::Abs: case FloatOp::FromBits:
                case FloatOp::ToBits: case FloatOp::FromInt: case FloatOp::ToInt: return false;
                default: return true;
            }
        }
        Block::Inst as_alu() const {
            return {alu, width == 8, rd, rn, rm, imm, U64(0xffff) << shift, scalar.immediate};
        }
    };
    static_assert(sizeof(Instruction) == 16);
    const U64 base_;
    const std::size_t first_entry_;
    const bool paged_;
    bool uses_fp_ = false;
    std::vector<Instruction> code_;
    Instruction decode_word(Word word, std::size_t index, std::size_t count, U64 region_base,
                            std::size_t region_bytes) const;
    static bool condition(Word nzcv, unsigned cond) noexcept;
    static void logical(Machine& state, const Instruction& op) noexcept;
    static bool decode_integer(Instruction& op, Word word, std::size_t offset);
    static void integer(Machine& state, const Instruction& op) noexcept;
    static bool decode_atomic(Instruction& op, Word word, std::size_t offset);
    static bool atomic(Machine* state, const Instruction* op) noexcept;
    static U64 updated_address(const Machine& state, const Instruction& op, U64 base) noexcept;
    static bool slow(Machine* state, const Instruction* op) noexcept;
    static void fp_status(Machine* state, const Instruction* op) noexcept;
    static void floating(Machine* state, const Instruction* op) noexcept;
    static void decode_neon(Instruction& op, Word word, std::size_t offset);
    static void interpret_neon(Machine& state, const Instruction& op) noexcept;
    static bool decode_simd(Instruction& op, Word word, std::size_t offset);
    static void interpret_simd(Machine& state, const Instruction& op) noexcept;
    static void saturate(Machine* state, const Instruction* op) noexcept;
    static void shift_lanes(Machine* state, const Instruction* op) noexcept;
    bool valid_pc(U64 pc) const noexcept;
    void interpret_region(Machine& state, std::size_t limit = SIZE_MAX) const;
};

struct GuestServices;
struct FpControl;
class NativeFunction {
public:
    static constexpr unsigned max_block = 64;
    explicit NativeFunction(std::shared_ptr<const Program> program, unsigned block_limit = max_block,
                            bool compile_leaves = false);
    // Borrowed from this immutable executable. Never retain across unload.
    class Leaf {
        friend class NativeFunction;
        friend class GuestProcess;
        using Entry = U64 (*)(const U64*);
        Entry entry_{};
        Word steps_{};
    public:
        explicit operator bool() const { return entry_ != nullptr; }
        Word steps() const { return steps_; }
        U64 run(const U64 (&arguments)[6]) const { return entry_(arguments); }
    };
    Leaf leaf(U64 address, unsigned inputs, unsigned wide) const;
    static bool has_fma3() noexcept;
    static bool jit_fma3() noexcept;
    static bool has_sse41() noexcept;
    static bool jit_sse41() noexcept;
    NativeFunction(const NativeFunction&) = delete;
    NativeFunction& operator=(const NativeFunction&) = delete;
    void run(Machine& state) const;
    std::size_t size() const { return executable_.size(); }
    std::size_t mapped_size() const { return executable_.mapped_size(); }
private:
    friend class Execution;
    void run_region(Machine& state, const GuestServices* services = nullptr) const;
    // A window is local to one dispatch into immutable guest code. No host
    // pointer survives a service call, allocation or image change.
    struct Span {
        U64 base, readable, writable;
        const Byte* data;
    };
    struct Window {
        // All fields are addressable with signed-byte offsets from the
        // midpoint. Separate bases keep interleaved buffers resident.
        static constexpr std::size_t count = 8;
        static constexpr std::size_t center = sizeof(Span) * count / 2;
        static constexpr std::size_t half = count / 2;
        static std::size_t slot(unsigned rn, unsigned bytes) noexcept;
        std::array<Span, count> spans;
        const Program* program;
        FpControl* fp;
        Span loan;
    };
    static void select_window(Machine& state, Span& span, U64 address) noexcept;
    // Zero for success, or one plus the block's unused instruction count.
    static U64 checked_memory(Machine* state, Window* window, Word site) noexcept;
    using VectorLoop = U64 (*)(Machine*, const Program::Instruction*, U64) noexcept;
    static VectorLoop vector_loop(const Program::Instruction* ops, std::size_t index);
    template<unsigned lane, bool sub>
    static U64 transform_pairs(Machine*, const Program::Instruction*, U64) noexcept;
    static std::size_t emit_memory(std::vector<Byte>& out, const Program::Instruction& op, bool forward_store);
    const std::shared_ptr<const Program> program_;
    const unsigned block_limit_;
    // Only block heads are indirect branch targets. Zero marks a cold interior entry.
    std::vector<Word> entries_;
    struct LeafSite { Word index, offset, steps; Byte inputs, wide; };
    std::vector<LeafSite> leaves_;
    void lower_leaves(std::vector<Byte>& out, std::span<const Byte> heads);
    std::size_t blocks_{};
    bool memory_sites_{};
    bool lazy_fp_{};
    std::vector<Byte> lower(bool compile_leaves);
    static bool emit_neon(std::vector<Byte>& out, const Program::Instruction& op, unsigned cached);
    static void emit_simd(std::vector<Byte>& out, const Program::Instruction& op);
    static void emit_integer(std::vector<Byte>& out, const Program::Instruction& op);
    Executable executable_;
};

// Optional call-scoped services. The dispatcher accepts only aligned guest
// entries from this interval and charges each service against the budget.
struct GuestServices {
    static constexpr U64 base = 0x1a000, size = 0x2000;
    // Optional immutable, non-overlapping service table installed by prepare.
    // An index survives region vector growth and nested calls.
    std::size_t table_region = ~std::size_t{};
    // Optional disjoint, temporary storage returned in X0. Services must
    // withdraw this hint on release. Never cache a host pointer here.
    static constexpr U64 loan_begin = 0x1000000000000000ULL, loan_end = 0x2000000000000000ULL;
    std::size_t loan_region = ~std::size_t{};
    virtual ~GuestServices() = default;
    // Opt-in only. Persistent memory and stack changes must use Machine::write.
    // May append temporary regions, but never move/remove existing regions or
    // retain a copy of the active machine. Other services run on a full copy.
    virtual bool uses_checked_writes() const noexcept { return false; }
    virtual void prepare(Machine& state) = 0;
    virtual void invoke(Machine& state) = 0;
    // Resolve any returned guest handle before the transaction commits and
    // another host thread can delete it. A rejected result rolls back writes.
    virtual void finish(U64) {}
};

// A shared guest address space. Transfers between RX regions return to this
// dispatcher; a guest-supplied address is never called as a host pointer.
class Execution {
public:
    static constexpr std::size_t page_bytes = 16 * 1024;
    static constexpr std::size_t cache_limit = 8 * 1024 * 1024;
    struct PageStats {
        std::size_t regions{}, pages{}, code_bytes{}, mapped_bytes{}, decoded_bytes{}, entry_bytes{}, blocks{};
        std::size_t peak_bytes{}, limit_bytes{};
        U64 hits{}, misses{}, compiles{}, evictions{}, merges{};
        std::size_t resident() const { return mapped_bytes + decoded_bytes + entry_bytes; }
    };
    void add(std::span<const Word> words, U64 base);
    void add_paged(std::span<const Word> words, U64 base);
    void compile(unsigned block_limit = NativeFunction::max_block, std::size_t page_limit = cache_limit,
                 bool compile_leaves = false);
    bool compiled() const { return compiled_; }
    bool paged() const { return bool(pages_); }
    PageStats page_stats() const;
    void resize_pages(std::size_t bytes, bool clear = false);
    std::size_t block_count() const;
    void interpret(Machine& state) const { dispatch(state, false, nullptr); }
    void run(Machine& state, GuestServices* services = nullptr) const { dispatch(state, true, services); }
    std::size_t size() const { return bytes_ + (pages_ ? page_stats().code_bytes : 0); }
    std::size_t mapped_size() const { return mapped_ + (pages_ ? page_stats().mapped_bytes : 0); }
    std::size_t decoded_bytes() const;
    std::size_t entry_bytes() const;
private:
    friend class LinkedImage;
    friend class GuestProcess;
    struct Pages;
    std::shared_ptr<Pages> pages_;
    bool compiled_{};
    void validate_range(U64 base, std::size_t length) const;
    void add_image(const std::shared_ptr<const std::vector<Byte>>& text, U64 base);
    void configure_pages(unsigned block_limit, std::size_t page_limit);
    bool paged_pc(U64 pc) const;
    bool dispatch_page(Machine& state, bool native, U64 previous, const GuestServices* services) const;
    U64 image_id_ = 0;
    runtime::Imports runtime_mask_;
    std::shared_ptr<runtime::Properties> properties_;
    void dispatch(Machine& state, bool native, GuestServices* services, unsigned depth = 0) const;
    void builtin(Machine& state, bool native, GuestServices* services, unsigned depth) const;
    std::vector<std::shared_ptr<const Program>> programs_;
    std::vector<std::unique_ptr<NativeFunction>> native_;
    std::size_t bytes_{}, mapped_{};
};

class FunctionCache {
public:
    struct Stats {
        U64 hits{}, misses{}, evictions{}, invalidations{};
        std::size_t bytes{}, entries{};
    };
    explicit FunctionCache(std::size_t byte_limit = 1024 * 1024) : limit_(byte_limit) {}
    std::shared_ptr<const NativeFunction> get(std::span<const Word> words, U64 base = text_base);
    void clear();
    Stats stats() const;
private:
    struct Entry {
        U64 base;
        std::vector<Word> key;
        std::shared_ptr<const NativeFunction> value;
    };
    const std::size_t limit_;
    mutable std::mutex mutex_;
    std::list<Entry> lru_;
    Stats stats_;
};
} // namespace ob
