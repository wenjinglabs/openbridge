#include "runtime_internal.hpp"
#include "call.hpp"
#include <algorithm>
#include <bit>
#include <cstring>

namespace ob {
namespace {
using runtime::Service;
using runtime::Bounds;
using runtime::fail;
using runtime::charge;

struct Import {
    std::string_view name;
    Service service;
    Bounds bounds = Bounds::None;
    std::string_view version = "LIBC";
    std::string_view library = "libc.so";
};

constexpr Import names[] = {
    {"__cxa_atexit", Service::AtExit},
    {"__cxa_finalize", Service::Finalize},
    {"__register_atfork", Service::AtFork},
    {"memcpy", Service::Copy},
    {"memmove", Service::Move},
    {"memset", Service::Fill},
    {"memcmp", Service::Compare},
    {"strlen", Service::Length},
    {"strnlen", Service::BoundedLength},
    {"memchr", Service::Find},
    {"malloc", Service::Allocate},
    {"calloc", Service::ZeroAllocate},
    {"realloc", Service::Resize},
    {"free", Service::Free},
    {"malloc_usable_size", Service::UsableSize},
    {"memalign", Service::Memalign},
    {"posix_memalign", Service::PosixMemalign},
    {"__errno", Service::Error},
    {"aligned_alloc", Service::AlignedAlloc, Bounds::None, "LIBC_P"},
    {"reallocarray", Service::ResizeArray, Bounds::None, "LIBC_Q"},
    {"getauxval", Service::Auxiliary},
    {"__system_property_get", Service::Property},
    {"strncmp", Service::BoundedCompare},
    {"__stack_chk_fail", Service::StackCheck},
    {"mempcpy", Service::CopyEnd},
    {"memrchr", Service::FindLast},
    {"strcmp", Service::StringCompare},
    {"strchr", Service::Char},
    {"strrchr", Service::LastChar},
    {"strchrnul", Service::CharOrEnd, Bounds::None, "LIBC_N"},
    {"strcpy", Service::StringCopy},
    {"stpcpy", Service::StringCopyEnd},
    {"strcat", Service::Append},
    {"strncat", Service::BoundedAppend},
    {"strncpy", Service::Pad},
    {"stpncpy", Service::PadEnd},
    {"strlcpy", Service::Truncate},
    {"strlcat", Service::AppendTruncated},
    {"__memcpy_chk", Service::Copy, Bounds::Object},
    {"__memmove_chk", Service::Move, Bounds::Object},
    {"__memset_chk", Service::Fill, Bounds::Object},
    {"__memchr_chk", Service::Find, Bounds::Object},
    {"__memrchr_chk", Service::FindLast, Bounds::Object},
    {"__strlen_chk", Service::Length, Bounds::Object},
    {"__strchr_chk", Service::Char, Bounds::Object},
    {"__strrchr_chk", Service::LastChar, Bounds::Object},
    {"__strcpy_chk", Service::StringCopy, Bounds::Object},
    {"__stpcpy_chk", Service::StringCopyEnd, Bounds::Object},
    {"__strcat_chk", Service::Append, Bounds::Object},
    {"__strncat_chk", Service::BoundedAppend, Bounds::Object},
    {"__strncpy_chk", Service::Pad, Bounds::Object},
    {"__stpncpy_chk", Service::PadEnd, Bounds::Object},
    {"__strlcpy_chk", Service::Truncate, Bounds::Object},
    {"__strlcat_chk", Service::AppendTruncated, Bounds::Object},
    {"__strncpy_chk2", Service::Pad, Bounds::Both},
    {"__stpncpy_chk2", Service::PadEnd, Bounds::Both},
    {"pthread_once", Service::Once},
    {"__system_property_find", Service::PropertyFind},
    {"__system_property_read", Service::PropertyRead},
    {"__system_property_read_callback", Service::PropertyCallback, Bounds::None, "LIBC_O"},
    {"__system_property_serial", Service::PropertySerial},
    {"__system_property_area_serial", Service::PropertyArea},
    {"android_get_device_api_level", Service::ApiLevel, Bounds::None, "LIBC_Q"},
    {"snprintf", Service::Snprintf},
    {"vsnprintf", Service::Vsnprintf},
    {"sprintf", Service::Sprintf},
    {"vsprintf", Service::Vsprintf},
    {"__snprintf_chk", Service::Snprintf, Bounds::Object},
    {"__vsnprintf_chk", Service::Vsnprintf, Bounds::Object},
    {"__sprintf_chk", Service::Sprintf, Bounds::Object},
    {"__vsprintf_chk", Service::Vsprintf, Bounds::Object},
    {"__android_log_write", Service::LogWrite, Bounds::None, "", "liblog.so"},
    {"__android_log_print", Service::LogPrint, Bounds::None, "", "liblog.so"},
    {"__android_log_vprint", Service::LogVprint, Bounds::None, "", "liblog.so"},
    {"__android_log_buf_write", Service::LogBufferWrite, Bounds::None, "", "liblog.so"},
    {"__android_log_buf_print", Service::LogBufferPrint, Bounds::None, "", "liblog.so"},
    {"__android_log_is_loggable", Service::Loggable, Bounds::None, "", "liblog.so"},
    {"__android_log_is_loggable_len", Service::LoggableLength, Bounds::None, "", "liblog.so"},
};
static_assert(std::size(names) <= runtime::math_first);

void set_error(Machine& s, Word code) {
    const U64 error = s.tp + runtime::error_offset;
    const auto dst = s.write(error, sizeof(code));
    if (dst.empty()) return fail(s, Fault::Write, error);
    std::memcpy(dst.data(), &code, sizeof(code));
    s.x[0] = 0;
}

void auxiliary(Machine& s) {
    switch (s.x[0]) {
        case 6: s.x[0] = 4096; return;  // AT_PAGESZ in the guest loader
        case 16: s.x[0] = 0x103; return; // AT_HWCAP: FP, ASIMD and atomics
        case 26: s.x[0] = 0; return;    // AT_HWCAP2
        default: return set_error(s, 2); // ENOENT
    }
}

void heap_service(Machine& s, Service service) {
    const U64 a = s.x[0], b = s.x[1], c = s.x[2];
    const U64 error = s.tp + runtime::error_offset;
    if (service == Service::Error) { s.x[0] = error; return; }
    if (service == Service::Free) {
        if (!s.heap.release(a)) return fail(s, Fault::Runtime, a);
        s.x[0] = 0;
        return;
    }
    if (service == Service::UsableSize) {
        s.x[0] = s.heap.size(a);
        if (a && !s.x[0]) fail(s, Fault::Runtime, a);
        return;
    }
    constexpr Word no_memory = 12, invalid = 22; // Android errno values, independent of host
    const bool posix = service == Service::PosixMemalign;
    auto reject = [&](Word code) {
        if (posix) { s.x[0] = code; return; }
        set_error(s, code);
    };
    const bool resize = service == Service::Resize || service == Service::ResizeArray;
    const auto old = resize && a ? s.heap.size(a) : 0;
    if (resize && a && !old) return fail(s, Fault::Runtime, a);
    U64 size = resize ? b : a;
    U64 alignment = 16;
    if (service == Service::ZeroAllocate || service == Service::ResizeArray) {
        const auto factor = resize ? c : b;
        if (factor && size > ~U64(0) / factor) return reject(no_memory);
        size *= factor;
    } else if (posix || service == Service::Memalign || service == Service::AlignedAlloc) {
        size = posix ? c : b;
        alignment = posix ? b : a;
        if (!std::has_single_bit(alignment) || (posix && alignment < sizeof(U64))
            || (service == Service::AlignedAlloc && size % alignment)) return reject(invalid);
    }
    const auto live = s.heap.stats();
    if (size > GuestHeap::limit - live.bytes + old || (!old && live.blocks == GuestHeap::max_blocks))
        return reject(no_memory);
    // Charge for zeroing and copying, in 16-byte units. An impossible request
    // returns ENOMEM without consuming an unbounded instruction budget.
    if ((!old || size != old) && !charge(s, (size + std::min<U64>(old, size) + 15) / 16)) return;
    const auto ptr = resize ? s.heap.resize(a, size) : s.heap.allocate(size, alignment);
    if (!ptr && !(old && !size)) return reject(no_memory);
    if (posix) {
        const auto dst = s.write(a, sizeof(ptr));
        if (dst.empty()) return fail(s, Fault::Write, a);
        std::memcpy(dst.data(), &ptr, sizeof(ptr));
        s.x[0] = 0;
    } else s.x[0] = ptr;
}
} // namespace

bool runtime::library(std::string_view name) noexcept {
    return name == "libc.so" || name == "libdl.so" || name == "liblog.so" || name == "libm.so";
}

U64 runtime::resolve(std::string_view lib, std::string_view version, std::string_view name) noexcept {
    if (version == "LIBC" && (lib == "libm.so" || name == "ldexp")) return resolve_math(lib, name);
    for (std::size_t i = 0; i < std::size(names); ++i)
        if (name == names[i].name && version == names[i].version && lib == names[i].library)
            return base + i * 4;
    return 0;
}

bool runtime::imports(const Imports& mask, Service first, Service last) noexcept {
    for (std::size_t i = 0; i < std::size(names); ++i)
        if (names[i].service >= first && names[i].service <= last && mask[i]) return true;
    return false;
}

bool runtime::needs_errno(const Imports& mask) noexcept {
    return imports(mask, Service::Allocate, Service::Auxiliary);
}

bool runtime::needs_stack_guard(const Imports& mask) noexcept {
    return imports(mask, Service::StackCheck, Service::StackCheck);
}

void Execution::builtin(Machine& s, bool native, GuestServices* services, unsigned depth) const {
    const auto index = runtime::slot(s.pc);
    if (index >= runtime::math_first) return runtime::math_service(s, index - runtime::math_first);
    if (index >= std::size(names)) return fail(s, Fault::Runtime, s.pc);
    const auto service = names[index].service;
    if (service == Service::StackCheck) return fail(s, Fault::StackCheck, s.sp);
    if (service == Service::Auxiliary) return auxiliary(s);
    if (service >= Service::Snprintf && service <= Service::Vsprintf)
        return runtime::format_service(s, service, names[index].bounds);
    if (service >= Service::LogWrite && service <= Service::LoggableLength)
        return runtime::log_service(s, service, native);
    if (service >= Service::Property && service <= Service::ApiLevel && service != Service::PropertyCallback)
        return runtime::property_service(s, properties_.get(), service);
    if (service >= Service::Allocate && service <= Service::ResizeArray) return heap_service(s, service);
    auto valid_callback = [&](U64 target) {
        return target >= 0x100000 && (paged_pc(target) || std::any_of(programs_.begin(), programs_.end(),
                [&](const auto& program) { return program->valid_pc(target); }));
    };
    if (service == Service::AtExit) {
        const U64 target = s.x[0];
        if (!valid_callback(target)) return fail(s, Fault::Return, target);
        if (s.finalizers.size() >= 256) { s.x[0] = ~Word(0); return; }
        s.finalizers.push_back({target, s.x[1], s.x[2]});
        s.x[0] = 0;
        return;
    }
    if (service == Service::AtFork) {
        s.x[0] = 38; // Android ENOSYS. There is no guest fork implementation.
        return;
    }
    if (service != Service::Finalize && service != Service::Once && service != Service::PropertyCallback)
        return runtime::memory_service(s, service, names[index].bounds);
    auto callback = [&](U64 target, std::span<const AbiValue> args) {
        if (depth >= 8) return fail(s, Fault::Runtime, s.pc);
        const U64 lr = s.x[30], pc = s.pc;
        s.pc = target;
        try {
            const auto frame = CallFrame::prepare(s, args, AbiType::Void);
            dispatch(s, native, services, depth + 1);
            if (s.fault != Fault::None) return;
            frame.result(s);
        } catch (const AbiError&) {
            return fail(s, Fault::Runtime, target);
        }
        s.pc = pc;
        s.x[30] = lr;
        s.exclusive = {};
    };
    if (service == Service::PropertyCallback) {
        const U64 target = s.x[1], cookie = s.x[2];
        if (!valid_callback(target)) return fail(s, Fault::Return, target);
        auto snapshot = runtime::property_snapshot(s, properties_.get());
        if (s.fault != Fault::None) return;
        // A callback can borrow JNI buffers or invoke a nested reader. Leave
        // any later buffer indices intact and unmap the strings on all exits.
        const auto slot = s.regions.size();
        const U64 address = 0x5000000000000000ULL + (U64(slot) << 32);
        s.regions.push_back({address, false, std::move(snapshot.bytes)});
        struct Unmap {
            Machine& machine;
            std::size_t slot;
            ~Unmap() {
                auto& regions = machine.regions;
                if (regions.size() == slot + 1) regions.pop_back();
                else regions[slot] = {};
            }
        } unmap{s, slot};
        const AbiValue args[]{AbiValue::integer(cookie), AbiValue::integer(address),
                              AbiValue::integer(address + snapshot.value_offset), AbiValue::integer(snapshot.serial)};
        callback(target, args);
        return;
    }
    if (service == Service::Once) {
        // GuestProcess serializes top-level calls. An in-progress control
        // here means recursive initialization, not a waiter on another CPU.
        const U64 control = s.x[0], target = s.x[1];
        if (control & 3) return fail(s, Fault::AtomicAlignment, control);
        Word state;
        {
            const auto src = s.read(control, sizeof(state));
            if (src.empty()) return fail(s, Fault::Read, control);
            std::memcpy(&state, src.data(), sizeof(state));
        }
        if (state == 2) { s.x[0] = 0; return; }
        if (state) return fail(s, Fault::Runtime, control);
        if (!valid_callback(target)) return fail(s, Fault::Return, target);
        // Reacquire the writable view after the callback. Guest code can
        // allocate, move or release heap blocks and cause copy-on-write.
        auto advance = [&](Word from) {
            const auto dst = s.write(control, sizeof(state));
            if (dst.empty()) return fail(s, Fault::Write, control);
            std::memcpy(&state, dst.data(), sizeof(state));
            if (state != from) return fail(s, Fault::Runtime, control);
            ++state;
            std::memcpy(dst.data(), &state, sizeof(state));
        };
        advance(0);
        if (s.fault != Fault::None) return;
        callback(target, {});
        if (s.fault != Fault::None) return;
        advance(1);
        if (s.fault == Fault::None) s.x[0] = 0;
        return;
    }
    const U64 dso = s.x[0];
    for (;;) {
        // Re-scan from the end after each call. A handler can register another
        // handler or request nested finalization. Never retain a stale iterator.
        const auto it = std::find_if(s.finalizers.rbegin(), s.finalizers.rend(),
                                    [&](const auto& f) { return !dso || f.dso == dso; });
        if (it == s.finalizers.rend()) break;
        const auto entry = *it;
        s.finalizers.erase(std::next(it).base());
        const AbiValue arg[]{ {AbiType::U64, entry.argument} };
        callback(entry.callback, arg);
        if (s.fault != Fault::None) return;
    }
}
} // namespace ob
