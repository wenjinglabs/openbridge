#include "block.hpp"
#include <iostream>
#include <random>
#include <string_view>

using namespace ob;
constexpr Word ret = 0xd65f03c0;
void require(bool ok) {
    if (!ok) throw std::runtime_error("test assertion failed");
}
void rejects(std::vector<Word> words, std::size_t offset) {
    try { Block block(words); }
    catch (const DecodeError& error) { require(error.offset == offset); return; }
    throw std::runtime_error("invalid block accepted");
}

void test_functions();
void test_leaves();
void test_paged();
void test_call();
void test_link_session(const char* dir, const char* broken);
void test_init_session(const char* dir);
void test_tls(const char* dir);
void test_process(const char* dir);
void test_journal();
void test_memory();
void test_runtime(const char* dir);
void test_math(const char* dir);
void test_formats(const char* dir);
void test_properties(const char* dir);
void test_codec(const char* dir);
void test_once(const char* dir);
void test_fortify(const char* dir, const char* reference);
void test_heap(const char* dir, const char* reference);
void test_atomics(const char* dir);
void test_jni();
int main(int argc, char** argv) try {
    if (argc == 3 && std::string_view(argv[1]) == "--codec") {
        test_codec(argv[2]);
        return 0;
    }
    if (argc == 3 && std::string_view(argv[1]) == "--once") {
        test_once(argv[2]);
        return 0;
    }
    if ((argc == 3 || argc == 4) && std::string_view(argv[1]) == "--fortify") {
        test_fortify(argv[2], argc == 4 ? argv[3] : nullptr);
        return 0;
    }
    if (argc == 3 && std::string_view(argv[1]) == "--atomic") {
        test_atomics(argv[2]);
        return 0;
    }
    if ((argc == 3 || argc == 4) && std::string_view(argv[1]) == "--heap") {
        test_heap(argv[2], argc == 4 ? argv[3] : nullptr);
        return 0;
    }
    if (argc == 3 && std::string_view(argv[1]) == "--math") {
        test_math(argv[2]);
        return 0;
    }
    if (argc == 3 && std::string_view(argv[1]) == "--formats") {
        test_formats(argv[2]);
        return 0;
    }
    if (argc == 3 && std::string_view(argv[1]) == "--properties") {
        test_properties(argv[2]);
        return 0;
    }
    if (argc == 3 && std::string_view(argv[1]) == "--runtime") {
        test_runtime(argv[2]);
        return 0;
    }
    if (argc == 3 && std::string_view(argv[1]) == "--process") {
        test_process(argv[2]);
        return 0;
    }
    if (argc == 3 && std::string_view(argv[1]) == "--tls") {
        test_tls(argv[2]);
        return 0;
    }
    if (argc == 3 && std::string_view(argv[1]) == "--init") {
        test_init_session(argv[2]);
        return 0;
    }
    if (argc == 4 && std::string_view(argv[1]) == "--link") {
        test_link_session(argv[2], argv[3]);
        return 0;
    }
    require(argc == 1);
    test_functions();
    test_leaves();
    test_paged();
    test_journal();
    test_memory();
    test_call();
    test_jni();
    rejects({}, 0);
    rejects({0xd503201f}, 4);
    rejects({0xd503201f, 0xffffffff, ret}, 4);
    rejects({ret, ret}, 0);
    rejects({0x910003e0, ret}, 0); // SP source
    rejects({0x9100001f, ret}, 0); // SP destination
    rejects({0x52c00000, ret}, 0); // W MOVZ, LSL 32
    rejects({0x32800000, ret}, 0); // reserved
    rejects({0x8b010400, ret}, 0); // shifted input
    rejects({0xab010000, ret}, 0); // flags
    rejects(std::vector<Word>(max_words + 1, ret), max_words * 4);
    std::vector<Word> limit(max_words, 0x91000400);
    limit.back() = ret;
    Registers r{};
    Executable{Block(limit)}.run(r);
    require(r[0] == max_words - 1);
    const Word sample[] = {0x8b010000, 0x91000400, ret};
    Executable add{Block(sample)};
    r = {20, 21};
    add.run(r);
    require(r[0] == 42 && r[1] == 21);
    r = {~U64(0), 0};
    add.run(r);
    require(r[0] == 0);

    std::mt19937 rng(42);
    constexpr Word ops[] = {0x0b000000, 0x4b000000, 0x0a000000, 0x2a000000, 0x4a000000,
                            0x11000000, 0x51000000, 0x12800000, 0x52800000, 0x72800000};
    for (int round = 0; round < 1000; ++round) {
        std::vector<Word> program;
        for (int j = 0; j < 64; ++j) {
            const auto k = rng() % 10;
            const Word sf = rng() & 0x80000000u;
            Word w = ops[k] | sf;
            if (k < 5) w |= rng() & 0x1f03ff;
            else if (k < 7) w |= (rng() & 0x7ffc00) | ((rng() % 31) << 5) | (rng() % 31);
            else w |= rng() & (sf ? 0x7fffff : 0x3fffff);
            program.push_back(w);
        }
        program.push_back(ret);
        Block block(program);
        for (auto& val : r) val = (U64(rng()) << 32) | rng();
        auto expected = r;
        block.interpret(expected);
        Executable(block).run(r);
        require(r == expected);
    }
    std::cout << "OK: boundaries, decoder rejection, reuse and 1000 seeded blocks\n";
} catch (const std::exception& error) {
    std::cerr << "FAIL: " << error.what() << '\n';
    return 1;
}
