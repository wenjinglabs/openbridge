#include "members.hpp"
#include <atomic>

namespace ob::art {
namespace {
U64 next(U64 tag) {
    static std::atomic<U64> counter{1};
    const auto value = counter.fetch_add(1, std::memory_order_relaxed);
    if (value >> 56) throw AbiError("guest JNI handle space exhausted");
    return (tag << 56) | value;
}
} // namespace

void JavaHandles::remember_vm(JNIEnv* env) {
    if (!vm_ && env->GetJavaVM(&vm_) != JNI_OK) throw AbiError("JavaVM unavailable");
}

jclass JavaHandles::boot_class(JNIEnv* env, const char* descriptor) {
    // Only bootstrap types can be shared across guest class loaders.
    static constexpr std::string_view names[] = {
        "java/lang/String", "[B", "[F", "[I", "[C", "[J", "[D", "[S", "[Z",
        "[Ljava/lang/Object;", "java/lang/Throwable"
    };
    static_assert(std::size(names) == std::tuple_size_v<decltype(boot_classes_)>);
    const std::string_view name(descriptor);
    for (std::size_t i = 0; i < std::size(names); ++i) {
        if (name != names[i]) continue;
        auto& cached = boot_classes_[i];
        if (!cached) {
            remember_vm(env);
            auto local = env->FindClass(descriptor);
            if (!local) throw AbiError("Java class unavailable");
            cached = static_cast<jclass>(env->NewGlobalRef(local));
            env->DeleteLocalRef(local);
            if (!cached) throw AbiError("cannot cache Java class");
        }
        return cached;
    }
    throw AbiError("expected a bootstrap class");
}

U64 JavaHandles::keep(JNIEnv* env, jobject obj, bool weak) {
    if (!obj) return 0;
    if (globals_.size() >= 4096) throw AbiError("global JNI reference limit");
    remember_vm(env);
    const U64 id = next(weak ? 0x73 : 0x71);
    auto [it, inserted] = globals_.emplace(id, nullptr);
    it->second = weak ? env->NewWeakGlobalRef(obj) : env->NewGlobalRef(obj);
    if (it->second) return id;
    globals_.erase(it);
    return 0;
}

jobject JavaHandles::global(U64 value) const {
    const auto it = globals_.find(value);
    if (it == globals_.end()) throw AbiError("unknown guest global reference");
    return it->second;
}

void JavaHandles::drop(JNIEnv* env, U64 value, bool weak) {
    if (!value) return;
    auto obj = global(value);
    if (weak != is_weak(value)) throw AbiError("wrong JNI global reference type");
    if (weak) env->DeleteWeakGlobalRef(obj);
    else env->DeleteGlobalRef(obj);
    globals_.erase(value);
}

U64 JavaHandles::lookup(JNIEnv* env, jclass owner, const std::string& name, const std::string& signature,
                        bool method, bool is_static) {
    Member item;
    item.is_static = is_static;
    item.constructor = method && !is_static && name == "<init>";
    if (name.empty() || (!item.constructor && name.find_first_of("./;[<>") != name.npos))
        throw AbiError("invalid JNI member name");
    if (method) {
        item.shorty = descriptor_shorty(signature, &item.classes);
        if (item.constructor && item.shorty[0] != 'V') throw AbiError("invalid constructor descriptor");
        item.method = is_static ? env->GetStaticMethodID(owner, name.c_str(), signature.c_str())
                                : env->GetMethodID(owner, name.c_str(), signature.c_str());
        if (!item.method) return 0;
    } else {
        auto cls = field_class(signature);
        item.shorty = cls.empty() ? signature[0] : 'L';
        if (!cls.empty()) item.classes.push_back(std::move(cls));
        item.field = is_static ? env->GetStaticFieldID(owner, name.c_str(), signature.c_str())
                               : env->GetFieldID(owner, name.c_str(), signature.c_str());
        if (!item.field) return 0;
    }
    // A lookup can initialize the class and reenter native code. Resolve all
    // such callbacks before searching or installing the persistent record.
    for (const auto& [id, old] : members_) {
        if (old.method == item.method && old.field == item.field && old.is_static == is_static &&
            env->IsSameObject(old.owner, owner)) return id;
    }
    if (members_.size() >= 4096) throw AbiError("JNI member limit");
    remember_vm(env);
    const U64 id = next(0x72);
    auto [it, inserted] = members_.emplace(id, std::move(item));
    it->second.owner = static_cast<jclass>(env->NewGlobalRef(owner));
    if (it->second.owner) return id;
    members_.erase(it);
    return 0;
}

const Member& JavaHandles::member(U64 value) const {
    const auto it = members_.find(value);
    if (it == members_.end()) throw AbiError("unknown guest JNI member");
    return it->second;
}

void JavaHandles::release() {
    // Only called on explicit unload. Static destruction can occur after the
    // VM is gone and must never use its JavaVM or JNIEnv.
    if (!vm_) return;
    JNIEnv* env = nullptr;
    const auto status = vm_->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6);
    if (status == JNI_EDETACHED && vm_->AttachCurrentThread(&env, nullptr) != JNI_OK)
        throw AbiError("cannot attach to release JNI handles");
    if (!env) throw AbiError("cannot release JNI handles");
    for (auto& [id, ref] : globals_) {
        if (is_weak(id)) env->DeleteWeakGlobalRef(ref);
        else env->DeleteGlobalRef(ref);
    }
    for (auto& [id, member] : members_) env->DeleteGlobalRef(member.owner);
    for (auto& cls : boot_classes_) {
        if (cls) env->DeleteGlobalRef(cls);
        cls = nullptr;
    }
    globals_.clear();
    members_.clear();
    if (status == JNI_EDETACHED) vm_->DetachCurrentThread();
    vm_ = nullptr;
}

// The signatures have already been checked. Always use host JNI's A variant.
// Neither guest argument pointers nor guest register-save areas reach ART.
#define VALUE_TYPES(X) \
    X('L', Object, l) X('Z', Boolean, z) X('B', Byte, b) X('C', Char, c) \
    X('S', Short, s) X('I', Int, i) X('J', Long, j) X('F', Float, f) X('D', Double, d)

jvalue invoke_method(JNIEnv* env, const Member& m, Dispatch mode, jobject obj, const jvalue* args) {
    jvalue out{};
    if (mode == Dispatch::Construct) {
        out.l = env->NewObjectA(m.owner, m.method, args);
        return out;
    }
#define CALL(Name) \
    (mode == Dispatch::Static ? env->CallStatic##Name##MethodA(m.owner, m.method, args) : \
     mode == Dispatch::Nonvirtual ? env->CallNonvirtual##Name##MethodA(obj, m.owner, m.method, args) : \
     env->Call##Name##MethodA(obj, m.method, args))
#define ENTRY(Tag, Name, Slot) case Tag: out.Slot = CALL(Name); break;
    switch (m.shorty[0]) {
        VALUE_TYPES(ENTRY)
        case 'V': CALL(Void); break;
        default: throw AbiError("unknown JNI return type");
    }
#undef ENTRY
#undef CALL
    return out;
}

jvalue access_field(JNIEnv* env, const Member& m, jobject obj, const jvalue* input) {
    jvalue out{};
#define ENTRY(Tag, Name, Slot) \
    case Tag: \
        if (input) { \
            if (m.is_static) env->SetStatic##Name##Field(m.owner, m.field, input->Slot); \
            else env->Set##Name##Field(obj, m.field, input->Slot); \
        } else { \
            out.Slot = m.is_static ? env->GetStatic##Name##Field(m.owner, m.field) \
                                    : env->Get##Name##Field(obj, m.field); \
        } \
        break;
    switch (m.shorty[0]) {
        VALUE_TYPES(ENTRY)
        default: throw AbiError("unknown JNI field type");
    }
#undef ENTRY
    return out;
}
#undef VALUE_TYPES
} // namespace ob::art
