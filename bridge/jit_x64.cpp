#include "block.hpp"
#include "x64_encoding.hpp"
#include <bit>
#include <cstring>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace ob {
std::vector<std::uint8_t> Block::compile_x64() const {
    // Only caller-saved RAX, RCX and RDX. RDX always points at the X register file.
    using Byte = std::uint8_t;
    std::vector<Byte> out;
    auto bytes = [&](std::initializer_list<Byte> b) { out.insert(out.end(), b); };
    bytes({0xf3, 0x0f, 0x1e, 0xfa}); // ENDBR64
#ifdef _WIN32
    bytes({0x48, 0x89, 0xca}); // mov rdx,rcx
#else
    bytes({0x48, 0x89, 0xfa}); // mov rdx,rdi
#endif
    for (const auto& inst : code_) emit_one(out, inst);
    bytes({0xc3});
    return out;
}

void Block::emit_one(std::vector<std::uint8_t>& out, const Inst& inst) {
    if (inst.op == Op::Nop) return;
    using Byte = std::uint8_t;
    auto bytes = [&](std::initializer_list<Byte> b) { out.insert(out.end(), b); };
    auto emit = [&](U64 value, unsigned n) {
        for (unsigned i = 0; i < n; ++i) out.push_back(Byte(value >> (8 * i)));
    };
    auto wide = [&] { if (inst.wide) bytes({0x48}); };
    auto fits32 = [](U64 n) { return n <= 0x7fffffff || n >= 0xffffffff80000000ULL; };
    const auto dst = inst.dst * 8;
    if (inst.op == Op::MovK) {
        // Only one halfword changes. A W write also zeroes the upper word.
        const auto shift = std::countr_zero(inst.mask);
        bytes({0x66, 0xc7}); x64::state(out, 0, dst + shift / 8); emit(inst.imm >> shift, 2);
        if (!inst.wide) { bytes({0xc7}); x64::state(out, 0, dst + 4); emit(0, 4); }
        return;
    }
    if (inst.op == Op::MovZ || inst.op == Op::MovN) {
        auto value = inst.op == Op::MovZ ? inst.imm : ~inst.imm;
        if (!inst.wide) value = Word(value);
        if (fits32(value)) {
            bytes({0x48, 0xc7}); x64::state(out, 0, dst); emit(value, 4);
            return;
        }
        if (value <= 0xffffffff) { bytes({0xb8}); emit(value, 4); }
        else { bytes({0x48, 0xb8}); emit(value, 8); }
    } else {
        if (inst.lhs == 31) bytes({0x31, 0xc0});
        else { wide(); bytes({0x8b}); x64::state(out, 0, inst.lhs * 8); }
        Byte opcode;
        switch (inst.op) {
            case Op::Add: opcode = 0; break;
            case Op::Orr: opcode = 1; break;
            case Op::And: opcode = 4; break;
            case Op::Sub: opcode = 5; break;
            case Op::Eor: opcode = 6; break;
            default: throw std::logic_error("invalid binary operation");
        }
        if (!inst.immediate) {
            if (inst.rhs != 31) {
                wide(); bytes({Byte(3 + 8 * opcode)}); // op eax/rax, [rdx+offset]
                x64::state(out, 0, inst.rhs * 8);
            } else if (inst.op == Op::And) bytes({0x31, 0xc0});
        } else if (!inst.wide || fits32(inst.imm)) {
            wide();
            if (inst.imm < 128 || U64(0) - inst.imm <= 128) {
                bytes({0x83, Byte(0xc0 + 8 * opcode), Byte(inst.imm)});
            } else {
                bytes({Byte(5 + 8 * opcode)}); emit(inst.imm, 4);
            }
        } else {
            bytes({0x48, 0xb9}); emit(inst.imm, 8);
            bytes({0x48, Byte(1 + 8 * opcode), 0xc8});
        }
    }
    bytes({0x48, 0x89}); x64::state(out, 0, dst);
}

Executable::Executable(const Block& block) : Executable(block.compile_x64()) {}

Executable::Executable(const std::vector<std::uint8_t>& code) {
    size_ = code.size();
#ifdef _WIN32
    page_ = VirtualAlloc(nullptr, size_, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!page_) throw std::runtime_error("VirtualAlloc failed");
    std::memcpy(page_, code.data(), size_);
    DWORD old;
    if (!VirtualProtect(page_, size_, PAGE_EXECUTE_READ, &old) ||
        !FlushInstructionCache(GetCurrentProcess(), page_, size_)) {
        VirtualFree(page_, 0, MEM_RELEASE);
        throw std::runtime_error("cannot finalize JIT mapping");
    }
#else
    page_ = mmap(nullptr, size_, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (page_ == MAP_FAILED) throw std::runtime_error("mmap failed");
    std::memcpy(page_, code.data(), size_);
    if (mprotect(page_, size_, PROT_READ | PROT_EXEC) != 0) {
        munmap(page_, size_);
        throw std::runtime_error("mprotect RX failed");
    }
#endif
}

Executable::~Executable() {
#ifdef _WIN32
    VirtualFree(page_, 0, MEM_RELEASE);
#else
    munmap(page_, size_);
#endif
}

std::size_t Executable::mapped_size() const {
    static const auto page_size = []() -> std::size_t {
#ifdef _WIN32
        SYSTEM_INFO info{};
        GetSystemInfo(&info);
        return info.dwPageSize;
#else
        const auto n = sysconf(_SC_PAGESIZE);
        if (n <= 0) throw std::runtime_error("cannot query page size");
        return static_cast<std::size_t>(n);
#endif
    }();
    return (size_ + page_size - 1) / page_size * page_size;
}

void Executable::run(Registers& state) const {
    reinterpret_cast<void (*)(U64*)>(page_)(state.data());
}
} // namespace ob
