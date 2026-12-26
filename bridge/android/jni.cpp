#include "jni.hpp"
#include "art_profile.hpp"
#include "arguments.hpp"
#include "members.hpp"
#include "buffers.hpp"
#include "references.hpp"
#include <android/log.h>
#include <algorithm>
#include <cstring>
#include <set>

namespace ob::art {
namespace {
constexpr U64 env_addr = 0x50000, vm_addr = env_addr + 8;
constexpr U64 env_table = env_addr + 0x100, vm_table = env_addr + 0x900;
constexpr U64 vm_gate = GuestServices::base + 0x1000;

// ARM64 and Android x86-64 use the same 8-byte JNI table slots. All guest
// slots name dispatcher entries, never real JavaVM, JNIEnv or function pointers.
auto tables() {
    static_assert(sizeof(void*) == 8 && sizeof(JNINativeInterface) <= vm_table - env_table);
    static_assert(sizeof(JNIInvokeInterface) <= 0x100);
    std::vector<Byte> bytes(0xa00);
    const auto put = [&](U64 address, U64 value) {
        std::memcpy(bytes.data() + (address - env_addr), &value, sizeof(value));
    };
    put(env_addr, env_table);
    put(vm_addr, vm_table);
    for (std::size_t i = 0; i < sizeof(JNINativeInterface); i += 8)
        put(env_table + i, GuestServices::base + i);
    for (std::size_t i = 0; i < sizeof(JNIInvokeInterface); i += 8)
        put(vm_table + i, vm_gate + i);
    return bytes;
}

std::string string_bytes(const Machine& state, U64 address, bool ascii_only) {
    std::string result;
    const auto limit = ascii_only ? 4096 : 3 * max_region + 1;
    while (result.size() < limit) {
        const auto bytes = state.read_window(address + result.size(), limit - result.size());
        if (bytes.empty()) throw AbiError("unmapped guest string");
        const auto end = std::find(bytes.begin(), bytes.end(), Byte(0));
        if (ascii_only && std::any_of(bytes.begin(), end, [](Byte ch) { return ch >= 128; }))
            throw AbiError("non-ASCII JNI string unsupported");
        result.append(reinterpret_cast<const char*>(bytes.data()), end - bytes.begin());
        if (end != bytes.end()) return result;
    }
    throw AbiError("guest string too long");
}

std::string ascii(const Machine& state, U64 address) { return string_bytes(state, address, true); }

// Small JNI values and argument lists are common. Large transfers remain
// bounded by the validated JNI signature or the array length checks.
template<class T, std::size_t local_count = 16>
class Scratch {
    std::array<T, local_count> local_;
    std::unique_ptr<T[]> extra_;
public:
    explicit Scratch(std::size_t n) {
        if (n > local_count) extra_ = std::make_unique<T[]>(n);
    }
    T* data() { return extra_ ? extra_.get() : local_.data(); }
};

class JniCall final : public GuestServices {
    Buffers buffers_;
    LocalRefs<jobject> refs_{buffers_.reference_base()};
    std::vector<std::size_t> frames_;
    std::vector<jobject> pins_;
    GuestProcess& process_;
    JavaHandles& handles_;
    bool returns_object_;
    jobject result_{};
    JNIEnv* env_;
    JavaVM* vm_;
    U64 checked_ref_ = 0;
    Byte checked_type_{};
    U64 sized_ref_ = 0;
    jsize cached_length_ = 0;

    template<class T> jsize length_of(U64 ref, T value) {
        // Callers resolve the live token and check its type first. String
        // and array lengths are immutable, even across a Java callback.
        if (sized_ref_ != ref) {
            if constexpr (std::is_same_v<T, jstring>) cached_length_ = env_->GetStringLength(value);
            else cached_length_ = env_->GetArrayLength(value);
            sized_ref_ = ref;
        }
        return cached_length_;
    }

    jsize array_length(U64 ref, jarray value) {
#ifdef OB_DISABLE_JNI_BUFFERS
        (void)ref;
        return env_->GetArrayLength(value);
#else
        // Only after resolving a live reference. A loan may outlive the
        // local frame in which it was created, but its token is never reused.
        return length_of(ref, value);
#endif
    }

    void release(U64 ref) {
        if (ref) env_->DeleteLocalRef(refs_.remove(ref));
    }
    jint capacity(jint count, bool push) {
        if (count < (push ? 1 : 0)) throw AbiError("invalid JNI local capacity");
        if (!refs_.available(count) || (push && frames_.size() >= 64)) return JNI_ERR;
        if (!push) return env_->EnsureLocalCapacity(count);
        frames_.push_back(refs_.mark());
        const auto rc = env_->PushLocalFrame(count);
        if (rc != JNI_OK) frames_.pop_back();
        return rc;
    }
    jobject pop(jobject obj) {
        if (frames_.empty()) throw AbiError("unmatched JNI local frame");
        const auto result = env_->PopLocalFrame(obj);
        refs_.trim(frames_.back());
        frames_.pop_back();
        return result;
    }
    jclass checked_class(U64 ref) {
        auto obj = object(ref);
        auto cls = env_->FindClass("java/lang/Class");
        if (!cls) throw AbiError("class metadata unavailable");
        const bool ok = obj && env_->IsInstanceOf(obj, cls);
        env_->DeleteLocalRef(cls);
        if (!ok) throw AbiError("expected a Java class");
        return static_cast<jclass>(obj);
    }
    jint register_natives(Machine& state) {
        auto cls = checked_class(state.x[1]);
        const jint count = static_cast<jint>(state.x[3]);
        if (count <= 0 || count > 128) throw AbiError("invalid RegisterNatives count");
        const auto table = state.read(state.x[2], count * 24);
        if (table.empty()) throw AbiError("invalid RegisterNatives table");
        struct Item { std::string name, sig; Method method; };
        std::vector<Item> items;
        std::set<std::pair<std::string, std::string>> seen;
        for (jint i = 0; i < count; ++i) {
            U64 words[3];
            std::memcpy(words, table.data() + i * 24, sizeof(words));
            auto name = ascii(state, words[0]), sig = ascii(state, words[1]);
            if (name.empty() || name.find_first_of("./;[<>") != name.npos ||
                !seen.emplace(name, sig).second || !process_.executable(words[2]))
                throw AbiError("invalid or duplicate registered native");
            Method method{name, descriptor_shorty(sig), Kind::Regular, words[2]};
            validate(method);
            items.push_back({std::move(name), std::move(sig), std::move(method)});
        }
        std::vector<JNINativeMethod> methods;
        for (auto& item : items) {
            auto target = register_target(process_, std::move(item.method));
            methods.push_back({item.name.c_str(), item.sig.c_str(), target});
        }
        const auto result = env_->RegisterNatives(cls, methods.data(), count);
        if (result == JNI_OK)
            __android_log_print(ANDROID_LOG_INFO, "OpenBridge", "ARM64 registered %d JNI methods", count);
        return result;
    }

    void put(Machine& state, U64 address, U64 value) {
        auto bytes = state.write(address, sizeof(value));
        if (bytes.empty()) throw AbiError("invalid JNI output address");
        std::memcpy(bytes.data(), &value, sizeof(value));
    }
    bool instance(U64 ref, jobject obj, BootType desc) {
        // Only cache an exact type test on a live token within this JniCall.
        if (obj && ref && ref == checked_ref_ && checked_type_ == desc.index()) return true;
        auto cls = handles_.boot_class(env_, desc);
        const bool ok = obj && env_->IsInstanceOf(obj, cls);
        if (ok) {
            checked_ref_ = ref;
            checked_type_ = desc.index();
        }
        return ok;
    }
    template<class T> T cast(U64 ref, BootType desc) {
        jobject obj = object(ref);
        if (!instance(ref, obj, desc)) throw AbiError("JNI object type mismatch");
        return static_cast<T>(obj);
    }
    jarray array(U64 ref, char* tag = nullptr) {
        jobject obj = object(ref);
        static constexpr BootType arrays[]{"[I", "[B", "[C", "[J", "[F", "[D", "[S", "[Z", "[Ljava/lang/Object;"};
        for (const auto desc : arrays)
            if (instance(ref, obj, desc)) {
                if (tag) *tag = desc.tag();
                return static_cast<jarray>(obj);
            }
        throw AbiError("expected Java array");
    }

    U64 new_object_array(Machine& s) {
        const auto length = static_cast<jsize>(s.x[1]);
        jni_cost(s, checked_length(length));
        auto component = checked_class(s.x[2]);
        auto initial = object(s.x[3]);
        auto cls = env_->GetObjectClass(component);
        if (!cls) return 0;
        auto primitive = env_->GetMethodID(cls, "isPrimitive", "()Z");
        env_->DeleteLocalRef(cls);
        if (!primitive) return 0;
        const auto invalid = env_->CallBooleanMethod(component, primitive);
        if (env_->ExceptionCheck()) return 0;
        if (invalid) throw AbiError("expected an object array component class");
        if (initial && !env_->IsInstanceOf(initial, component))
            throw AbiError("JNI array initial value mismatch");
        return token(env_->NewObjectArray(length, component, initial));
    }

    U64 new_string(Machine& s, bool utf) {
        std::vector<jchar> chars;
        if (utf) {
            const auto units = decode_utf(string_bytes(s, s.x[1], false));
            if (units.size() > max_region) throw AbiError("JNI string too long");
            chars.resize(units.size());
            if (!chars.empty()) std::memcpy(chars.data(), units.data(), units.size() * 2);
        } else {
            const auto count = static_cast<jsize>(s.x[2]);
            const auto bytes = primitive_bytes(count, sizeof(jchar));
            jni_cost(s, count);
            Scratch<jchar> values(count);
            jni_copy_in(s, s.x[1], values.data(), bytes);
            return token(env_->NewString(values.data(), count));
        }
        jni_cost(s, chars.size());
        const jchar empty = 0;
        return token(env_->NewString(chars.empty() ? &empty : chars.data(), static_cast<jsize>(chars.size())));
    }

    U64 string_data(Machine& s, bool utf, bool region, bool size_only = false, U64 char_tag = 'T') {
        const auto str = cast<jstring>(s.x[1], "java/lang/String");
        const jsize length = length_of(s.x[1], str);
        const jsize start = region ? static_cast<jsize>(s.x[2]) : 0;
        const jsize count = region ? static_cast<jsize>(s.x[3]) : length;
        if (start < 0 || count < 0 || start > length || count > length - start) {
            auto cls = env_->FindClass("java/lang/StringIndexOutOfBoundsException");
            if (cls) { env_->ThrowNew(cls, "OpenBridge string range"); env_->DeleteLocalRef(cls); }
            return 0;
        }
        if (!utf) {
            const auto size = primitive_bytes(count, sizeof(jchar));
            jni_cost(s, count);
            if (region) {
                if (!count) return 0;
                auto dst = s.write(s.x[4], size);
                if (dst.empty()) throw AbiError("invalid JNI destination");
#ifndef OB_DISABLE_JNI_TEXT
                // A guest pointer may be misaligned even if the region itself is aligned.
                if (reinterpret_cast<std::uintptr_t>(dst.data()) % alignof(jchar) == 0) {
                    env_->GetStringRegion(str, start, count, reinterpret_cast<jchar*>(dst.data()));
                    return 0;
                }
#endif
                constexpr jsize chunk = 16384 / sizeof(jchar);
                Scratch<jchar> values(std::min(count, chunk));
                for (jsize i = 0; i < count; i += chunk) {
                    const auto n = std::min(count - i, chunk);
                    env_->GetStringRegion(str, start + i, n, values.data());
                    if (env_->ExceptionCheck()) break;
                    std::memcpy(dst.data() + i * sizeof(jchar), values.data(), n * sizeof(jchar));
                }
                return 0;
            }
#ifndef OB_DISABLE_JNI_CHAR_LEASES
            if (char_tag == 'T' && size >= 32 * 1024) {
                // ART may expand compact strings into a fresh UTF-16 copy.
                // A short ASCII prefix favors our reusable buffer. A later
                // non-ASCII unit only changes the cost, never the result.
                jchar prefix[16];
                env_->GetStringRegion(str, 0, std::size(prefix), prefix);
                if (env_->ExceptionCheck()) return 0;
                if (std::any_of(std::begin(prefix), std::end(prefix), [](jchar c) { return c > 127; }))
                    return buffers_.borrow_chars(s, env_, str, size);
            }
#endif
            return buffers_.borrow_into(s, char_tag, false, size, [&](std::span<Byte> dest) {
                if (dest.empty()) return true;
                env_->GetStringRegion(str, 0, length, reinterpret_cast<jchar*>(dest.data()));
                return !env_->ExceptionCheck();
            });
        }
        jni_cost(s, checked_length(count));
        Scratch<jchar> values(count);
        env_->GetStringRegion(str, start, count, values.data());
        if (env_->ExceptionCheck()) return 0;
#ifndef OB_DISABLE_JNI_TEXT
        const std::span<const jchar> units(values.data(), static_cast<std::size_t>(count));
        const auto n = utf_bytes(units);
        if (size_only) return n;
        if (!region) return buffers_.borrow_into(s, 'U', false, n + 1, [&](std::span<Byte> dst) {
            write_utf(units, dst.first(n));
            dst[n] = 0;
            return true;
        });
        if (n) {
            auto dst = s.write(s.x[4], n);
            if (dst.empty()) throw AbiError("invalid JNI destination");
            write_utf(units, dst); // GetStringUTFRegion does not append a terminator.
        }
#else
        std::u16string units(count, 0);
        std::memcpy(units.data(), values.data(), count * 2);
        const auto bytes = encode_utf(units);
        if (size_only) return bytes.size();
        if (!region) return buffers_.borrow(s, 'U', false, bytes.c_str(), bytes.size() + 1);
        jni_copy_out(s, s.x[4], bytes.data(), bytes.size());
#endif
        return 0;
    }

    // An ART critical pointer is held only for a bounded memcpy. All
    // allocations, cost checks, region bookkeeping and guest execution
    // occur outside that interval. The ARM caller always receives a copy.
    U64 get_elements(Machine& s, jarray a, U64 tag, std::size_t unit) {
        const jsize count = array_length(s.x[1], a);
        const auto length = primitive_bytes(count, unit);
        jni_cost(s, count);
        return buffers_.borrow_into(s, tag, true, length, [&](std::span<Byte> dest) {
            if (dest.empty()) return true;
            auto* source = env_->GetPrimitiveArrayCritical(a, nullptr);
            if (!source) return false;
            std::memcpy(dest.data(), source, dest.size());
            env_->ReleasePrimitiveArrayCritical(a, source, JNI_ABORT);
            return true;
        });
    }

    void release_elements(Machine& s, U64 tag) {
        // JNI_ABORT discards without accessing Java, even with a pending exception.
        buffers_.release(s, tag, true, [&](std::span<const Byte> data) {
            // JNI permits releases with a pending exception. Our copy-back
            // needs JNI calls that require a clear environment. Restore the
            // original throwable on every way out, including a guest trap.
            struct Pending {
                JNIEnv* env;
                jthrowable error;
                ~Pending() {
                    if (!error) return;
                    if (env->ExceptionCheck()) env->ExceptionClear();
                    env->Throw(error);
                    env->DeleteLocalRef(error);
                }
            } pending{env_, env_->ExceptionCheck() ? env_->ExceptionOccurred() : nullptr};
            if (pending.error) env_->ExceptionClear();
            // The loan checks the non-recycled token, original API and
            // buffer address. A Java array's size and class are immutable.
            const auto a = static_cast<jarray>(object(s.x[1]));
            if (!a) throw AbiError("missing JNI array on release");
            jni_cost(s, array_length(s.x[1], a));
            if (data.empty()) return;
            auto* target = env_->GetPrimitiveArrayCritical(a, nullptr);
            if (!target) throw AbiError("cannot write back JNI array");
            std::memcpy(target, data.data(), data.size());
            env_->ReleasePrimitiveArrayCritical(a, target, 0);
        });
    }

    U64 get_critical(Machine& s) {
        char tag;
        const auto a = array(s.x[1], &tag);
        std::size_t unit;
        switch (tag) {
            case 'Z': case 'B': unit = 1; break;
            case 'C': case 'S': unit = 2; break;
            case 'I': case 'F': unit = 4; break;
            case 'J': case 'D': unit = 8; break;
            default: throw AbiError("expected primitive JNI array");
        }
        return get_elements(s, a, 'P', unit);
    }

    template<class T, class A, auto create, auto get, auto set>
    U64 primitive(Machine& s, BootType desc, unsigned op) {
        if (op == 0) {
            auto n = static_cast<jsize>(s.x[1]);
            primitive_bytes(n, sizeof(T));
            jni_cost(s, n);
            return token((env_->*create)(n));
        }
        if (op == 4) {
            release_elements(s, desc.tag());
            return 0;
        }
        const auto a = cast<A>(s.x[1], desc);
        if (op == 3) return get_elements(s, a, desc.tag(), sizeof(T));
        const auto length = length_of(s.x[1], a);
        const jsize start = static_cast<jsize>(s.x[2]), count = static_cast<jsize>(s.x[3]);
        if (start < 0 || count < 0 || start > length || count > length - start) {
            auto cls = env_->FindClass("java/lang/ArrayIndexOutOfBoundsException");
            if (cls) { env_->ThrowNew(cls, "OpenBridge array range"); env_->DeleteLocalRef(cls); }
            return 0;
        }
        const auto bytes = primitive_bytes(count, sizeof(T));
        jni_cost(s, count);
        if (!count) return 0;
        // Validate the full guest span before mutating the Java array. Use
        // bounded aligned scratch space even for unaligned guest addresses.
        const auto src = op == 2 ? s.read(s.x[4], bytes) : std::span<const Byte>{};
        auto dst = op == 1 ? s.write(s.x[4], bytes) : std::span<Byte>{};
        if (src.empty() && dst.empty()) throw AbiError("invalid JNI array region");
        // The JNI region calls are synchronous. Aligned backing storage can
        // be used directly after the complete range and journal checks.
        if (op == 2 && reinterpret_cast<std::uintptr_t>(src.data()) % alignof(T) == 0) {
            (env_->*set)(a, start, count, reinterpret_cast<const T*>(src.data()));
            return 0;
        }
        if (op == 1 && reinterpret_cast<std::uintptr_t>(dst.data()) % alignof(T) == 0) {
            (env_->*get)(a, start, count, reinterpret_cast<T*>(dst.data()));
            return 0;
        }
        constexpr jsize chunk = 16384 / sizeof(T);
        Scratch<T> values(std::min(count, chunk));
        for (jsize i = 0; i < count; i += chunk) {
            const auto n = std::min(count - i, chunk);
            if (op == 2) {
                std::memcpy(values.data(), src.data() + i * sizeof(T), n * sizeof(T));
                (env_->*set)(a, start + i, n, values.data());
            } else {
                (env_->*get)(a, start + i, n, values.data());
                if (env_->ExceptionCheck()) break;
                std::memcpy(dst.data() + i * sizeof(T), values.data(), n * sizeof(T));
            }
            if (op == 2 && env_->ExceptionCheck()) break;
        }
        return 0;
    }

    jvalue jni_value(char code, U64 bits, const std::vector<std::string>& classes,
                     std::size_t& ref_index) {
        jvalue v{};
        switch (code) {
            case 'L': {
                v.l = object(bits);
                const auto& desc = classes.at(ref_index++);
                if (!v.l) break;
                auto cls = env_->FindClass(desc.c_str());
                if (!cls) throw AbiError("JNI argument class unavailable");
                const bool valid = env_->IsInstanceOf(v.l, cls);
                env_->DeleteLocalRef(cls);
                if (!valid) throw AbiError("JNI argument class mismatch");
                break;
            }
            case 'Z':
                v.z = static_cast<jboolean>(bits);
                if (v.z > 1) throw AbiError("invalid JNI boolean");
                break;
            case 'B': v.b = static_cast<jbyte>(bits); break;
            case 'C': v.c = static_cast<jchar>(bits); break;
            case 'S': v.s = static_cast<jshort>(bits); break;
            case 'I': v.i = static_cast<jint>(bits); break;
            case 'J': v.j = static_cast<jlong>(bits); break;
            case 'F': v.f = std::bit_cast<jfloat>(Word(bits)); break;
            case 'D': v.d = std::bit_cast<jdouble>(bits); break;
            default: throw AbiError("invalid JNI value type");
        }
        return v;
    }

    U64 jni_result(Machine& s, char code, jvalue v) {
        if (env_->ExceptionCheck()) return 0;
        switch (code) {
            case 'L': return token(v.l);
            case 'Z': return v.z;
            case 'B': return Word(v.b);
            case 'C': return v.c;
            case 'S': return Word(v.s);
            case 'I': return Word(v.i);
            case 'J': return U64(v.j);
            case 'F': s.v[0] = {std::bit_cast<Word>(v.f), 0}; return 0;
            case 'D': s.v[0] = {std::bit_cast<U64>(v.d), 0}; return 0;
            case 'V': return 0;
            default: throw AbiError("invalid JNI result type");
        }
    }

    jobject receiver(const Member& m, U64 ref, bool explicit_class) {
        if (explicit_class) {
            if (!env_->IsSameObject(object(ref), m.owner)) throw AbiError("JNI owner class mismatch");
            return nullptr;
        }
        auto obj = object(ref);
        if (!obj || !env_->IsInstanceOf(obj, m.owner)) throw AbiError("JNI receiver class mismatch");
        return obj;
    }

    U64 method_call(Machine& s, Dispatch mode, ArgForm form, char code) {
        const bool ctor = mode == Dispatch::Construct;
        const bool stat = mode == Dispatch::Static;
        const unsigned index = mode == Dispatch::Nonvirtual ? 3 : 2;
        const auto& m = handles_.member(s.x[index]);
        if (!m.method || m.is_static != stat || m.constructor != ctor || m.shorty[0] != code)
            throw AbiError("JNI method type mismatch");
        auto obj = receiver(m, s.x[1], stat || ctor);
        if (mode == Dispatch::Nonvirtual) receiver(m, s.x[2], true);
        const auto count = m.shorty.size() - 1;
        Scratch<jvalue> args(count);
        if (count) {
            JniArguments cursor(s, form, index + 1);
            std::size_t ref = 0;
            for (std::size_t i = 0; i < count; ++i) {
                const char tag = m.shorty[i + 1];
                args.data()[i] = jni_value(tag, cursor.next(tag), m.classes, ref);
            }
        }
        auto result = invoke_method(env_, m, mode, obj, count ? args.data() : nullptr);
        return jni_result(s, ctor ? 'L' : code, result);
    }

    U64 field(Machine& s, bool stat, bool write, char code) {
        const auto& m = handles_.member(s.x[2]);
        if (!m.field || m.is_static != stat || m.shorty[0] != code)
            throw AbiError("JNI field type mismatch");
        auto obj = receiver(m, s.x[1], stat);
        if (write) {
            std::size_t ref = 0;
            const auto bits = code == 'F' || code == 'D' ? s.v[0].lo : s.x[3];
            const auto input = jni_value(code, bits, m.classes, ref);
            access_field(env_, m, obj, &input);
            return 0;
        }
        return jni_result(s, code, access_field(env_, m, obj, nullptr));
    }

    U64 dispatch_member(Machine& s) {
        const U64 offset = s.pc - base;
        if (offset % 8) throw AbiError("unaligned JNI table entry");
        constexpr std::string_view tags = "LZBCSIJFDV";
        // JNI specifies contiguous direct/V/A triplets and ordered field
        // accessors. Check the layout against the NDK at build time.
#define SLOT(Name) offsetof(JNINativeInterface, Name)
        if (offset == SLOT(GetMethodID) || offset == SLOT(GetStaticMethodID) ||
            offset == SLOT(GetFieldID) || offset == SLOT(GetStaticFieldID))
            return handles_.lookup(env_, checked_class(s.x[1]), ascii(s, s.x[2]), ascii(s, s.x[3]),
                                   offset == SLOT(GetMethodID) || offset == SLOT(GetStaticMethodID),
                                   offset == SLOT(GetStaticMethodID) || offset == SLOT(GetStaticFieldID));
        if (offset - SLOT(NewObject) <= 16)
            return method_call(s, Dispatch::Construct, ArgForm((offset - SLOT(NewObject)) / 8), 'V');
#define METHODS(First, Last, Mode) \
        static_assert(SLOT(Last) - SLOT(First) == (tags.size() * 3 - 1) * 8); \
        if (offset - SLOT(First) <= SLOT(Last) - SLOT(First)) { \
            const auto index = (offset - SLOT(First)) / 8; \
            return method_call(s, Dispatch::Mode, ArgForm(index % 3), tags[index / 3]); \
        }
        METHODS(CallObjectMethod, CallVoidMethodA, Virtual)
        METHODS(CallNonvirtualObjectMethod, CallNonvirtualVoidMethodA, Nonvirtual)
        METHODS(CallStaticObjectMethod, CallStaticVoidMethodA, Static)
#undef METHODS
#define FIELDS(First, Last, Stat, Write) \
        static_assert(SLOT(Last) - SLOT(First) == (tags.size() - 2) * 8); \
        if (offset - SLOT(First) <= SLOT(Last) - SLOT(First)) \
            return field(s, Stat, Write, tags[(offset - SLOT(First)) / 8]);
        FIELDS(GetObjectField, GetDoubleField, false, false)
        FIELDS(SetObjectField, SetDoubleField, false, true)
        FIELDS(GetStaticObjectField, GetStaticDoubleField, true, false)
        FIELDS(SetStaticObjectField, SetStaticDoubleField, true, true)
#undef FIELDS
#undef SLOT
        throw AbiError("unsupported JNI table entry");
    }

public:
    JniCall(GuestProcess& process, JavaHandles& handles, JNIEnv* env, JavaVM* vm, bool returns_object)
        : buffers_(handles.spare_buffer, loan_region), process_(process), handles_(handles),
          returns_object_(returns_object), env_(env), vm_(vm) {}
    ~JniCall() override {
        // A trap can bypass the guest's PopLocalFrame. Do not let these
        // frames survive the trampoline, including on a pending exception.
        while (!frames_.empty()) {
            env_->PopLocalFrame(nullptr);
            frames_.pop_back();
        }
    }

    U64 token(jobject value) { return refs_.add(value); }
    jobject raw(U64 value) const {
        return JavaHandles::is_global(value) ? handles_.global(value) : refs_.get(value);
    }
    // Hold weak arguments across type checks, Java calls and any reentry.
    // The guard in invoke releases them after this one JNI operation.
    jobject object(U64 value) {
        auto obj = raw(value);
        if (!JavaHandles::is_weak(value)) return obj;
        auto local = env_->NewLocalRef(obj);
        if (local) pins_.push_back(local);
        else if (env_->ExceptionCheck()) throw AbiError("cannot promote weak JNI reference");
        return local;
    }
    void finish(U64 value) override {
        if (!returns_object_ || !value || env_->ExceptionCheck()) return;
        auto obj = raw(value);
        result_ = JavaHandles::is_global(value) ? env_->NewLocalRef(obj) : obj;
        while (!frames_.empty()) result_ = pop(result_);
    }
    jobject result() const { return result_; }
    bool uses_checked_writes() const noexcept override { return true; }
    void prepare(Machine& state) override {
        static const auto table = tables();
        Region region{env_addr, false, {}};
        // The immutable table lives for the lifetime of the plugin. Alias
        // without a control block so a call needs no refcount operations.
        region.share(std::shared_ptr<const Byte>{}, table);
        table_region = state.regions.size();
        state.regions.push_back(std::move(region));
    }

    void invoke(Machine& state) override {
        OB_SAMPLE_SERVICE();
        if (state.pc == vm_gate + offsetof(JNIInvokeInterface, GetEnv)) {
            if (state.x[0] != vm_addr || (!vm_ && (!env_ || env_->GetJavaVM(&vm_) != JNI_OK)))
                throw AbiError("invalid guest JavaVM");
            JNIEnv* env = nullptr;
            const auto rc = vm_->GetEnv(reinterpret_cast<void**>(&env), static_cast<jint>(state.x[2]));
            if (rc == JNI_OK) env_ = env;
            put(state, state.x[1], rc == JNI_OK ? env_addr : 0);
            state.x[0] = static_cast<U64>(rc);
            return;
        }
        if (!env_ || state.x[0] != env_addr) throw AbiError("invalid guest JNIEnv");
        if (env_->ExceptionCheck()) {
            switch (state.pc - base) {
                case offsetof(JNINativeInterface, ExceptionCheck):
                case offsetof(JNINativeInterface, ExceptionOccurred):
                case offsetof(JNINativeInterface, ExceptionClear):
                case offsetof(JNINativeInterface, ReleaseStringUTFChars):
                case offsetof(JNINativeInterface, ReleaseStringChars):
                case offsetof(JNINativeInterface, ReleaseStringCritical):
                case offsetof(JNINativeInterface, DeleteGlobalRef):
                case offsetof(JNINativeInterface, DeleteWeakGlobalRef):
                case offsetof(JNINativeInterface, PopLocalFrame):
                case offsetof(JNINativeInterface, DeleteLocalRef): break;
                default:
                    if ((state.pc - base < offsetof(JNINativeInterface, ReleaseBooleanArrayElements) ||
                         state.pc - base > offsetof(JNINativeInterface, ReleaseDoubleArrayElements)) &&
                        state.pc - base != offsetof(JNINativeInterface, ReleasePrimitiveArrayCritical))
                        throw AbiError("pending Java exception");
            }
        }
        struct Unpin {
            JNIEnv* env;
            std::vector<jobject>& pins;
            ~Unpin() {
                for (auto pin : pins) env->DeleteLocalRef(pin);
                pins.clear();
            }
        } unpin{env_, pins_};
        U64 value = 0;
        switch (state.pc - base) {
            case offsetof(JNINativeInterface, GetVersion): value = env_->GetVersion(); break;
            case offsetof(JNINativeInterface, FindClass):
                value = token(env_->FindClass(ascii(state, state.x[1]).c_str()));
                break;
            case offsetof(JNINativeInterface, RegisterNatives): value = register_natives(state); break;
            case offsetof(JNINativeInterface, EnsureLocalCapacity):
                value = capacity(static_cast<jint>(state.x[1]), false);
                break;
            case offsetof(JNINativeInterface, PushLocalFrame):
                value = capacity(static_cast<jint>(state.x[1]), true);
                break;
            case offsetof(JNINativeInterface, PopLocalFrame):
                value = token(pop(raw(state.x[1])));
                break;
            case offsetof(JNINativeInterface, GetSuperclass):
                value = token(env_->GetSuperclass(checked_class(state.x[1])));
                break;
            case offsetof(JNINativeInterface, IsAssignableFrom):
                value = env_->IsAssignableFrom(checked_class(state.x[1]), checked_class(state.x[2]));
                break;
            case offsetof(JNINativeInterface, NewGlobalRef):
                value = handles_.keep(env_, raw(state.x[1]));
                break;
            case offsetof(JNINativeInterface, DeleteGlobalRef): handles_.drop(env_, state.x[1]); break;
            case offsetof(JNINativeInterface, NewWeakGlobalRef):
                value = handles_.keep(env_, object(state.x[1]), true);
                break;
            case offsetof(JNINativeInterface, DeleteWeakGlobalRef): handles_.drop(env_, state.x[1], true); break;
            case offsetof(JNINativeInterface, GetObjectRefType):
                value = !raw(state.x[1]) ? JNIInvalidRefType :
                         JavaHandles::is_weak(state.x[1]) ? JNIWeakGlobalRefType :
                         JavaHandles::is_global(state.x[1]) ? JNIGlobalRefType : JNILocalRefType;
                break;
            case offsetof(JNINativeInterface, DeleteLocalRef): release(state.x[1]); break;
            case offsetof(JNINativeInterface, NewLocalRef):
                value = token(env_->NewLocalRef(raw(state.x[1])));
                break;
            case offsetof(JNINativeInterface, IsSameObject):
                value = env_->IsSameObject(raw(state.x[1]), raw(state.x[2]));
                break;
            case offsetof(JNINativeInterface, IsInstanceOf):
                value = env_->IsInstanceOf(object(state.x[1]), checked_class(state.x[2]));
                break;
            case offsetof(JNINativeInterface, ExceptionOccurred): value = token(env_->ExceptionOccurred()); break;
            case offsetof(JNINativeInterface, ExceptionClear): env_->ExceptionClear(); break;
            case offsetof(JNINativeInterface, Throw):
                value = env_->Throw(cast<jthrowable>(state.x[1], "java/lang/Throwable"));
                break;
            case offsetof(JNINativeInterface, ThrowNew): {
                auto cls = checked_class(state.x[1]);
                auto parent = env_->FindClass("java/lang/Throwable");
                if (!parent) throw AbiError("Throwable unavailable");
                const auto valid = env_->IsAssignableFrom(cls, parent);
                env_->DeleteLocalRef(parent);
                if (!valid) throw AbiError("expected a throwable class");
                const auto msg = state.x[2] ? string_bytes(state, state.x[2], false) : std::string{};
                decode_utf(msg); // Never pass malformed modified UTF-8 to ART.
                value = env_->ThrowNew(cls, state.x[2] ? msg.c_str() : nullptr);
                break;
            }
            case offsetof(JNINativeInterface, GetObjectClass): {
                auto obj = object(state.x[1]);
                if (!obj) throw AbiError("expected a non-null object");
                value = token(env_->GetObjectClass(obj));
                break;
            }
            case offsetof(JNINativeInterface, GetJavaVM):
                if (env_->GetJavaVM(&vm_) != JNI_OK) throw AbiError("JavaVM unavailable");
                put(state, state.x[1], vm_addr);
                break;
            case offsetof(JNINativeInterface, NewString): value = new_string(state, false); break;
            case offsetof(JNINativeInterface, NewStringUTF): value = new_string(state, true); break;
            case offsetof(JNINativeInterface, GetStringLength):
                value = length_of(state.x[1], cast<jstring>(state.x[1], "java/lang/String"));
                break;
            case offsetof(JNINativeInterface, GetStringUTFLength): value = string_data(state, true, false, true); break;
            case offsetof(JNINativeInterface, GetStringRegion): value = string_data(state, false, true); break;
            case offsetof(JNINativeInterface, GetStringUTFRegion): value = string_data(state, true, true); break;
            case offsetof(JNINativeInterface, GetStringChars): value = string_data(state, false, false); break;
            case offsetof(JNINativeInterface, GetStringUTFChars): value = string_data(state, true, false); break;
            case offsetof(JNINativeInterface, ReleaseStringChars):
                buffers_.release(state, 'T', false, [](auto) {});
                break;
            case offsetof(JNINativeInterface, ReleaseStringUTFChars):
                buffers_.release(state, 'U', false, [](auto) {});
                break;
            case offsetof(JNINativeInterface, GetStringCritical):
                value = string_data(state, false, false, false, 'K');
                break;
            case offsetof(JNINativeInterface, ReleaseStringCritical):
                buffers_.release(state, 'K', false, [](auto) {});
                break;
            case offsetof(JNINativeInterface, GetPrimitiveArrayCritical):
                value = get_critical(state);
                break;
            case offsetof(JNINativeInterface, ReleasePrimitiveArrayCritical):
                release_elements(state, 'P');
                break;
            case offsetof(JNINativeInterface, GetArrayLength):
                value = array_length(state.x[1], array(state.x[1]));
                break;
            case offsetof(JNINativeInterface, NewObjectArray):
                value = new_object_array(state);
                break;
            case offsetof(JNINativeInterface, GetObjectArrayElement):
                value = token(env_->GetObjectArrayElement(cast<jobjectArray>(state.x[1], "[Ljava/lang/Object;"),
                                                           static_cast<jsize>(state.x[2])));
                break;
            case offsetof(JNINativeInterface, SetObjectArrayElement):
                env_->SetObjectArrayElement(cast<jobjectArray>(state.x[1], "[Ljava/lang/Object;"),
                                            static_cast<jsize>(state.x[2]), object(state.x[3]));
                break;
#define ARRAY_CALL(Name, T, Desc, Api, Op) \
            case offsetof(JNINativeInterface, Api): \
                value = primitive<T, T##Array, &JNIEnv::New##Name##Array, \
                                  &JNIEnv::Get##Name##ArrayRegion, &JNIEnv::Set##Name##ArrayRegion>(state, Desc, Op); \
                break;
#define ARRAY_FAMILY(Name, T, Desc) \
            ARRAY_CALL(Name, T, Desc, New##Name##Array, 0) \
            ARRAY_CALL(Name, T, Desc, Get##Name##ArrayRegion, 1) \
            ARRAY_CALL(Name, T, Desc, Set##Name##ArrayRegion, 2) \
            ARRAY_CALL(Name, T, Desc, Get##Name##ArrayElements, 3) \
            ARRAY_CALL(Name, T, Desc, Release##Name##ArrayElements, 4)
            ARRAY_FAMILY(Boolean, jboolean, "[Z")
            ARRAY_FAMILY(Byte, jbyte, "[B")
            ARRAY_FAMILY(Char, jchar, "[C")
            ARRAY_FAMILY(Short, jshort, "[S")
            ARRAY_FAMILY(Int, jint, "[I")
            ARRAY_FAMILY(Long, jlong, "[J")
            ARRAY_FAMILY(Float, jfloat, "[F")
            ARRAY_FAMILY(Double, jdouble, "[D")
#undef ARRAY_FAMILY
#undef ARRAY_CALL
            case offsetof(JNINativeInterface, ExceptionCheck): value = env_->ExceptionCheck(); break;
            default: value = dispatch_member(state); break;
        }
        state.x[0] = value;
    }
};
} // namespace

U64 invoke(GuestProcess& process, JavaHandles& handles, GuestProcess::Thread thread,
           const Method& method, GeneralPlan plan, const HostArgs& host) {
    const bool lifecycle = method.kind == Kind::Load || method.kind == Kind::Unload;
    const bool critical = method.kind == Kind::Critical;
    auto* env = lifecycle || critical ? nullptr : reinterpret_cast<JNIEnv*>(host.gpr[0]);
    auto* vm = lifecycle ? reinterpret_cast<JavaVM*>(host.gpr[0]) : nullptr;
    JniCall services(process, handles, env, vm, method.shorty.front() == 'L');
    if (plan.count) {
        CallFrame::General regs{};
        if (!critical) regs[0] = env_addr;
        for (unsigned i = critical ? 0 : 1; i < plan.count; ++i) {
            const auto bits = host.gpr[i];
            const auto mask = 1u << i;
            if (plan.refs & mask) regs[i] = services.token(reinterpret_cast<jobject>(bits));
            else if (plan.narrow & mask) regs[i] = U64(static_cast<jint>(bits));
            else regs[i] = bits;
        }
        OB_SAMPLE_POINT(Arguments);
        const auto value = process.call_general(thread, method.address, regs, plan.result, call_budget,
                                                critical ? nullptr : &services).value.lo;
        OB_SAMPLE_POINT(Commit);
        return method.shorty.front() == 'L' ? reinterpret_cast<U64>(services.result()) : value;
    }
    Scratch<AbiValue> args(method.shorty.size() + 1);
    auto* first = args.data();
    auto* next = first;
    std::size_t gp = 0, fp = 0, stack = 0;
    if (!critical) {
        *next++ = AbiValue::integer(lifecycle ? vm_addr : env_addr);
        *next++ = AbiValue::integer(lifecycle ? U64(0) : services.token(reinterpret_cast<jobject>(host.gpr[1])));
        gp = 2;
    }
    for (char ch : std::string_view(method.shorty).substr(1)) {
        const bool floating = ch == 'F' || ch == 'D';
        const U64 bits = floating && fp < 8 ? host.fp[fp++] :
                         !floating && gp < 6 ? host.gpr[gp++] : host.overflow[stack++];
        switch (ch) {
            case 'B': *next++ = AbiValue::integer(static_cast<jbyte>(bits)); break;
            case 'Z': *next++ = AbiValue::integer(static_cast<jboolean>(bits)); break;
            case 'C': *next++ = AbiValue::integer(static_cast<jchar>(bits)); break;
            case 'S': *next++ = AbiValue::integer(static_cast<jshort>(bits)); break;
            case 'I': *next++ = AbiValue::integer(static_cast<jint>(bits)); break;
            case 'L': *next++ = AbiValue::integer(services.token(reinterpret_cast<jobject>(bits))); break;
            case 'F': *next++ = {AbiType::F32, Word(bits)}; break;
            default: *next++ = {type(ch), bits}; break;
        }
    }
    const char result = method.shorty.front();
    // Budgets include libc, allocation and JNI transfer costs. Even an empty
    // deflate stream needs more than 200k units to initialize NDK zlib.
    OB_SAMPLE_POINT(Arguments);
    const auto value = process.call_at(thread, method.address, {first, next}, type(result), {}, call_budget,
                                       critical ? nullptr : &services).value.lo;
    OB_SAMPLE_POINT(Commit);
    return result == 'L' ? reinterpret_cast<U64>(services.result()) : value;
}
} // namespace ob::art
