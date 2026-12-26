#include "block.hpp"
#include <charconv>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <string_view>

int main(int argc, char** argv) {
    using namespace ob;
    try {
        if (argc < 2 || argc > 33)
            throw std::runtime_error("usage: ob-run block.bin [x0_hex ... x30_hex]");
        std::ifstream input(argv[1], std::ios::binary);
        if (!input) throw std::runtime_error("cannot open block");
        std::array<Word, max_words + 1> buf{};
        input.read(reinterpret_cast<char*>(buf.data()), sizeof(buf));
        auto count = static_cast<std::size_t>(input.gcount());
        if (input.bad() || count % 4 != 0) throw std::runtime_error("invalid raw block length");
        const Block block(std::span<const Word>(buf.data(), count / 4));
        Registers regs{};
        for (int i = 2; i < argc; ++i) {
            std::string_view s(argv[i]);
            if (s.starts_with("0x") || s.starts_with("0X")) s.remove_prefix(2);
            const auto end = s.data() + s.size();
            const auto r = std::from_chars(s.data(), end, regs[i - 2], 16);
            if (r.ec != std::errc{} || r.ptr != end) throw std::runtime_error("invalid hex register");
        }
        Registers expected = regs;
        block.interpret(expected);
        const Executable jit(block);
        jit.run(regs);
        if (regs != expected) throw std::runtime_error("JIT and interpreter disagree");
        std::cout << R"({"backend":"x86_64-jit","words":)" << count / 4
                  << R"(,"code_bytes":)" << jit.size() << R"(,"x":[)";
        for (std::size_t i = 0; i < regs.size(); ++i) {
            if (i) std::cout << ',';
            std::cout << "\"0x" << std::hex << std::setw(16) << std::setfill('0') << regs[i] << '"';
        }
        std::cout << "]}\n";
        return 0;
    } catch (const DecodeError& e) {
        std::cerr << R"({"error":")" << e.what() << R"(","offset":)" << e.offset << "}\n";
        return 2;
    } catch (const std::exception& e) {
        // Emit only fixed diagnostics or escaped runtime messages.
        std::cerr << "{\"error\":" << std::quoted(e.what()) << "}\n";
        return 1;
    }
}
