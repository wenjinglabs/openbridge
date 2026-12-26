#pragma once
#include "signature.hpp"
#include <jni.h>
#include <array>
#include <map>

namespace ob::art {
// One table per loaded library. Operations are serialized by GuestProcess
// until finish(), and unload requires zero active trampolines. The guest
// only sees non-recycled numeric tokens, never an ART pointer.
struct Member {
    jclass owner{};
    jmethodID method{};
    jfieldID field{};
    bool is_static{}, constructor{};
    std::string shorty;
    std::vector<std::string> classes;
};

// Only these bootstrap types can be reused across class loaders. All callers
// know their descriptors at compile time, including the primitive array tags.
class BootType {
    static constexpr std::string_view names[] = {
        "java/lang/String", "[B", "[F", "[I", "[C", "[J", "[D", "[S", "[Z",
        "[Ljava/lang/Object;", "java/lang/Throwable"
    };
    Byte index_{};
public:
    static constexpr auto count = std::size(names);
    consteval BootType(std::string_view name) {
        while (index_ < count && names[index_] != name) ++index_;
        if (index_ == count) throw "expected a bootstrap class";
    }
    consteval BootType(const char* name) : BootType(std::string_view(name)) {}
    Byte index() const { return index_; }
    const char* name() const { return names[index_].data(); }
    char tag() const { return name()[1]; }
};

class JavaHandles {
    JavaVM* vm_{};
    std::array<jclass, BootType::count> boot_classes_{};
    std::map<U64, jobject> globals_;
    std::map<U64, Member> members_;
    void remember_vm(JNIEnv* env);
    jclass load_boot_class(JNIEnv* env, BootType type);
public:
    // Reuse one small released allocation per library, never its guest address.
    std::vector<Byte> spare_buffer;
    jclass boot_class(JNIEnv* env, BootType type) {
        auto cls = boot_classes_[type.index()];
        return cls ? cls : load_boot_class(env, type);
    }
    static bool is_weak(U64 value) { return (value >> 56) == 0x73; }
    static bool is_global(U64 value) { return (value >> 56) == 0x71 || is_weak(value); }
    U64 keep(JNIEnv* env, jobject obj, bool weak = false);
    jobject global(U64 value) const;
    void drop(JNIEnv* env, U64 value, bool weak = false);
    U64 lookup(JNIEnv* env, jclass owner, const std::string& name, const std::string& signature,
               bool method, bool is_static);
    const Member& member(U64 value) const;
    void release();
};

enum class Dispatch { Virtual, Nonvirtual, Static, Construct };
jvalue invoke_method(JNIEnv* env, const Member& member, Dispatch mode, jobject obj, const jvalue* args);
jvalue access_field(JNIEnv* env, const Member& member, jobject obj, const jvalue* input);
} // namespace ob::art
