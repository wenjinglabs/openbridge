#include "android/signature.hpp"
#include "android/arguments.hpp"
#include "android/references.hpp"
#include "android/strings.hpp"
#include <iostream>

namespace {
using namespace ob;
using namespace ob::art;
void check(bool value) {
    if (!value) throw std::runtime_error("JNI string or descriptor mismatch");
}
template<class F> void reject(F fn) {
    try { fn(); } catch (const AbiError&) { return; }
    throw std::runtime_error("JNI accepted invalid input");
}

void argument_sources() {
    Machine s;
    s.data_size = 256;
    auto put = [&](U64 address, U64 value) {
        auto bytes = s.write(address, 8);
        check(!bytes.empty());
        std::memcpy(bytes.data(), &value, 8);
    };
    s.sp -= 16;
    put(s.sp, 999);
    put(s.sp + 8, std::bit_cast<U64>(-0.25));
    for (unsigned i = 0; i < 8; ++i) {
        s.x[i] = i;
        s.v[i].lo = std::bit_cast<U64>(double(i + 10));
        put(data_base + 8*i, i);
        put(data_base + 64 + 16*i, s.v[i].lo);
    }
    auto inspect = [&](JniArguments cursor) {
        for (unsigned i = 0; i < 5; ++i) {
            check(cursor.next('D') == s.v[i].lo);
            check(cursor.next('J') == i + 3);
        }
        check(cursor.next('I') == 999);
        for (unsigned i = 5; i < 8; ++i)
            check(cursor.next('F') == std::bit_cast<Word>(float(i + 10)));
        check(cursor.next('F') == std::bit_cast<Word>(-0.25f));
        reject([&] { cursor.next('D'); });
    };
    inspect(JniArguments(s, ArgForm::Direct, 3));
    const auto list = data_base + 192;
    s.x[3] = list;
    put(list, s.sp);
    put(list + 8, data_base + 64);
    put(list + 16, data_base + 192);
    put(list + 24, Word(-40) | (U64(Word(-128)) << 32));
    inspect(JniArguments(s, ArgForm::List, 3));
    put(list + 24, 0x80000000);
    reject([&] { JniArguments(s, ArgForm::List, 3).next('I'); });
    s.x[3] = data_base + 248;
    put(s.x[3], std::bit_cast<Word>(1.5f));
    JniArguments array(s, ArgForm::Array, 3);
    check(array.next('F') == std::bit_cast<Word>(1.5f));
    reject([&] { array.next('L'); });
    reject([&] { JniArguments invalid(s, ArgForm::List, 3); });
    ++s.x[3];
    reject([&] { JniArguments(s, ArgForm::Array, 3).next('B'); });
}
} // namespace

void test_jni() {
    argument_sources();
    const auto regular = GeneralPlan::bind({"", "LILJI", Kind::Regular});
    check(regular.count == 6 && regular.narrow == 0x24 && regular.refs == 0x0a &&
          regular.result == AbiType::U64);
    const auto critical = GeneralPlan::bind({"", "JJIJIII", Kind::Critical});
    check(critical.count == 6 && critical.narrow == 0x3a && !critical.refs &&
          critical.result == AbiType::I64);
    for (auto shorty : {"IIIIIJ", "IF", "JID", "IIB", "IIZ", "IS", "JIC"})
        check(!GeneralPlan::bind({"", shorty, Kind::Regular}).count);
    check(!GeneralPlan::bind({"", "IL", Kind::Critical}).count);
    check(!GeneralPlan::bind({"", "I", Kind::Load}).count);
    check(!GeneralPlan::bind({"", "V", Kind::Unload}).count);
    std::vector<std::string> types;
    check(descriptor_shorty("(ILjava/lang/String;[[DLx/Y;)[B", &types) == "LILLL");
    check(types == std::vector<std::string>{"java/lang/String", "[[D", "x/Y"});
    check(field_class("Z").empty() && field_class("[[Ljava/lang/String;") == "[[Ljava/lang/String;");
    for (auto bad : {"V", "ZI", "()I", "L;", "[L", "Z;", "[V"}) reject([&] { field_class(bad); });
    constexpr U64 base = 0x7000000000000000ULL;
    LocalRefs<U64> refs(base);
    check(!refs.add(0) && !refs.get(0) && !refs.remove(0));
    for (unsigned i = 1; i <= 512; ++i) check(refs.add(i) == base + i);
    for (unsigned i = 1; i <= 512; ++i) check(refs.get(base + i) == i);
    reject([&] { refs.add(42); });
    for (unsigned i : {1u, 16u, 17u, 512u}) {
        check(refs.remove(base + i) == i);
        reject([&] { refs.get(base + i); });
        reject([&] { refs.remove(base + i); });
    }
    check(refs.available(4) && !refs.available(5));
    reject([&] { refs.get(base); });
    reject([&] { refs.get(base + 513); });
    reject([&] { refs.get(~U64(0)); });
    const auto boundary = refs.mark();
    for (unsigned i = 513; i <= 65535; ++i) {
        check(refs.add(i) == base + i);
        refs.trim(boundary);
    }
    reject([&] { refs.add(42); });
    reject([&] { refs.get(base + 513); });
    check(refs.get(base + 18) == 18);
    LocalRefs<U64> next(base + 65536);
    check(next.add(7) == base + 65537);
    reject([&] { next.get(base + 7); });
    const auto keep = next.mark();
    const auto pop = next.add(8);
    for (int i = 0; i < 50; ++i) next.add(8);
    next.trim(keep);
    check(next.available(511) && next.get(base + 65537) == 7);
    reject([&] { next.get(pop); });
    Machine memory;
    memory.data_size = 4;
    memory.regions.push_back({0xffff0000, true, {1, 2, 3}});
    check(memory.read_window(data_base, 42).size() == 4 && memory.read(data_base, 42).empty());
    check(memory.read_window(stack_base + region_size - 1, 1024).size() == 1);
    check(memory.read_window(0xffff0001, ~std::size_t(0)).size() == 2);
    check(memory.read_window(0xffff0002, 0).empty() && memory.read_window(~U64(0), 2).empty());
    check(descriptor_shorty("()V") == "V");
    check(descriptor_shorty("([I[[ZJLjava/lang/String;D)[B") == "LLLJLD");
    check(descriptor_shorty("(ZBCSIJFD)D") == "DZBCSIJFD");
    for (auto bad : {"", "(L;)V", "(Ljava.lang.String;)I", "(V)V", "([V)V", "()[V", "()ZV",
                     "(Lx//y;)I", "([L/x;)I", "(I", "(I)", "(I?)I", "I)V", "(Z)LL", "([)I"})
        reject([&] { descriptor_shorty(bad); });
    reject([] { descriptor_shorty("(" + std::string(256, '[') + "I)I"); });
    const auto limit = CallFrame::max_arguments - 2; // implicit JNIEnv and receiver
    check(descriptor_shorty("(" + std::string(limit, 'I') + ")I") == std::string(limit + 1, 'I'));
    reject([&] { descriptor_shorty("(" + std::string(limit + 1, 'I') + ")I"); });
    reject([] { validate({"bad", "IL", Kind::Critical}); });
    reject([] { validate({"bad", "VV", Kind::Regular}); });
    std::u16string units;
    for (unsigned i = 0; i < 65536; ++i) units.push_back(char16_t(i));
    const auto encoded = encode_utf(units);
    check(encoded.find('\0') == encoded.npos && decode_utf(encoded) == units);
    check(encoded.size() == 127 + (2048 - 127) * 2 + (65536 - 2048) * 3);
    for (auto text : {std::u16string_view{}, std::u16string_view(u"ASCII az~"),
                      std::u16string_view(u"\x007f\x0080\x07ff\x0800\xd800\xdfff\0", 7)}) {
        const std::vector<std::uint16_t> input(text.begin(), text.end());
        const std::span<const std::uint16_t> source(input);
        const auto n = utf_bytes(source);
        std::vector<Byte> bytes(n + 2, 0xab);
        write_utf(source, std::span(bytes).subspan(1, n));
        check(bytes.front() == 0xab && bytes.back() == 0xab);
        check(decode_utf({reinterpret_cast<const char*>(bytes.data() + 1), n}) == text);
    }
    check(encode_utf(std::u16string_view(u"\0", 1)) == "\xc0\x80");
    check(encode_utf(u"\U0001F300") == "\xed\xa0\xbc\xed\xbc\x80");
    for (const auto bad : {"\xc0\x81", "\xc1\xbe", "\xe0\x80\x80", "\xf0\x9f\x8c\x80",
                           "\x80", "\xc2", "\xe1", "\xe1\x80", "\xde\x7f", "\xff"})
        reject([&] { decode_utf(bad); });
    reject([] { decode_utf(std::string_view("\0", 1)); });
    std::cout << "PASS: JNI signatures, 65536 UTF-16 units, modified UTF-8 and malformed strings\n";
}
