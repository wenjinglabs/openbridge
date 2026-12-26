#include <native_bridge.h>
#include <jni.h>
#include <dlfcn.h>
#include <atomic>
#include <algorithm>
#include <array>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
#include <cstdio>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {
void check(bool ok, const char* detail) {
    if (!ok) throw std::runtime_error(detail);
}
using Int = std::int64_t;
using Add = Int (*)(Int);
using Read = Int (*)();
using Many = Int (*)(Int, Int, Int, Int, Int, Int, Int, Int, Int, Int);
using Mixed = double (*)(double, std::int32_t, float);
using Unary = std::uint32_t (*)(std::uint32_t);
using Difference = std::uint32_t (*)(JNIEnv*, jclass, std::uint32_t, std::uint32_t);
using Widen = Int (*)(JNIEnv*, jclass, std::int32_t, Int);
using Echo = jobject (*)(JNIEnv*, jclass, jobject);
using Version = jint (*)(JNIEnv*, jclass);
Unary nested_increment;
std::atomic<bool> entered{}, resume{};
jint callback(JNIEnv*) {
    // Keep the outer lease live across both a reentrant call and an unload.
    const auto value = nested_increment(42);
    entered = true;
    while (!resume) std::this_thread::yield();
    return jint(value);
}

// Inspect the plugin through its per-library report format.
// This test runs on the Android 16 reference AVD.
std::vector<std::uint64_t> reports() {
    std::vector<std::uint64_t> calls;
    auto dir = opendir("/proc/self/fd");
    check(dir != nullptr, "cannot enumerate reports");
    while (auto item = readdir(dir)) {
        char target[128]{};
        auto length = readlinkat(dirfd(dir), item->d_name, target, sizeof(target) - 1);
        if (length < 0 || std::strcmp(target, "/memfd:openbridge-metrics-v1 (deleted)")) continue;
        auto fd = std::stoi(item->d_name);
        std::array<std::uint64_t, 512> page{};
        check(pread(fd, page.data(), sizeof(page), 0) == sizeof(page), "partial report");
        const auto seals = fcntl(fd, F_GET_SEALS);
        const int fixed = F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL;
        check(seals >= 0 && (seals & fixed) == fixed && (fcntl(fd, F_GETFD) & FD_CLOEXEC),
              "report must be fixed size and close on exec");
        check(!std::memcmp(page.data(), "OBSTAT01", 8) && page[3] == static_cast<unsigned>(getpid()) &&
              page[6] == 1 && page[16] && page[16] == page[31] && page[19] == 1 &&
              !std::memcmp(page.data() + 32, "libobcritical.so", sizeof("libobcritical.so")), "invalid live report");
        calls.push_back(page[17]);
    }
    closedir(dir);
    std::sort(calls.begin(), calls.end());
    return calls;
}

void test(android::NativeBridgeCallbacks& api, const char* dir) {
    check(api.version == 8 && api.isCompatibleWith(8) && !api.isCompatibleWith(9), "interface version");
    check(api.initialize(nullptr, nullptr, "arm64"), "initialize");
    const auto file = std::string(dir) + "/libobcritical.so";
    check(api.isSupported(file.c_str()) && api.isPathSupported(dir) && !api.isPathSupported("/system/lib64"),
          "guest path");
    auto ns = api.createNamespace("probe", dir, nullptr, 0, nullptr, nullptr);
    auto alt = api.createNamespace("isolated", nullptr, dir, 0, nullptr, nullptr);
    check(ns && alt && ns != alt && api.linkNamespaces(ns, nullptr, "libc.so"), "namespaces");
    check(!api.linkNamespaces(ns, alt, "libobcritical.so"), "cross-namespace visibility");
    auto open = [&] { return api.loadLibraryExt(file.c_str(), RTLD_NOW, ns); };
    auto lib = open();
    check(lib && api.loadLibraryExt("libobcritical.so", RTLD_NOW, ns) == lib, "library references");
    auto other = api.loadLibraryExt(file.c_str(), RTLD_NOW, alt);
    check(other && other != lib, "separate classloader namespaces");
    check(reports() == std::vector<std::uint64_t>{0, 0}, "duplicate or missing report at load");
    auto method = [&](void* h, const char* name, const char* shorty) {
        return api.getTrampolineWithJNICallType(h, name, shorty,
                    static_cast<uint32_t>(std::char_traits<char>::length(shorty)), android::kJNICallTypeCriticalNative);
    };
    const auto add = reinterpret_cast<Add>(method(lib, "accumulate", "JJ"));
    const auto current = reinterpret_cast<Read>(method(lib, "current", "J"));
    const auto second = reinterpret_cast<Read>(method(other, "current", "J"));
    const auto mixed = reinterpret_cast<Mixed>(method(lib, "combine", "DDIF"));
    const auto many = reinterpret_cast<Many>(method(lib, "many", "JJJJJJJJJJJ"));
    check(add && current && second && mixed && many, "critical entry");
    check(method(lib, "accumulate", "JJ") == reinterpret_cast<void*>(add), "duplicate trampoline");
    check(!method(lib, "missing", "I") && !method(lib, "current", "L") &&
          !method(lib, "current", "IV") && !method(lib, "current", "?"), "bad critical method");
    check(!api.isNativeBridgeFunctionPointer(reinterpret_cast<void*>(add)) &&
          !api.getTrampolineForFunctionPointer(nullptr, "I", 1, android::kJNICallTypeRegular),
          "invalid function pointer");
    check(mixed(0.25, -3, 2.0f) == 5.25, "FP bridge");
    check(many(10000000000L, 2, 3, 4, 5, 6, 7, 8, 9, 10) == 9999999994L, "spill bridge");
    check(current() == 12 && add(7) == 12 && current() == 19 && second() == 12, "namespace isolation");
    std::atomic<unsigned> failures{};
    for (int round = 0; round < 12; ++round) {
        std::vector<std::thread> workers;
        for (int i = 0; i < 4; ++i) {
            workers.emplace_back([&] {
                for (int n = 1; n <= 25; ++n)
                    if (add(1) != 5 + n) ++failures;
            });
        }
        for (auto& worker : workers) worker.join();
    }
    check(!failures && current() == 1219 && add(0) == 12, "worker TLS lifecycle");
    check(reports() == std::vector<std::uint64_t>{1, 1207}, "call counter or worker detach");
    check(!api.unloadLibrary(other) && !api.unloadLibrary(lib) && current() == 1219, "reference count");
    check(reports() == std::vector<std::uint64_t>{1208}, "released a shared report or kept a stale report");
    check(!api.unloadLibrary(lib) && !method(lib, "current", "J") && api.unloadLibrary(lib) != 0, "stale handle");
    check(current() == 0 && std::string(api.getError()).find("expired") != std::string::npos, "expired trampoline");
    auto reopened = open();
    check(reopened && reopened != lib && !method(lib, "current", "J"), "reused stale handle");
    const auto fresh = reinterpret_cast<Read>(method(reopened, "current", "J"));
    check(fresh && fresh != current && fresh() == 12 && current() == 0, "reused trampoline");
    check(!api.unloadLibrary(reopened), "final close");
    auto active = open();
    auto regular = [&](const char* name, const char* shorty) {
        return api.getTrampolineWithJNICallType(active, name, shorty,
                    static_cast<uint32_t>(std::strlen(shorty)), android::kJNICallTypeRegular);
    };
    nested_increment = reinterpret_cast<Unary>(method(active, "increment", "II"));
    auto dec = reinterpret_cast<Unary>(method(active, "decrement", "II"));
    auto diff = reinterpret_cast<Difference>(regular("difference", "III"));
    auto widen = reinterpret_cast<Widen>(regular("widen", "JIJ"));
    auto echo = reinterpret_cast<Echo>(regular("echo", "LL"));
    auto version = reinterpret_cast<Version>(regular("version", "I"));
    check(active && nested_increment && dec && diff && widen && echo && version, "register bindings");
    JNINativeInterface callbacks{};
    callbacks.ExceptionCheck = [](JNIEnv*) -> jboolean { return JNI_FALSE; };
    callbacks.GetVersion = callback;
    JNIEnv env{&callbacks};
    auto object = reinterpret_cast<jobject>(&env);
    check(nested_increment(0xffffffffu) == 0 && dec(0) == 0xffffffffu, "same signature methods");
    check(diff(&env, nullptr, 3, 42) == 0xffffffd9 && widen(&env, nullptr, -23, 0x100000000) == 0xffffffe9,
          "narrow JNI arguments");
    check(echo(&env, nullptr, object) == object && !echo(&env, nullptr, nullptr), "object marshaling");
    check(reports() == std::vector<std::uint64_t>{6}, "register entry call accounting");
    entered = resume = false;
    std::atomic<bool> finished{};
    jint answer{};
    std::thread caller([&] { answer = version(&env, nullptr); finished = true; });
    while (!entered && !finished) std::this_thread::yield();
    const auto status = api.unloadLibrary(active);
    resume = true;
    caller.join();
    check(status != 0 && answer == 43 && nested_increment(1) == 2, "unload during callback");
    check(reports() == std::vector<std::uint64_t>{8}, "nested call counted twice");
    check(!api.unloadLibrary(active) && nested_increment(4) == 0 && dec(4) == 0, "closed register entry");
    std::puts("PASS: integer plans, object tokens, nested JNI, live unload rejection and stale stubs");
    for (unsigned n = 0; n < 32; ++n) {
        const auto h = open();
        check(h && h != lib && !api.unloadLibrary(h), "repeat load or close");
    }
    check(reports().empty(), "leaked metrics descriptor");
    std::puts("PASS: two independent OpenBridge reports, call counts, fixed size and 32 reloads");
}
} // namespace

int main(int argc, char** argv) try {
    check(argc == 3, "expected path to bridge and guest directory");
    void* plugin = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!plugin) throw std::runtime_error(dlerror());
    auto* api = static_cast<android::NativeBridgeCallbacks*>(dlsym(plugin, "NativeBridgeItf"));
    check(api != nullptr, "missing NativeBridgeItf");
    test(*api, argv[2]);
    check(!dlclose(plugin), "dlclose bridge");
    std::puts("PASS: NativeBridgeItf v8, critical calls, namespaces, 1200 worker calls, stale handles, reload");
    return 0;
} catch (const std::exception& failure) {
    std::fprintf(stderr, "NativeBridgeItf lifecycle failed: %s\n", failure.what());
    return 1;
}
