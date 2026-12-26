#include "elf.hpp"
#include "call.hpp"
#include <bit>
#include <charconv>
#include <chrono>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <cmath>
#include <sstream>
#include <optional>
#include <set>
#include <string_view>

using namespace ob;
using Clock = std::chrono::steady_clock;
template<class F, class U> static void print_float(U raw) {
    constexpr unsigned width = sizeof(U) * 2;
    const F value = std::bit_cast<F>(raw);
    std::ostringstream out;
    if (std::isnan(value)) out << "nan";
    else if (std::isinf(value)) out << (std::signbit(value) ? "-inf" : "inf");
    else out << std::setprecision(std::numeric_limits<F>::max_digits10) << value;
    std::ostringstream bits;
    bits << "0x" << std::hex << std::setfill('0') << std::setw(width) << raw;
    std::cout << std::quoted(out.str()) << R"(,"bits":)" << std::quoted(bits.str());
}
static void print_value(const AbiValue& result) {
    switch (result.type) {
        case AbiType::F32: print_float<float>(Word(result.lo)); break;
        case AbiType::F64: print_float<double>(result.lo); break;
        case AbiType::Void: std::cout << "null"; break;
        case AbiType::U128:
        case AbiType::Pair64:
            std::cout << "[\"" << result.lo << "\",\"" << result.hi << "\"]";
            break;
        case AbiType::I8: case AbiType::I16: case AbiType::I32: case AbiType::I64:
            std::cout << '"' << std::bit_cast<std::int64_t>(result.lo) << '"';
            break;
        default: std::cout << '"' << result.lo << '"';
    }
}
static U64 number(std::string_view s, int base) {
    if (base == 16 && (s.starts_with("0x") || s.starts_with("0X"))) s.remove_prefix(2);
    U64 value{};
    auto end = s.data() + s.size();
    auto result = std::from_chars(s.data(), end, value, base);
    if (result.ec != std::errc{} || result.ptr != end) throw std::runtime_error("invalid number");
    return value;
}
static std::size_t read_file(const char* path, void* buf, std::size_t len) {
    std::ifstream file(path, std::ios::binary);
    if (!file) throw std::runtime_error("cannot open input");
    file.read(static_cast<char*>(buf), len);
    auto n = std::size_t(file.gcount());
    if (file.bad() || file.peek() != std::char_traits<char>::eof()) throw std::runtime_error("input too large or unreadable");
    return n;
}
static auto nanos(Clock::time_point t) {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t).count();
}
static void hex_bytes(std::span<const Byte> bytes) {
    constexpr char digits[] = "0123456789abcdef";
    for (Byte v : bytes) std::cout << digits[v >> 4] << digits[v & 15];
}
static void set_tls(const LinkedImage& image, Machine& state, const std::vector<std::string_view>& writes) {
    std::set<std::pair<U64, std::string_view>> seen;
    for (const auto spec : writes) {
        const auto colon = spec.find(':'), equal = spec.find('=');
        if (colon >= equal || equal == spec.npos || equal == colon + 1)
            throw ElfError("expected --set-tls MODULE:NAME=HEX");
        const auto module = number(spec.substr(0, colon), 10);
        const auto name = spec.substr(colon + 1, equal - colon - 1);
        if (!seen.emplace(module, name).second) throw ElfError("duplicate TLS write");
        const auto hex = spec.substr(equal + 1);
        auto target = image.tls_variable(state, module, name);
        if (hex.size() != target.size() * 2) throw ElfError("TLS write size mismatch");
        for (std::size_t i = 0; i < target.size(); ++i)
            target[i] = Byte(number(hex.substr(i * 2, 2), 16));
    }
}
static void graph(const LinkedImage& image) {
    std::cout << R"(,"modules":[)";
    bool comma = false;
    for (const auto& mod : image.modules()) {
        if (comma) std::cout << ',';
        std::cout << R"({"soname":)" << std::quoted(mod.soname()) << R"(,"bias":)" << mod.load_bias()
                  << R"(,"text_base":)" << mod.text_address() << R"(,"text_bytes":)" << mod.text_bytes()
                  << R"(,"needed":[)";
        for (std::size_t i = 0; i < mod.needed().size(); ++i) {
            if (i) std::cout << ',';
            std::cout << std::quoted(mod.needed()[i]);
        }
        std::cout << ']';
        const auto& tls = mod.tls();
        if (tls.size) {
            std::cout << R"(,"tls":{"base":)" << tls.base << R"(,"size":)" << tls.size
                      << R"(,"file_size":)" << tls.file_size << R"(,"alignment":)" << tls.alignment
                      << R"(,"variables":[)";
            bool next = false;
            for (const auto& [name, var] : tls.variables) {
                if (next) std::cout << ',';
                std::cout << R"({"name":)" << std::quoted(name) << R"(,"offset":)" << var.offset
                          << R"(,"size":)" << var.size << '}';
                next = true;
            }
            std::cout << "]}";
        }
        std::cout << '}';
        comma = true;
    }
    std::cout << R"(],"bindings":[)";
    comma = false;
    for (const auto& binding : image.bindings()) {
        if (comma) std::cout << ',';
        std::cout << R"({"name":)" << std::quoted(binding.name) << R"(,"kind":)" << binding.kind
                  << R"(,"owner":)" << binding.owner << R"(,"provider":)";
        if (!binding.address) std::cout << R"(null,"weak":true)";
        else if (binding.library.empty()) std::cout << binding.provider;
        else std::cout << R"(null,"library":)" << std::quoted(binding.library)
                       << R"(,"version":)" << std::quoted(binding.version);
        std::cout << R"(,"slot":)" << binding.slot << R"(,"address":)" << binding.address << '}';
        comma = true;
    }
    std::cout << ']';
    auto hooks = [](const auto& plan, const char* field, const char* tag) {
        std::cout << ',' << std::quoted(field) << ":[";
        bool comma = false;
        for (const auto& hook : plan) {
            if (comma) std::cout << ',';
            comma = true;
            std::cout << R"({"module":)" << hook.module << R"(,"kind":")"
                      << tag << (hook.slot ? "_ARRAY" : "") << R"(","slot":)" << hook.slot
                      << R"(,"address":)" << hook.address << '}';
        }
        std::cout << ']';
    };
    hooks(image.constructors(), "constructors", "DT_INIT");
    hooks(image.destructors(), "destructors", "DT_FINI");
}

int main(int argc, char** argv) {
    try {
        if (argc < 2) throw std::runtime_error("usage: ob-func FILE [--symbol name | --exports] [--lib-dir directory] [--data file] [--readonly] [--budget n] [--repeat n] [--jit-block-size 1..64] [--paged] [--jit-cache-bytes n] [--stack] [--vectors] [--module-data] [--tls-data] [--set-tls MODULE:NAME=HEX] [--arg type:value ... --returns type | x0_hex ... x30_hex]");
        std::array<Word, (exit_pc - text_base) / 4> buf{};
        std::span<const Word> words;
        std::optional<LinkedImage> image;
        std::filesystem::path library_directory;
        std::optional<std::string_view> symbol;
        bool list = false;
        Machine initial;
        std::vector<AbiValue> arguments;
        std::optional<AbiType> returns;
        std::optional<CallFrame> frame;
        std::size_t reg = 0;
        U64 repeat = 1;
        U64 block_limit = NativeFunction::max_block;
        U64 page_limit = Execution::cache_limit;
        bool page_all = false;
        bool stack = false, vectors = false, module_data = false, tls_data = false;
        std::vector<std::string_view> tls_writes;
        for (int i = 2; i < argc; ++i) {
            std::string_view arg(argv[i]);
            auto take = [&]() {
                if (++i >= argc) throw std::runtime_error("missing option value");
                return argv[i];
            };
            if (arg == "--arg") arguments.push_back(parse_argument(take()));
            else if (arg == "--returns") {
                if (returns) throw AbiError("duplicate --returns");
                returns = parse_type(take());
            }
            else if (arg == "--data") initial.data_size = read_file(take(), initial.data.data(), region_size);
            else if (arg == "--lib-dir" && library_directory.empty()) library_directory = take();
            else if (arg == "--symbol" && !symbol && !list) symbol = take();
            else if (arg == "--exports" && !symbol && !list) list = true;
            else if (arg == "--readonly") initial.readonly = true;
            else if (arg == "--stack") stack = true;
            else if (arg == "--vectors") vectors = true;
            else if (arg == "--module-data") module_data = true;
            else if (arg == "--tls-data") tls_data = true;
            else if (arg == "--set-tls") tls_writes.emplace_back(take());
            else if (arg == "--budget") initial.remaining = number(take(), 10);
            else if (arg == "--repeat") repeat = number(take(), 10);
            else if (arg == "--jit-block-size") block_limit = number(take(), 10);
            else if (arg == "--paged") page_all = true;
            else if (arg == "--jit-cache-bytes") page_limit = number(take(), 10);
            else if (reg < initial.x.size()) initial.x[reg++] = number(arg, 16);
            else throw std::runtime_error("too many registers");
        }
        if (!repeat || repeat > 10000 || initial.remaining > 100000000 / repeat)
            throw std::runtime_error("invalid repeat or total instruction limit");
        if (!block_limit || block_limit > NativeFunction::max_block)
            throw std::runtime_error("invalid JIT block size");
        if ((returns || !arguments.empty()) && (reg || list))
            throw AbiError("cannot mix typed arguments with raw registers or --exports");

        if ((tls_data || !tls_writes.empty()) && !symbol) throw ElfError("TLS options require --symbol");
        if (list || symbol) {
            image.emplace();
            image->load(argv[1], library_directory);
            const auto& root = image->root();
            if (list) {
                std::cout << R"({"arch":"aarch64","bias":)" << ElfImage::bias
                          << R"(,"text_base":)" << root.text_address() << R"(,"segments":)" << root.segment_count()
                          << R"(,"relocations":)" << root.relocations();
                graph(*image);
                std::cout << R"(,"exports":[)";
                bool comma = false;
                for (const auto& [name, sym] : root.exports()) {
                    if (comma) std::cout << ',';
                    std::cout << R"({"name":)" << std::quoted(name) << R"(,"address":)" << sym.address
                              << R"(,"size":)" << sym.size << '}';
                    comma = true;
                }
                std::cout << "]}\n";
                return 0;
            }
            if (!root.exports().contains(*symbol)) throw ElfError("exported function not found");
        } else {
            if (!library_directory.empty()) throw std::runtime_error("--lib-dir requires --exports or --symbol");
            const auto length = read_file(argv[1], buf.data(), sizeof(buf));
            if (length % 4) throw std::runtime_error("unaligned text length");
            words = std::span<const Word>(buf.data(), length / 4);
        }
        const U64 budget = initial.remaining;
        auto then = Clock::now();
        Execution jit;
        if (image) jit = image->decode(page_all);
        else if (page_all) jit.add_paged(words, text_base);
        else jit.add(words, text_base);
        const auto decode = nanos(then);
        then = Clock::now();
        jit.compile(unsigned(block_limit), page_limit);
        const auto compile = nanos(then);
        if (image) image->initialize(initial, *symbol, jit);
        if (!tls_writes.empty()) set_tls(*image, initial, tls_writes);
        if (returns || !arguments.empty()) {
            for (unsigned i = 18; i <= 29; ++i) initial.x[i] = 0xaac0000000000000ULL + i;
            for (unsigned i = 8; i <= 15; ++i) initial.v[i].lo = 0x40c0000000000000ULL + i;
            frame = CallFrame::prepare(initial, arguments, returns.value_or(AbiType::U64));
        }
        Machine expected = initial;
        jit.interpret(expected);
        Machine actual;
        U64 first = 0, hot = 0;
        for (U64 i = 0; i < repeat; ++i) {
            actual = initial;
            then = Clock::now();
            jit.run(actual);
            const auto duration = nanos(then);
            if (i == 0) first = duration;
            else hot += duration;
            if (!(expected == actual)) throw std::runtime_error("interpreter and JIT disagree");
        }
        std::optional<AbiValue> result;
        if (frame && actual.fault == Fault::None) result = frame->result(actual);
        LinkedImage::CloseResult closed;
        const auto heap = expected.heap.stats();
        expected.heap = {};
        initial.heap = {};
        if (image && actual.fault == Fault::None) {
            // Release the run snapshots before allocating teardown scratch pages.
            initial.regions.clear();
            if (!module_data && !tls_data) expected.regions.clear();
            closed = image->close(actual, jit, module_data || tls_data);
        }
        std::cout << R"({"backend":"x86_64-function")";
        std::cout << R"(,"host_fma3":)" << (NativeFunction::has_fma3() ? "true" : "false");
        std::cout << R"(,"jit_fma3":)" << (NativeFunction::jit_fma3() ? "true" : "false");
        std::cout << R"(,"host_sse41":)" << (NativeFunction::has_sse41() ? "true" : "false");
        std::cout << R"(,"jit_sse41":)" << (NativeFunction::jit_sse41() ? "true" : "false");
        if (frame) {
            std::cout << R"(,"call":{"abi":"aapcs64","argc":)" << arguments.size()
                      << R"(,"entry_sp":)" << frame->entry_sp() << R"(,"stack_bytes":)" << frame->stack_bytes()
                      << R"(,"return_type":")" << type_name(returns.value_or(AbiType::U64)) << '"';
            if (result) {
                std::cout << R"(,"value":)";
                print_value(*result);
            }
            std::cout << '}';
        }
        if (image) std::cout << R"(,"symbol":)" << std::quoted(*symbol) << R"(,"entry":)" << initial.pc
                             << R"(,"text_base":)" << image->root().text_address()
                             << R"(,"relocations":)" << image->root().relocations();
        if (image) graph(*image);
        if (image) {
            std::cout << R"(,"heap":{"bytes":)" << heap.bytes << R"(,"blocks":)" << heap.blocks
                      << R"(,"peak":)" << heap.peak << R"(,"allocations":)" << heap.allocations
                      << R"(,"frees":)" << heap.frees << '}';
        }
        auto print_regions = [](const char* name, const auto& regions, bool tls) {
            std::cout << ',' << std::quoted(name) << ":[";
            bool comma = false;
            for (const auto& region : regions) {
                if (!region.writable || region.is_tls != tls) continue;
                if (comma) std::cout << ',';
                std::cout << R"({"base":)" << region.base << R"(,"hex":")";
                hex_bytes(region.bytes);
                std::cout << "\"}";
                comma = true;
            }
            std::cout << ']';
        };
        if (module_data) {
            print_regions("module_data", expected.regions, false);
            if (closed.closed && !image->destructors().empty())
                print_regions("final_module_data", closed.final_regions, false);
        }
        if (tls_data) {
            std::cout << R"(,"tp":)" << expected.tp;
            print_regions("tls_data", expected.regions, true);
            if (closed.closed && !image->destructors().empty())
                print_regions("final_tls_data", closed.final_regions, true);
        }
        if (jit.paged()) {
            const auto pages = jit.page_stats();
            std::cout << R"(,"paging":{"regions":)" << pages.regions
                      << R"(,"page_bytes":)" << Execution::page_bytes << R"(,"limit_bytes":)" << pages.limit_bytes
                      << R"(,"cached_chunks":)" << pages.pages << R"(,"resident_bytes":)" << pages.resident()
                      << R"(,"peak_bytes":)" << pages.peak_bytes << R"(,"compiles":)" << pages.compiles
                      << R"(,"hits":)" << pages.hits << R"(,"misses":)" << pages.misses
                      << R"(,"evictions":)" << pages.evictions << R"(,"merges":)" << pages.merges << '}';
        }
        std::cout << R"(,"status":")" << describe(actual.fault)
                  << R"(","pc":)" << actual.pc << R"(,"address":)" << actual.address
                  << R"(,"init_steps":)" << budget - initial.remaining
                  << R"(,"fini_steps":)" << closed.steps
                  << R"(,"closed":)" << (closed.closed ? "true" : "false")
                  << R"(,"steps":)" << budget - actual.remaining
                  << R"(,"sp":)" << actual.sp << R"(,"nzcv":)" << actual.nzcv << R"(,"fpsr":)" << actual.fpsr
                  << R"(,"code_bytes":)" << jit.size() << R"(,"mapped_bytes":)" << jit.mapped_size()
                  << R"(,"instruction_bytes":)" << Program::instruction_size()
                  << R"(,"jit_block_size":)" << block_limit << R"(,"jit_blocks":)" << jit.block_count()
                  << R"(,"decoded_bytes":)" << jit.decoded_bytes() << R"(,"entry_bytes":)" << jit.entry_bytes()
                  << R"(,"state_bytes":)" << sizeof(Machine) << R"(,"decode_ns":)" << decode
                  << R"(,"compile_ns":)" << compile << R"(,"first_ns":)" << first
                  << R"(,"hot_runs":)" << repeat - 1 << R"(,"hot_total_ns":)" << hot
                  << R"(,"data_hex":")";
        hex_bytes(std::span(actual.data).first(actual.data_size));
        if (stack) {
            std::cout << R"(","stack_hex":")";
            hex_bytes(actual.stack);
        }
        std::cout << R"(","x":[)";
        for (std::size_t i = 0; i < actual.x.size(); ++i) {
            if (i) std::cout << ',';
            std::cout << "\"0x" << std::hex << std::setw(16) << std::setfill('0') << actual.x[i] << '"';
        }
        std::cout << ']';
        if (vectors) {
            std::cout << R"(,"v":[)";
            for (std::size_t i = 0; i < actual.v.size(); ++i) {
                if (i) std::cout << ',';
                const auto lane = actual.v[i];
                std::cout << "\"0x" << std::hex << std::setfill('0') << std::setw(16) << lane.hi
                          << std::setw(16) << lane.lo << '"';
            }
            std::cout << ']';
        }
        std::cout << "}\n";
        return actual.fault == Fault::None ? 0 : 3;
    } catch (const AbiError& e) {
        std::cerr << R"({"stage":"abi","error":)" << std::quoted(e.what()) << "}\n";
        return 5;
    } catch (const LifecycleError& e) {
        const bool fini = dynamic_cast<const FiniError*>(&e) != nullptr;
        std::cerr << R"({"stage":")" << (fini ? "fini" : "init") << R"(","error":)" << std::quoted(e.what())
                  << R"(,"index":)" << e.index << R"(,"module":)" << e.module
                  << R"(,"entry":)" << e.entry << R"(,"pc":)" << e.pc
                  << R"(,"address":)" << e.address << R"(,"steps":)" << e.steps << "}\n";
        return fini ? 7 : 6;
    } catch (const ElfError& e) {
        std::cerr << R"({"stage":"elf","error":)" << std::quoted(e.what()) << "}\n";
        return 4;
    } catch (const DecodeError& e) {
        std::cerr << R"({"stage":"decode","error":)" << std::quoted(e.what()) << R"(,"offset":)" << e.offset;
        if (!e.module.empty()) std::cerr << R"(,"module":)" << std::quoted(e.module);
        std::cerr << "}\n";
        return 2;
    } catch (const std::exception& e) {
        std::cerr << "{\"error\":" << std::quoted(e.what()) << "}\n";
        return 1;
    }
}
