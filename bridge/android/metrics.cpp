#include "metrics.hpp"
#include <atomic>
#include <cstddef>
#include <cstring>
#include <cstdio>
#include <dlfcn.h>
#include <fcntl.h>
#include <linux/memfd.h>
#include <new>
#include <sys/mman.h>
#include <unistd.h>

namespace ob::art {
// Wire format OBSTAT01, little endian, also decoded by tools/bridge_ops.py.
// Only fixed-width counts and library names, no pointers or guest payload.
struct alignas(64) Metrics::Page {
    char magic[8];
    char version[16];
    U64 pid, graph, flags, modules, text, generated, mapped, decoded, entries, blocks;
    U64 immutable, shared, tls;
    GuestProcess::Counters data;
    char names[8][129];
    char reserved[56];
    GuestProcess::PageCounters paging;
    char padding[2624];
};

// Only the optional cache command accepts new writers. The runtime never
// treats fields in the report as input, even on older kernels without the
// future-write seal.
static void* map_shared(const char* name, std::size_t bytes, int& result, bool input) {
    // The plugin still targets API 29. Bionic added memfd_create at API 30.
    using Create = int (*)(const char*, unsigned);
    static const auto create = reinterpret_cast<Create>(dlsym(RTLD_DEFAULT, "memfd_create"));
    if (!create) return nullptr;
    const int fd = create(name, MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (fd < 0) return nullptr;
    if (ftruncate(fd, bytes) != 0) { ::close(fd); return nullptr; }
    void* mapping = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (mapping == MAP_FAILED) { ::close(fd); return nullptr; }
    // Existing mapping stays writable. Even another opener must not truncate
    // this file and cause SIGBUS during a later call.
    const int seals = F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL;
    if ((input || fcntl(fd, F_ADD_SEALS, seals | F_SEAL_FUTURE_WRITE) < 0) &&
        fcntl(fd, F_ADD_SEALS, seals) < 0) {
        munmap(mapping, bytes);
        ::close(fd);
        return nullptr;
    }
    result = fd;
    return mapping;
}

Metrics::~Metrics() {
    if (command_) munmap(command_, sizeof(*command_));
    if (command_fd_ >= 0) ::close(command_fd_);
    if (page_) munmap(page_, sizeof(Page));
    if (fd_ >= 0) ::close(fd_);
}

void Metrics::start(GuestProcess& process, const GuestProcess::Stats& stats,
                    std::string_view file, bool apk) {
    static_assert(std::atomic<U64>::is_always_lock_free && sizeof(std::atomic<U64>) == sizeof(U64));
    static_assert(offsetof(GuestProcess::Counters, heap) == 32 && offsetof(GuestProcess::Counters, journal) == 72 &&
                  offsetof(GuestProcess::Counters, writing) == 120);
    static_assert(sizeof(Page) == 4096 && offsetof(Page, data) == 128 && offsetof(Page, names) == 256);
    static_assert(sizeof(Execution::PageStats) == 112 && offsetof(Execution::PageStats, hits) == 72 &&
                  offsetof(Execution::PageStats, merges) == 104);
    static_assert(offsetof(Page, paging) == 1344 && offsetof(GuestProcess::PageCounters, writing) == 120);
    static_assert(sizeof(OB_VERSION) <= sizeof(Page::version));
    const auto& modules = process.image().modules();
    if (modules.empty() || modules.size() > 8 || file.size() > 128) return;
    for (std::size_t i = 1; i < modules.size(); ++i)
        if (modules[i].soname().size() > 128) return;

    void* mapping = map_shared("openbridge-metrics-v1", sizeof(Page), fd_, false);
    if (!mapping) return;
    page_ = ::new (mapping) Page{};
    auto& p = *page_;
    std::memcpy(p.version, OB_VERSION, sizeof(OB_VERSION));
    p.pid = static_cast<U64>(getpid());
    p.graph = process.main_thread();
    p.flags = (apk ? 1 : 0) | (NativeFunction::jit_sse41() ? 2 : 0) | (NativeFunction::jit_fma3() ? 4 : 0);
    p.modules = modules.size();
    for (std::size_t i = 0; i < modules.size(); ++i) {
        const std::string_view name = i ? std::string_view(modules[i].soname()) : file;
        std::memcpy(p.names[i], name.data(), name.size());
        p.text += modules[i].text_bytes();
    }
    // Constructors may already have compiled chunks. Keep only the eager
    // part in this immutable header, and publish live chunks with each call.
    const auto& cache = stats.paging;
    if (cache.regions) {
        p.flags |= 8;
        char name[80];
        std::snprintf(name, sizeof(name), "openbridge-cache-v1-%llu-%llu",
                      static_cast<unsigned long long>(p.pid), static_cast<unsigned long long>(p.graph));
        if (void* word = map_shared(name, sizeof(*command_), command_fd_, true)) {
            command_ = ::new (word) std::atomic<U64>{};
            p.flags |= 16;
        }
    }
    p.generated = stats.generated_bytes - cache.code_bytes;
    p.mapped = stats.code_bytes - cache.mapped_bytes;
    p.decoded = stats.decoded_bytes - cache.decoded_bytes;
    p.entries = stats.entry_bytes - cache.entry_bytes;
    p.blocks = stats.jit_blocks - cache.blocks;
    p.immutable = stats.immutable_bytes;
    p.shared = stats.shared_data_bytes;
    p.tls = stats.tls_bytes; // exactly the main guest thread exists at load
    process.observe(&p.data, &p.paging, command_);
    std::atomic_thread_fence(std::memory_order_release);
    std::memcpy(p.magic, "OBSTAT01", sizeof(p.magic));
}
} // namespace ob::art
