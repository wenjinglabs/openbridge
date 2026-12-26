#include "function.hpp"
#include <algorithm>
#include <iostream>
#include <random>

namespace {
using namespace ob;
constexpr Word ret = 0xd65f03c0;
void check(bool ok, const char* why) {
    if (!ok) throw std::runtime_error(why);
}
Word bne(int delta) { return 0x54000001u | ((Word(delta) & 0x7ffff) << 5); }
} // namespace

void test_leaves() {
    std::mt19937_64 rng(320041);
    unsigned cases = 0;
    auto compare = [&](std::vector<Word> words, unsigned inputs, unsigned wide, unsigned trials) {
        auto program = std::make_shared<Program>(words);
        NativeFunction jit(program, 64, true);
        auto entry = jit.leaf(text_base, inputs, wide);
        if (!entry) {
            std::cerr << "missing leaf:";
            for (auto w : words) std::cerr << ' ' << std::hex << w;
            throw std::runtime_error("missing register entry");
        }
        check(!jit.leaf(text_base + 1, inputs, wide), "unaligned register entry");
        for (unsigned t = 0; t < trials; ++t) {
            U64 args[6];
            Machine s;
            for (unsigned i = 0; i < 6; ++i) {
                args[i] = rng();
                s.x[i] = (wide & (1u << i)) ? args[i] : U64(std::int32_t(args[i]));
            }
            s.remaining = entry.steps();
            program->interpret(s);
            check(s.pc == exit_pc && s.fault == Fault::None && !s.remaining, "wrong leaf cost");
            check(entry.run(args) == s.x[0], "register entry differs from interpreter");
            ++cases;
        }
    };
    auto reject = [](std::vector<Word> words, unsigned inputs = 63, unsigned wide = 63) {
        NativeFunction jit(std::make_shared<Program>(words), 64, true);
        if (jit.leaf(text_base, inputs, wide)) {
            std::cerr << "unexpected leaf:";
            for (auto w : words) std::cerr << ' ' << std::hex << w;
            throw std::runtime_error("unsafe leaf was accepted");
        }
    };
    compare({0x0b020060, ret}, 12, 0, 64); // regular JNI W2+W3
    compare({0x8b020060, ret}, 12, 12, 64);
    reject({0x8b020060, ret}, 12, 0);     // X read of a narrow input
    reject({0x0b020000, ret}, 12, 0);     // opaque JNIEnv
    reject({0x0b020020, ret}, 12, 0);     // opaque jobject
    reject({0xaa0703e0, ret});            // argument off the end of HostArgs
    reject({0x91000412, ret});            // platform register X18
    reject({0x9100041e, ret});            // X30
    reject({0x91000400, 0xd65f0020});     // RET X1
    reject({0x91000400, 0xf9000020, ret}); // store
    reject({0x91000400, 0x94000001, ret}); // BL
    reject({0x91000400, 0x54000000, ret}); // incoming flags, branch to self
    reject({0x91000400, 0x11000408, 0x71000508, bne(-1), ret}); // unknown count
    reject({0x52800008, 0x11000400, 0x71000508, bne(-1), ret}); // zero count
    reject({0x52800068, 0x11000508, 0x11000400, 0x71000508, bne(-2), ret});
    reject({0x52800068, 0x11000400, 0x71000508, bne(-3), ret}); // reset each iteration
    compare({0x52800068, 0x11000400, 0x71000508, bne(-2), ret}, 1, 0, 64);
    reject({0x52800068, 0x11000400, 0x71000508, bne(-1), bne(-1), ret});
    reject({0x0b010000,0x0b020000,0x0b030000,0x0b040000,0x0b050000,0x0b000008,ret});
    // Vary shifts, source/destination aliases, guest width, loop body length
    // (both short and near back edges) and the location of the decrement.
    for (unsigned t = 0; t < 1400; ++t) {
        const bool loop = t % 3 != 0;
        const unsigned n = 1 + rng() % 36;
        const unsigned decrement = rng() % n;
        std::vector<Word> words{0xaa0203e0, 0x52800008u | (Word(1 + rng()%31) << 5)};
        constexpr Word roles[] = {0, 1, 2, 3, 4};
        constexpr Word bases[] = {0x0b000000, 0x4b000000, 0x0a000000, 0x2a000000, 0x4a000000,
                                  0x11000000, 0x51000000, 0x52800000, 0x12800000};
        for (unsigned i = 0; i < n; ++i) {
            if (loop && i == decrement) words.push_back(0x71000508);
            const Word sf = Word(rng()) & 0x80000000;
            const unsigned kind = rng() % std::size(bases);
            const Word d = roles[rng()%5], a = roles[rng()%5], b = roles[rng()%5];
            Word word = sf | bases[kind] | d;
            if (kind < 5) {
                word |= ((kind < 2 || rng()%8 ? a : 31) << 5) | ((rng()%8 ? b : 31) << 16);
                if (kind >= 2)
                    word |= (Word(rng()%4) << 22) | (Word(rng()%(sf ? 64 : 32)) << 10);
            } else if (kind < 7) word |= (a << 5) | (Word(rng() & 4095) << 10);
            else word |= Word(rng()) & (sf ? 0x7fffe0 : 0x3fffe0);
            words.push_back(word);
        }
        if (loop) words.push_back(bne(2-int(words.size())));
        words.insert(words.end(), {0x8b010000, ret});
        compare(words, 31, 31, 8);
    }
    std::cout << "PASS: " << cases << " integer leaf results and exact budgets, plus rejection cases\n";
}
