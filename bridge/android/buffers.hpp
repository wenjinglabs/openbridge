#pragma once
#include "jni.hpp"
#include "strings.hpp"
#include <algorithm>
#include <atomic>
#include <cstring>

namespace ob::art {
constexpr std::size_t max_region = 4096; // modified UTF-8 units and object-array elements
constexpr std::size_t max_transfer = 4 * 1024 * 1024;
#ifdef OB_DISABLE_JNI_BUFFERS
constexpr std::size_t max_spare = 4096;
#else
constexpr std::size_t max_spare = 128 * 1024;
#endif

inline std::size_t primitive_bytes(jint count, std::size_t unit) {
    if (count < 0 || static_cast<std::size_t>(count) > max_transfer / unit)
        throw AbiError("JNI primitive transfer too large");
    return static_cast<std::size_t>(count) * unit;
}

inline void jni_cost(Machine& s, U64 count) {
    if (s.remaining < count) {
        s.remaining = 0;
        throw AbiError("JNI transfer budget exhausted");
    }
    s.remaining -= count;
}

inline void jni_copy_out(Machine& s, U64 address, const void* data, std::size_t length) {
    if (!length) return;
    auto dest = s.write(address, length);
    if (dest.empty()) throw AbiError("invalid JNI destination");
    std::memcpy(dest.data(), data, length);
}

inline void jni_copy_in(const Machine& s, U64 address, void* data, std::size_t length) {
    if (!length) return;
    auto src = s.read(address, length);
    if (src.empty()) throw AbiError("invalid JNI source");
    std::memcpy(data, src.data(), length);
}

// Guest addresses and reference tokens are unique for the duration of this
// host process. A stale token from a prior invocation cannot name a new object.
class Buffers {
    struct Loan { U64 ref, type, address; std::size_t region, bytes; };
    static U64 next_id() {
        static std::atomic<U64> ids{0};
        U64 id = ids.fetch_add(1, std::memory_order_relaxed);
        if (id >= (U64(1) << 40)) throw AbiError("JNI reference space exhausted");
        return id;
    }
    U64 next_address(std::size_t bytes) {
        // Addresses are coordinates in Machine, not host allocations.
        // Leave a gap between loans and never issue the same range twice.
        constexpr U64 per_call = U64(1) << 19;
        constexpr U64 overflow = GuestServices::loan_begin + (U64(1) << 40) * per_call;
        static_assert(overflow < GuestServices::loan_end);
        static std::atomic<U64> cursor{overflow};
        const U64 stride = ((bytes + 15) & ~U64(15)) + 16;
#ifndef OB_DISABLE_JNI_BUFFERS
        // The same unique call ID used by local references partitions the
        // lower half of the address space. Only spills need another atomic.
        if (stride <= per_call - issued_bytes_) {
            const U64 address = GuestServices::loan_begin + id_ * per_call + issued_bytes_;
            issued_bytes_ += stride;
            return address;
        }
#endif
        U64 next = cursor.load(std::memory_order_relaxed);
        do {
            if (next > GuestServices::loan_end - stride) throw AbiError("JNI buffer space exhausted");
        } while (!cursor.compare_exchange_weak(next, next + stride, std::memory_order_relaxed));
        return next;
    }
    const U64 id_ = next_id();
#ifndef OB_DISABLE_JNI_BUFFERS
    U64 issued_bytes_ = 0;
#endif
    std::size_t live_bytes_ = 0;
    std::vector<Byte>& spare_;
    std::size_t& loan_region_;
    Loan first_{};
    std::vector<Loan> loans_;

    template<class Init>
    U64 map(Machine& s, U64 type, bool writable, std::size_t length, Init init) {
        const std::size_t bytes = std::max<std::size_t>(1, length);
        if (bytes > max_transfer || live_bytes_ + bytes > 2 * max_transfer)
            throw AbiError("JNI temporary buffer limit");
        Loan* slot = &first_;
        if (slot->address) {
            const auto free = std::find_if(loans_.begin(), loans_.end(), [](const auto& loan) { return !loan.address; });
            if (free == loans_.end() && loans_.size() >= 63) throw AbiError("JNI temporary buffer limit");
            slot = free == loans_.end() ? &loans_.emplace_back() : &*free;
        }
        const U64 address = next_address(bytes);
        Region region{address, writable, {}};
        jboolean copied = JNI_TRUE;
        if (!init(region, copied)) return 0;
        if (s.x[2]) {
            jni_copy_out(s, s.x[2], &copied, sizeof(copied));
        }
        if (!slot->ref) {
            slot->region = s.regions.size();
            s.regions.push_back(std::move(region));
        } else {
            // Never renumber an outstanding loan or a parent call's mappings.
            s.regions.at(slot->region) = std::move(region);
        }
        *slot = {s.x[1], type, address, slot->region, length};
        live_bytes_ += bytes;
        loan_region_ = slot->region;
        return address;
    }

public:
    Buffers(std::vector<Byte>& spare, std::size_t& hint) : spare_(spare), loan_region_(hint) {}
    U64 reference_base() const { return 0x7000000000000000ULL + (id_ << 16); }

    template<class Fill>
    U64 borrow_into(Machine& s, U64 type, bool writable, std::size_t length, Fill fill) {
        return map(s, type, writable, length, [&](Region& region, jboolean&) {
            const auto bytes = std::max<std::size_t>(1, length);
            if (bytes <= spare_.capacity()) region.bytes.swap(spare_);
            region.bytes.resize(bytes);
            // Filled ranges replace every byte. Empty loans have a one-byte
            // sentinel, which must not reveal data from the previous loan.
            if (!length) region.bytes[0] = 0;
            return fill(std::span<Byte>(region.bytes).first(length));
        });
    }

    U64 borrow_chars(Machine& s, JNIEnv* env, jstring str, std::size_t bytes) {
        // GetStringChars (never GetStringCritical) permits other JNI calls.
        // A private strong reference survives PopLocalFrame and weak-ref GC.
        // Both normal release and transaction unwinding destroy the temporary
        // mapping on this thread, including with a pending Java exception.
        struct StringLease final {
            JNIEnv* env;
            jstring ref;
            const jchar* chars{};
            StringLease(JNIEnv* e, jstring str) : env(e), ref(static_cast<jstring>(e->NewGlobalRef(str))) {}
            ~StringLease() {
                if (chars) env->ReleaseStringChars(ref, chars);
                if (ref) env->DeleteGlobalRef(ref);
            }
        };
        return map(s, 'T', false, bytes, [&](Region& region, jboolean& copied) {
            auto loan = std::make_shared<StringLease>(env, str);
            if (!loan->ref) return false;
            loan->chars = env->GetStringChars(loan->ref, &copied);
            if (!loan->chars) return false;
            region.share(loan, {reinterpret_cast<const Byte*>(loan->chars), bytes});
            return true;
        });
    }

    U64 borrow(Machine& s, U64 type, bool writable, const void* data, std::size_t length) {
        return borrow_into(s, type, writable, length, [&](std::span<Byte> dest) {
            if (length) std::memcpy(dest.data(), data, length);
            return true;
        });
    }

    template<typename F> void release(Machine& s, U64 type, bool array, F copy_back) {
        const auto matches = [&](const auto& loan) {
            return loan.address && loan.ref == s.x[1] && loan.type == type && loan.address == s.x[2];
        };
        auto* it = &first_;
        if (!matches(first_)) {
            const auto found = std::find_if(loans_.begin(), loans_.end(), matches);
            if (found == loans_.end()) throw AbiError("unknown or mismatched JNI buffer");
            it = &*found;
        }
        const jint mode = array ? static_cast<jint>(s.x[3]) : JNI_ABORT;
        if (mode && mode != JNI_COMMIT && mode != JNI_ABORT) throw AbiError("invalid array release mode");
        auto& region = s.regions.at(it->region);
        if (mode != JNI_ABORT) copy_back(region.view().first(it->bytes));
        if (mode == JNI_COMMIT) return;
        if (loan_region_ == it->region) loan_region_ = ~std::size_t{};
        live_bytes_ -= region.view().size();
        region.shared.reset();
        region.shared_size = 0;
        if (region.bytes.capacity() <= max_spare && region.bytes.capacity() > spare_.capacity()) {
#ifdef OB_DISABLE_JNI_BUFFERS
            region.bytes.clear();
#endif
            region.bytes.swap(spare_);
        }
        // Another loan may already have populated the spare. Never map
        // its old contents at the address that has just been released.
        std::vector<Byte>{}.swap(region.bytes);
        it->address = 0;
    }
};

inline std::size_t checked_length(jint count) {
    if (count < 0 || static_cast<std::size_t>(count) > max_region) throw AbiError("JNI transfer too large");
    return static_cast<std::size_t>(count);
}
} // namespace ob::art
