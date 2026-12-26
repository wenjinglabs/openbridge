#include "elf.hpp"
#include "apk.hpp"
#include "call.hpp"
#include "runtime.hpp"
#include <algorithm>
#include <atomic>
#include <cstring>
#include <fstream>
#include <random>
#include <set>

namespace ob {
namespace {
namespace fs = std::filesystem;
constexpr std::size_t max_modules = 8;
std::atomic<U64> next_image{1};

std::vector<Byte> read_module(const fs::path& path) {
    std::error_code ec;
    if (!fs::is_regular_file(path, ec)) throw ElfError("module file unavailable");
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    const auto length = input.tellg();
    if (!input || length <= 0 || static_cast<U64>(length) > ElfImage::limit)
        throw ElfError("invalid ELF file size");
    std::vector<Byte> bytes(static_cast<std::size_t>(length));
    input.seekg(0);
    if (!input.read(reinterpret_cast<char*>(bytes.data()), length)) throw ElfError("short ELF read");
    return bytes;
}

fs::path dependency_file(const fs::path& dir, const std::string& name) {
    if (dir.empty()) throw ElfError("DT_NEEDED requires --lib-dir");
    std::error_code ec;
    const auto root = fs::canonical(dir, ec);
    if (ec || !fs::is_directory(root, ec)) throw ElfError("invalid library directory");
    const auto file = root / name;
    if (fs::is_symlink(file, ec)) throw ElfError("dependency symlink rejected");
    const auto resolved = fs::canonical(file, ec);
    if (ec) throw ElfError("missing dependency: " + name);
    if (resolved.parent_path() != root) throw ElfError("dependency outside library directory");
    return resolved;
}
} // namespace

void LinkedImage::load(const fs::path& root_path, const fs::path& directory) {
    // Never expose partially bound GOTs. Existing sessions retain their own state.
    std::optional<Apk> archive;
    if (const auto apk = Apk::archive_path(root_path.parent_path())) {
        if (!directory.empty() && directory != root_path.parent_path())
            throw ElfError("APK dependencies must share the same archive");
        if (!valid_library_name(root_path.filename().string())) throw ElfError("invalid APK library name");
        archive.emplace(*apk);
    }
    std::vector<ElfImage> staged;
    staged.reserve(max_modules);
    std::vector<Binding> bindings;
    runtime::Imports runtime_mask;
    std::vector<std::size_t> postorder;
    std::map<std::string, std::size_t> known;
    std::set<std::size_t> visiting;
    std::vector<std::set<std::size_t>> scope(max_modules);
    auto visit = [&](auto&& self, const fs::path& file, const std::string& expected) -> std::size_t {
        const auto index = staged.size();
        if (index >= max_modules) throw ElfError("too many linked modules");
        {
            auto bytes = archive ? archive->read(file.filename().string()) : read_module(file);
            staged.push_back(ElfImage(bytes, ElfImage::bias + index * ElfImage::limit));
        }
        const auto& module = staged[index];
        if (runtime::library(module.soname_)) throw ElfError("reserved system SONAME");
        if (!expected.empty() && module.soname_ != expected)
            throw ElfError("dependency SONAME mismatch: " + expected);
        if (!module.soname_.empty() && !known.emplace(module.soname_, index).second)
            throw ElfError("duplicate SONAME");
        visiting.insert(index);
        for (const auto& name : module.needed_) {
            if (!valid_library_name(name)) throw ElfError("invalid dependency name");
            if (runtime::library(name)) continue;
            auto existing = known.find(name);
            const auto child = existing == known.end() ?
                self(self, archive ? fs::path(name) : dependency_file(directory, name), name) : existing->second;
            if (visiting.contains(child)) throw ElfError("dependency cycle: " + name);
            scope[index].insert(child);
            scope[index].insert(scope[child].begin(), scope[child].end());
        }
        visiting.erase(index);
        postorder.push_back(index);
        return index;
    };
    visit(visit, root_path, {});

    // Static TLS is laid out once per graph. Each Machine owns its bytes.
    // The first 64 bytes belong to the thread control block.
    U64 cursor = thread_base + 64;
    bool needs_resolver = false;
    for (auto& module : staged) {
        auto& tls = module.tls_;
        if (!tls.size) continue;
        tls.base = cursor + ((tls.init_address - cursor) & (tls.alignment - 1));
        cursor = tls.base + tls.size;
        if (cursor > ElfImage::bias) throw ElfError("static TLS exceeds guest arena");
    }

    // Resolve only against reachable dependencies. No process-global lookup,
    // symbol interposition or host dynamic linker. An absent unversioned
    // weak NOTYPE probe can only resolve to a null GLOB_DAT pointer.
    for (std::size_t i = 0; i < staged.size(); ++i) {
        auto& owner = staged[i];
        struct Resolution { std::size_t provider; U64 address, size; };
        std::vector<Resolution> resolved(owner.symbols_.size());
        for (std::size_t k = 1; k < owner.symbols_.size(); ++k) {
            auto& sym = owner.symbols_[k];
            if (!sym.type && !sym.weak_untyped) continue;
            auto lookup = [&](std::size_t candidate) {
                const auto& module = staged[candidate];
                ElfImage::Symbol symbol;
                if (sym.type == stt_tls) {
                    const auto& tls = module.tls_;
                    const auto match = tls.variables.find(sym.name);
                    if (match == tls.variables.end()) return;
                    symbol = {tls.base + match->second.offset, match->second.size};
                } else {
                    const auto& table = sym.type == 2 || (sym.weak_untyped && module.exports_.contains(sym.name))
                        ? module.exports_ : module.objects_;
                    const auto match = table.find(sym.name);
                    if (match == table.end()) return;
                    symbol = match->second;
                }
                if (resolved[k].address) throw ElfError("ambiguous symbol: " + sym.name);
                resolved[k] = {candidate, symbol.address, symbol.size};
            };
            if (!sym.library.empty()) {
                const auto address = runtime::resolve(sym.library, sym.version, sym.name);
                if (sym.type != 2 || !address)
                    throw ElfError("unsupported import: " + sym.library + "/" + sym.name + "@" + sym.version);
                resolved[k] = {max_modules, address, 4};
            } else if (sym.defined) lookup(i);
            else {
                for (auto dep : scope[i]) lookup(dep);
                // NDK liblog exports unversioned functions. Match only a
                // declared system dependency, never a host process symbol.
                if (sym.type == 2) for (const auto& library : owner.needed_) {
                    if (!runtime::library(library)) continue;
                    const auto address = runtime::resolve(library, {}, sym.name);
                    if (!address) continue;
                    if (resolved[k].address) throw ElfError("ambiguous symbol: " + sym.name);
                    sym.library = library;
                    resolved[k] = {max_modules, address, 4};
                }
            }
            if (!resolved[k].address && sym.weak_untyped) resolved[k] = {max_modules, 0, 1};
            else if (!resolved[k].address) throw ElfError("unresolved symbol: " + sym.name);
        }
        for (const auto& r : owner.pending_) {
            auto target = r.index ? resolved[r.index] : Resolution{i, owner.tls_.base, owner.tls_.size};
            if (r.addend >= target.size) throw ElfError("relocation addend outside symbol");
            target.address += r.addend;
            U64 words[2] = {target.address, 0};
            std::size_t length = sizeof(U64);
            if (r.kind == r_tls_tprel) words[0] -= thread_base;
            if (r.kind == r_tlsdesc) {
                words[0] = tls_resolver;
                words[1] = target.address - thread_base;
                length = sizeof(words);
                needs_resolver = true;
            }
            bool patched = false;
            for (auto& region : owner.segments_) {
                const auto off = r.slot - region.base;
                if (!region.writable || off > region.bytes.size() || region.bytes.size() - off < length) continue;
                std::memcpy(region.bytes.data() + off, words, length);
                patched = true;
                break;
            }
            if (!patched) throw ElfError("unmapped relocation slot");
            const auto& symbol = owner.symbols_[r.index];
            if (!symbol.library.empty()) runtime_mask.set(runtime::slot(target.address));
            bindings.push_back({i, target.provider, symbol.name, r.kind, r.slot, target.address,
                                symbol.library, symbol.version});
        }
    }
    // Freeze both plans only after all relative and named slots
    // have been bound. Never interpret an unrelocated file offset as a PC.
    std::vector<Hook> constructors, destructors;
    auto append = [&](std::size_t i, const ElfImage::Hooks& hooks, std::vector<Hook>& plan, bool fini) {
        const auto& module = staged[i];
        if (hooks.single) plan.push_back({i, hooks.single, 0});
        if (!hooks.size) return;
        const auto& data = module.segments_;
        const auto region = std::find_if(data.begin(), data.end(), [&](const Region& r) {
            return r.view().size() >= hooks.size &&
                   hooks.array - r.base <= r.view().size() - hooks.size;
        });
        if (region == data.end()) throw ElfError(fini ? "unmapped DT_FINI_ARRAY" : "unmapped DT_INIT_ARRAY");
        for (U64 off = 0; off < hooks.size; off += 8) {
            const U64 slot = hooks.array + off;
            U64 address;
            std::memcpy(&address, region->view().data() + (slot - region->base), 8);
            if (!address || address == ~U64(0)) continue;
            auto in_text = [&](std::size_t index) {
                const auto& target = staged[index];
                return address - target.text_address_ < target.text_bytes();
            };
            if ((address & 3) || (!in_text(i) && !std::any_of(scope[i].begin(), scope[i].end(), in_text)))
                throw ElfError(fini ? "DT_FINI_ARRAY target outside reachable aligned text" :
                                      "DT_INIT_ARRAY target outside reachable aligned text");
            plan.push_back({i, address, slot});
        }
    };
    for (const auto i : postorder) {
        append(i, staged[i].init_, constructors, false);
        append(i, staged[i].fini_, destructors, true);
    }
    // Reverse both dependency order and each DSO's array, leaving DT_FINI last.
    std::reverse(destructors.begin(), destructors.end());
    U64 guard = 0;
    if (runtime::needs_stack_guard(runtime_mask)) {
        // One value per linked guest image, with a private slot in each TCB.
        // Generate it before committing a new image, so failures preserve the old one.
        std::random_device random;
        guard = std::uniform_int_distribution<U64>(1, ~U64(0))(random);
    }
    const auto image_id = next_image.fetch_add(1, std::memory_order_relaxed);
    properties_ = runtime::make_properties(runtime_mask, image_id);
    stack_guard_ = guard;
    needs_resolver_ = needs_resolver;
    runtime_mask_ = runtime_mask;
    destructors_.swap(destructors);
    image_id_ = image_id;
    constructors_.swap(constructors);
    modules_.swap(staged);
    bindings_.swap(bindings);
}

Execution LinkedImage::decode(bool page_all) const {
    if (modules_.empty()) throw ElfError("no linked image");
    Execution code;
    for (const auto& module : modules_) {
        try {
            if (page_all || module.text_bytes() > max_program_words * sizeof(Word))
                code.add_image(module.text_, module.text_address());
            else code.add(module.text(), module.text_address());
        }
        catch (DecodeError& error) {
            error.module = module.soname();
            throw;
        }
    }
    if (needs_resolver_) {
        // Static TLSDESC resolver: ldr x0, [x0, #8]; ret. Execute inside
        // the guest so both engines enforce permissions and count its steps.
        constexpr Word resolver[] = {0xf9400400, 0xd65f03c0};
        code.add(resolver, tls_resolver);
    }
    code.image_id_ = image_id_;
    code.runtime_mask_ = runtime_mask_;
    code.properties_ = properties_;
    return code;
}

template<class Error>
static void run_hooks(Machine& work, const Execution& code, const std::vector<LinkedImage::Hook>& hooks) {
    const U64 budget = work.remaining;
    for (unsigned r = 18; r <= 29; ++r) work.x[r] = 0xaac0000000000000ULL + r;
    for (unsigned r = 8; r <= 15; ++r) work.v[r].lo = 0x40c0000000000000ULL + r;
    Machine expected = work;
    for (std::size_t i = 0; i < hooks.size(); ++i) {
        const auto& hook = hooks[i];
        expected.pc = work.pc = hook.address;
        const auto frame = CallFrame::prepare(work, {}, AbiType::Void);
        CallFrame::prepare(expected, {}, AbiType::Void);
        code.interpret(expected);
        code.run(work);
        if (work != expected) throw std::runtime_error("hook interpreter and JIT disagree");
        try { frame.result(work); }
        catch (const AbiError& error) {
            throw Error(error.what(), i, hook.module, hook.address, work, budget);
        }
    }
}

void LinkedImage::initialize(Machine& state, std::string_view name) const {
    Execution code;
    if (!constructors_.empty() && state.image_id != image_id_) {
        code = decode();
        code.compile();
    }
    initialize(state, name, code);
}

void LinkedImage::initialize(Machine& state, std::string_view name, const Execution& code) const {
    if (modules_.empty()) throw ElfError("no linked image");
    const auto entry = root().exports_.find(name);
    if (entry == root().exports_.end()) throw ElfError("exported function not found");
    begin(state, code);
    state.pc = entry->second.address;
}

void LinkedImage::begin(Machine& state, const Execution& code) const {
    if (modules_.empty()) throw ElfError("no linked image");
    if (code.image_id_ && code.image_id_ != image_id_) throw ElfError("execution belongs to another image");
    if (state.image_id != image_id_) {
        if (state.pending_fini) throw ElfError("close the current session before replacing it");
        if (!constructors_.empty() && (code.image_id_ != image_id_ || !code.compiled()))
            throw ElfError("constructors require compiled image code");
        // A separate startup stack and register file keep export arguments
        // private. Only guest module pages and consumed budget are committed.
        Machine work;
        work.image_id = image_id_;
        work.remaining = state.remaining;
        for (const auto& module : modules_)
            work.regions.insert(work.regions.end(), module.segments_.begin(), module.segments_.end());
        work.tp = thread_base;
        for (auto& block : make_tls(work.tp)) work.regions.push_back(std::move(block));
        if (!constructors_.empty()) run_hooks<InitError>(work, code, constructors_);
        state.tp = work.tp;
        state.pending_fini = !destructors_.empty();
        state.regions.swap(work.regions);
        state.finalizers.swap(work.finalizers);
        state.heap = std::move(work.heap);
        state.remaining = work.remaining;
        state.image_id = image_id_;
    }
}

std::vector<Region> LinkedImage::make_tls(U64 tp) const {
    std::vector<Region> result;
    if (stack_guard_) {
        Region guard{tp + runtime::guard_offset, false, std::vector<Byte>(sizeof(U64))};
        guard.is_tls = true;
        std::memcpy(guard.bytes.data(), &stack_guard_, sizeof(stack_guard_));
        result.push_back(std::move(guard));
    }
    if (runtime::needs_errno(runtime_mask_)) {
        Region error{tp + runtime::error_offset, true, std::vector<Byte>(sizeof(Word))};
        error.is_tls = true;
        result.push_back(std::move(error));
    }
    for (const auto& module : modules_) {
        const auto& tls = module.tls_;
        if (!tls.size) continue;
        Region block{tp + (tls.base - thread_base), true, std::vector<Byte>(tls.size)};
        block.is_tls = true;
        if (tls.file_size) {
            // Copy the relocated template, never the adjacent .tbss bytes.
            const auto& pages = module.segments_;
            auto src = std::find_if(pages.begin(), pages.end(), [&](const Region& r) {
                return tls.file_size <= r.view().size() &&
                       tls.init_address - r.base <= r.view().size() - tls.file_size;
            });
            if (src == pages.end()) throw ElfError("missing TLS initialization template");
            std::memcpy(block.bytes.data(), src->view().data() + (tls.init_address - src->base), tls.file_size);
        }
        result.push_back(std::move(block));
    }
    return result;
}

std::span<Byte> LinkedImage::tls_variable(Machine& state, std::size_t module, std::string_view name) const {
    return tls_at(state, state.tp, module, name);
}

std::span<Byte> LinkedImage::tls_at(Machine& state, U64 tp, std::size_t module, std::string_view name) const {
    if (!image_id_ || state.image_id != image_id_ || module >= modules_.size())
        throw ElfError("TLS access requires a live module in this session");
    const auto& tls = modules_[module].tls_;
    const auto it = tls.variables.find(name);
    if (it == tls.variables.end()) throw ElfError("TLS variable not found");
    for (auto& region : state.regions) {
        if (region.is_tls && region.base == tp + (tls.base - thread_base) && region.bytes.size() == tls.size)
            return std::span<Byte>(region.bytes).subspan(it->second.offset, it->second.size);
    }
    throw ElfError("missing TLS block");
}

LinkedImage::CloseResult LinkedImage::close(Machine& state, const Execution& code, bool snapshot) const {
    if (!state.image_id) return {};
    if (state.image_id != image_id_ || code.image_id_ != image_id_ || !code.compiled())
        throw ElfError("close requires the original image and compiled code");
    if (state.fault != Fault::None) throw ElfError("cannot close a faulted session");
    CloseResult result;
    if (!destructors_.empty()) {
        // Stage all guest-visible writes so a failed close can be retried.
        Machine work;
        work.image_id = image_id_;
        work.remaining = state.remaining;
        work.regions = state.regions;
        work.finalizers = state.finalizers;
        work.heap = state.heap;
        work.tp = state.tp;
        work.data = state.data;
        work.data_size = state.data_size;
        work.readonly = state.readonly;
        run_hooks<FiniError>(work, code, destructors_);
        if (snapshot)
            for (auto& region : work.regions)
                if (region.writable) result.final_regions.push_back(std::move(region));
        result.steps = state.remaining - work.remaining;
        state.remaining = work.remaining;
        state.data = work.data;
    }
    std::vector<Region>{}.swap(state.regions);
    std::vector<Machine::Finalizer>{}.swap(state.finalizers);
    state.heap = {};
    state.image_id = 0;
    state.tp = 0;
    state.pending_fini = false;
    state.pc = exit_pc;
    result.closed = true;
    return result;
}
} // namespace ob
