#pragma once
#include <array>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

namespace ob {
using Word = std::uint32_t;
using U64 = std::uint64_t;
using Registers = std::array<U64, 31>;
constexpr std::size_t max_words = 1024;

class DecodeError : public std::runtime_error {
public:
    std::size_t offset;
    std::string module;
    DecodeError(std::size_t bytes, const char* message)
        : std::runtime_error(message), offset(bytes) {}
};

// A leaf function with a terminal RET X30. X30 remains data, never a host PC.
class Block {
public:
    explicit Block(std::span<const Word> words);
    void interpret(Registers& state) const;
    std::vector<std::uint8_t> compile_x64() const;
private:
    friend class Program;
    friend class NativeFunction;
    static U64 logical_mask(Word w, std::size_t offset);
    enum class Op : std::uint8_t { Nop, MovZ, MovN, MovK, Add, Sub, And, Orr, Eor };
    struct Inst {
        Op op;
        bool wide;
        unsigned dst, lhs, rhs;
        U64 imm, mask;
        bool immediate;
    };
    static Inst decode(Word w, std::size_t offset);
    static void interpret_one(Registers& state, const Inst& inst);
    static void emit_one(std::vector<std::uint8_t>& out, const Inst& inst);
    std::vector<Inst> code_;
};

// Owns one immutable RX mapping. Reuse this object to run a block multiple times.
class Executable {
public:
    explicit Executable(const Block& block);
    ~Executable();
    Executable(const Executable&) = delete;
    Executable& operator=(const Executable&) = delete;
    void run(Registers& state) const;
    std::size_t size() const { return size_; }
    std::size_t mapped_size() const;
private:
    friend class NativeFunction;
    explicit Executable(const std::vector<std::uint8_t>& code);
    void* page_ = nullptr;
    std::size_t size_ = 0;
};
} // namespace ob
