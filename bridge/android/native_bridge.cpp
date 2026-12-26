#include "jni.hpp"
#include "art_profile.hpp"
#include "members.hpp"
#include "metrics.hpp"
#include "apk.hpp"
#include <native_bridge.h>
#include <android/log.h>
#include <algorithm>
#include <atomic>
#include <limits>
#include <cstdio>
#include <cstring>
#include <fstream>

namespace android {
struct native_bridge_namespace_t {
    std::vector<std::filesystem::path> roots;
};
} // namespace android

namespace {
using namespace ob;
using namespace ob::art;
namespace fs = std::filesystem;
using Namespace = android::native_bridge_namespace_t;

constexpr std::size_t stub_count = 256;
extern "C" Byte ob_art_stubs[];
thread_local char last_error[512]{};
void error(const char* what) noexcept {
    std::snprintf(last_error, sizeof(last_error), "%s", what);
    __android_log_print(ANDROID_LOG_ERROR, "OpenBridge", "%s", last_error);
}
template<class Result, class Callback>
Result checked(Result failure, Callback callback) noexcept {
    try { return callback(); }
    catch (const DecodeError& e) {
        char msg[512];
        std::snprintf(msg, sizeof(msg), "%s at %s text+0x%zx", e.what(), e.module.c_str(), e.offset);
        error(msg);
    }
    catch (const std::exception& e) { error(e.what()); }
    catch (...) { error("unknown native bridge failure"); }
    return failure;
}

// Each library with issued stubs has one permanent gate, stored alongside its
// first slot. A slot is never recycled. The owner can unload only by changing
// zero to closed, so readers never dereference a destroyed binding or DSO.
struct Gate {
    static constexpr unsigned closed = 1u << 31;
    std::atomic<unsigned> readers{};
    bool close() {
        unsigned idle = 0;
        return readers.compare_exchange_strong(idle, closed, std::memory_order_acq_rel);
    }
    struct Lease {
        Gate* gate;
        explicit Lease(Gate* g) : gate(g) {
            if (!gate) throw ElfError("expired JNI trampoline");
            if (gate->readers.fetch_add(1, std::memory_order_acquire) & closed) {
                gate->readers.fetch_sub(1, std::memory_order_release);
                throw ElfError("expired JNI trampoline");
            }
        }
        Lease(const Lease&) = delete;
        ~Lease() { gate->readers.fetch_sub(1, std::memory_order_release); }
    };
};
struct Library {
    void* handle{};
    Gate* gate{};
    fs::path file;
    Namespace* ns;
    unsigned refs = 1;
    JavaHandles handles;
    Metrics metrics;
    GuestProcess process;
    Library(const fs::path& path, Namespace* scope)
        : file(path), ns(scope), process(path, path.parent_path(), false) {}
    ~Library() {
        // ART can drop the entire plugin before individual boot libraries at
        // VM exit. Explicit unload already closes the process in normal use.
        checked(false, [&] {
            if (process.close().closed)
                __android_log_print(ANDROID_LOG_INFO, "OpenBridge", "Released remaining guest process at shutdown");
            return true;
        });
    }
};
struct Binding {
    std::shared_ptr<Library> library;
    Method method;
    GuestProcess::IntegerEntry leaf;
    GeneralPlan plan;
};

GuestProcess::IntegerEntry bind_integer(const Library& lib, const Method& method) {
    if (method.kind != Kind::Regular && method.kind != Kind::Critical) return {};
    if (method.shorty.find_first_not_of("IJ") != std::string::npos) return {};
    // The first two regular JNI registers contain host pointers. These must
    // never be visible to translated code. Narrow inputs can only be read as W.
    unsigned first = method.kind == Kind::Regular ? 2 : 0;
    if (method.shorty.size() - 1 > 6 - first) return {};
    unsigned inputs = 0, wide = 0;
    for (auto ch : std::string_view(method.shorty).substr(1)) {
        inputs |= 1u << first;
        if (ch == 'J') wide |= 1u << first;
        ++first;
    }
    return lib.process.integer_entry(method.address, inputs, wide, call_budget);
}

struct Registry {
    std::mutex lock;
    std::vector<std::unique_ptr<Namespace>> namespaces;
    std::vector<std::shared_ptr<Library>> libraries;
    std::array<std::unique_ptr<Binding>, stub_count> slots;
    std::array<Gate, stub_count> gates{};
    std::array<std::atomic<Gate*>, stub_count> published{};
    std::size_t used{};
    // Opaque IDs and issued trampoline slots are never reused in this VM.
    std::uintptr_t next_handle = 1;
};
Registry& registry() {
    static Registry r;
    return r;
}

struct ThreadMap {
    struct Entry { std::weak_ptr<Library> library; GuestProcess::Thread process_id, id; };
    std::vector<Entry> entries;
    GuestProcess::Thread get(const std::shared_ptr<Library>& lib, bool main = false) {
        // The main thread ID is unique across processes and never recycled.
        const auto owner = lib->process.main_thread();
        for (const auto& item : entries)
            if (item.process_id == owner) return item.id;
        std::erase_if(entries, [](const auto& e) { return e.library.expired(); });
        entries.reserve(entries.size() + 1);
        const auto id = main ? owner : lib->process.attach();
        entries.push_back({lib, owner, id});
        return id;
    }
    ~ThreadMap() {
        for (const auto& item : entries) {
            if (auto lib = item.library.lock(); lib && lib->process.main_thread() != item.id) {
                try { lib->process.detach(item.id); } catch (...) {} // already unloaded
            }
        }
    }
};
thread_local ThreadMap threads;

// A guest root is an extracted directory or one specific ABI in one APK.
// There is no fallback to the host linker or the host filesystem search path.
bool guest_directory(std::string_view dir) {
    while (dir.ends_with('/')) dir.remove_suffix(1);
    if (!dir.starts_with('/') || dir.find("/../") != dir.npos || dir.find("/./") != dir.npos) return false;
    if (dir.find('!') != dir.npos)
        return dir.ends_with(".apk!/lib/arm64-v8a") && dir.find('!') == dir.rfind('!');
    return dir.ends_with("/arm64") || dir.ends_with("/arm64-v8a");
}
fs::path canonical_root(const fs::path& dir) {
    std::error_code ec;
    const auto archive = Apk::archive_path(dir);
    if (archive && (fs::is_symlink(*archive, ec) || !fs::is_regular_file(*archive, ec))) return {};
    auto real = fs::canonical(archive ? *archive : dir, ec);
    if (ec || (!archive && !fs::is_directory(real, ec))) return {};
    if (archive) real += "!/lib/arm64-v8a";
    return guest_directory(real.string()) ? real : fs::path{};
}
template<class F> bool paths(const char* list, F visit) {
    if (!list) return false;
    std::string_view rest(list);
    while (!rest.empty()) {
        const auto end = rest.find(':');
        const auto directory = rest.substr(0, end);
        if (guest_directory(directory) && visit(directory)) return true;
        if (end == rest.npos) break;
        rest.remove_prefix(end + 1);
    }
    return false;
}
bool path_supported(const char* list) {
    return paths(list, [](auto) { return true; });
}
bool supported(const char* name) {
    if (!name) return false;
    return checked(false, [&] {
        const fs::path path(name);
        if (!guest_directory(path.parent_path().string()) || !valid_library_name(path.filename().string())) return false;
        if (const auto apk = Apk::archive_path(path.parent_path()))
            return Apk(*apk).supports(path.filename().string());
        if (!fs::is_regular_file(path) || fs::is_symlink(path)) return false;
        std::array<Byte, 20> header{};
        std::ifstream input(path, std::ios::binary);
        input.read(reinterpret_cast<char*>(header.data()), header.size());
        return input.good() && !std::memcmp(header.data(), "\x7f" "ELF\x02\x01", 6) &&
               header[16] == 3 && header[17] == 0 && header[18] == 183 && header[19] == 0;
    });
}

Namespace* create_namespace(const char*, const char* search, const char* defaults,
                            uint64_t, const char*, Namespace*) {
    return checked<Namespace*>(nullptr, [&] {
        auto ns = std::make_unique<Namespace>();
        auto collect = [&](std::string_view dir) {
            const auto real = canonical_root(dir);
            if (!real.empty() && std::find(ns->roots.begin(), ns->roots.end(), real) == ns->roots.end())
                ns->roots.push_back(real);
            return false;
        };
        paths(search, collect);
        paths(defaults, collect);
        if (ns->roots.empty()) throw ElfError("namespace lacks an ARM64 library directory");
        auto& r = registry();
        std::scoped_lock guard(r.lock);
        if (r.namespaces.size() >= 64) throw ElfError("namespace limit reached");
        r.namespaces.push_back(std::move(ns));
        return r.namespaces.back().get();
    });
}
bool known(const Registry& r, Namespace* ns) {
    return std::any_of(r.namespaces.begin(), r.namespaces.end(), [ns](const auto& p) { return p.get() == ns; });
}

void* load(const char* path, int, Namespace* ns) {
    return checked<void*>(nullptr, [&]() -> void* {
        if (!path) throw ElfError("null native library path");
        auto& r = registry();
        std::scoped_lock guard(r.lock);
        if (ns && !known(r, ns)) throw ElfError("unknown native bridge namespace");
        fs::path target(path);
        if (!valid_library_name(target.filename().string())) throw ElfError("invalid ARM64 library name");
        if (ns && !target.has_parent_path()) {
            for (const auto& root : ns->roots) {
                if (supported((root / target).c_str())) {
                    target = root / target;
                    break;
                }
            }
        }
        if (!guest_directory(target.parent_path().string())) throw ElfError("expected ARM64 library path");
        const auto root = canonical_root(target.parent_path());
        if (root.empty() || (ns && std::find(ns->roots.begin(), ns->roots.end(), root) == ns->roots.end()))
            throw ElfError("library is outside the guest namespace");
        target = root / target.filename();
        if (!Apk::archive_path(root) && !supported(target.c_str()))
            throw ElfError("expected an ARM64 ELF shared library");
        for (auto& lib : r.libraries) {
            if (lib->file == target && lib->ns == ns) {
                if (lib->refs == std::numeric_limits<unsigned>::max()) throw ElfError("library reference overflow");
                ++lib->refs;
                return lib->handle;
            }
        }
        if (r.libraries.size() >= 32) throw ElfError("open library limit reached");
        if (!r.next_handle) throw ElfError("library handle space exhausted");
        auto lib = std::make_shared<Library>(target, ns);
        lib->handle = reinterpret_cast<void*>(r.next_handle++);
        threads.get(lib, true);
        const auto stats = lib->process.stats();
        const auto name = target.filename().string();
        const bool apk = Apk::archive_path(root).has_value();
        lib->metrics.start(lib->process, stats, name, apk);
        r.libraries.push_back(lib);
        __android_log_print(ANDROID_LOG_INFO, "OpenBridge", "ARM64 loaded %s, x86_64 JIT %zu bytes, source=%s",
                            name.c_str(), stats.code_bytes, apk ? "apk" : "file");
        return lib->handle;
    });
}

int unload(void* handle) {
    return checked(-1, [&] {
        auto& r = registry();
        std::scoped_lock guard(r.lock);
        const auto it = std::find_if(r.libraries.begin(), r.libraries.end(),
                                     [handle](const auto& item) { return item->handle == handle; });
        if (it == r.libraries.end()) throw ElfError("unknown native bridge library");
        if ((*it)->refs > 1) { --(*it)->refs; return 0; }
        auto* gate = (*it)->gate;
        if (gate && !gate->close()) throw ElfError("library has active calls");
        try {
            (*it)->process.close();
        } catch (...) {
            if (gate) gate->readers.fetch_and(~Gate::closed, std::memory_order_release);
            throw;
        }
        (*it)->handles.release();
        for (auto& slot : r.slots)
            if (slot && slot->library == *it) slot.reset();
        r.libraries.erase(it);
        return 0;
    });
}
void* bind_slot(Registry& r, const std::shared_ptr<Library>& library, Method method) {
    validate(method);
    for (std::size_t i = 0; i < r.used; ++i) {
        const auto& slot = r.slots[i];
        if (slot && slot->library == library && slot->method.address == method.address &&
            slot->method.registered == method.registered && slot->method.shorty == method.shorty &&
            slot->method.kind == method.kind)
            return ob_art_stubs + i * 16;
    }
    if (r.used == stub_count) throw ElfError("trampoline capacity exceeded");
    const auto leaf = bind_integer(*library, method);
    GeneralPlan plan;
#ifndef OB_DISABLE_JNI_GENERAL
    plan = GeneralPlan::bind(method);
#endif
    r.slots[r.used] = std::make_unique<Binding>(Binding{library, std::move(method), leaf, plan});
    if (!library->gate) library->gate = &r.gates[r.used];
    r.published[r.used].store(library->gate, std::memory_order_release);
    return ob_art_stubs + r.used++ * 16;
}

Kind call_kind(android::JNICallType type) {
    if (type == android::kJNICallTypeRegular) return Kind::Regular;
    if (type == android::kJNICallTypeCriticalNative) return Kind::Critical;
    throw AbiError("unknown JNI call type");
}
std::string signature(const char* shorty, uint32_t length) {
    if (!shorty || length >= CallFrame::max_arguments) throw AbiError("invalid JNI shorty");
    return std::string(shorty, length ? length : strnlen(shorty, CallFrame::max_arguments));
}
void* trampoline(void* handle, const char* name, const char* shorty, uint32_t length,
                 android::JNICallType type) {
    return checked<void*>(nullptr, [&]() -> void* {
        auto& r = registry();
        std::scoped_lock guard(r.lock);
        const auto it = std::find_if(r.libraries.begin(), r.libraries.end(),
                                     [handle](const auto& item) { return item->handle == handle; });
        if (!name || it == r.libraries.end()) throw ElfError("invalid native bridge lookup");
        const auto& exports = (*it)->process.image().root().exports();
        auto found = exports.find(name);
        if (found == exports.end()) return nullptr;
        Method method{name, "", call_kind(type)};
        if (method.name == "JNI_OnLoad") method = {name, "I", Kind::Load};
        else if (method.name == "JNI_OnUnload") method = {name, "V", Kind::Unload};
        else method.shorty = signature(shorty, length);
        method.address = found->second.address;
        return bind_slot(r, *it, std::move(method));
    });
}

const Binding* registered(const Registry& r, const void* ptr) {
    const auto offset = reinterpret_cast<std::uintptr_t>(ptr) - reinterpret_cast<std::uintptr_t>(ob_art_stubs);
    if ((offset & 15) || offset / 16 >= r.used) return nullptr;
    const auto& slot = r.slots[offset / 16];
    return slot && slot->method.registered ? slot.get() : nullptr;
}
bool is_registered(const void* ptr) {
    return checked(false, [&] {
        auto& r = registry();
        std::scoped_lock guard(r.lock);
        return registered(r, ptr) != nullptr;
    });
}
void* from_pointer(const void* ptr, const char* shorty, uint32_t length, android::JNICallType type) {
    return checked<void*>(nullptr, [&] {
        auto& r = registry();
        std::scoped_lock guard(r.lock);
        const auto* binding = registered(r, ptr);
        if (!binding || signature(shorty, length) != binding->method.shorty)
            throw AbiError("unregistered JNI target or signature mismatch");
        auto method = binding->method;
        method.kind = call_kind(type);
        return bind_slot(r, binding->library, std::move(method));
    });
}
} // namespace

void* ob::art::register_target(GuestProcess& process, Method method) {
    if (!process.executable(method.address)) throw AbiError("JNI target outside guest text");
    auto& r = registry();
    std::scoped_lock guard(r.lock);
    const auto it = std::find_if(r.libraries.begin(), r.libraries.end(),
                                 [&](const auto& lib) { return &lib->process == &process; });
    if (it == r.libraries.end()) throw AbiError("JNI registration on unloaded library");
    method.registered = true;
    return bind_slot(r, *it, std::move(method));
}

extern "C" ob::U64 ob_art_enter(unsigned index, const HostArgs* host) noexcept {
    OB_SAMPLE_CALL(index);
    Kind kind = Kind::Critical;
    try {
        auto& r = registry();
        if (index >= stub_count) throw ElfError("invalid JNI trampoline");
        Gate::Lease lease(r.published[index].load(std::memory_order_acquire));
        const auto& binding = r.slots[index];
        kind = binding->method.kind;
        const auto& lib = binding->library;
        const auto thread = threads.get(lib);
        OB_SAMPLE_POINT(Dispatch);
        U64 value;
        if (binding->leaf && lib->process.try_integer(thread, binding->leaf, host->gpr, value))
            return binding->method.shorty.front() == 'I' ? U64(static_cast<jint>(value)) : value;
        return ob::art::invoke(lib->process, lib->handles, thread, binding->method, binding->plan, *host);
    } catch (const std::exception& e) { error(e.what()); }
    catch (...) { error("unexpected JNI dispatcher error"); }
    if (kind == Kind::Regular) {
        auto* env = reinterpret_cast<JNIEnv*>(host->gpr[0]);
        if (env && !env->ExceptionCheck()) {
            auto cls = env->FindClass("java/lang/IllegalStateException");
            if (cls) env->ThrowNew(cls, last_error);
        }
    }
    return kind == Kind::Load ? U64(JNI_ERR) : 0;
}

extern "C" {
__attribute__((visibility("default"))) android::NativeBridgeCallbacks NativeBridgeItf = {
    .version = 8,
    .initialize = [](const android::NativeBridgeRuntimeCallbacks*, const char*, const char* isa) {
        __android_log_print(ANDROID_LOG_INFO, "OpenBridge", "NativeBridgeItf v8 initialized, ISA=%s",
                            isa ? isa : "ART test");
        return true;
    },
    .loadLibrary = [](const char* path, int flags) { return load(path, flags, nullptr); },
    .getTrampoline = [](void* handle, const char* name, const char* shorty, uint32_t length) {
        return trampoline(handle, name, shorty, length, android::kJNICallTypeRegular);
    },
    .isSupported = supported,
    .getAppEnv = [](const char*) -> const android::NativeBridgeRuntimeValues* { return nullptr; },
    .isCompatibleWith = [](uint32_t version) { return version >= 1 && version <= 8; },
    .getSignalHandler = [](int) -> android::NativeBridgeSignalHandlerFn { return nullptr; },
    .unloadLibrary = unload,
    .getError = []() -> const char* { return last_error; },
    .isPathSupported = path_supported,
    .unused_initAnonymousNamespace = nullptr,
    .createNamespace = create_namespace,
    .linkNamespaces = [](Namespace* from, Namespace* to, const char*) {
        // No host libraries are imported. AOSP links its default (null)
        // namespace when creating a bridged app classloader.
        auto& r = registry();
        std::scoped_lock guard(r.lock);
        return known(r, from) && !to;
    },
    .loadLibraryExt = load,
    .getVendorNamespace = []() -> Namespace* { return nullptr; },
    .getExportedNamespace = [](const char*) -> Namespace* { return nullptr; },
    .preZygoteFork = []() {},
    .getTrampolineWithJNICallType = trampoline,
    .getTrampolineForFunctionPointer = from_pointer,
    .isNativeBridgeFunctionPointer = is_registered,
};
}
