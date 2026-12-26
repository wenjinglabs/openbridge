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

class JavaHandles {
    JavaVM* vm_{};
    std::array<jclass, 11> boot_classes_{};
    std::map<U64, jobject> globals_;
    std::map<U64, Member> members_;
    void remember_vm(JNIEnv* env);
public:
    // Reuse one small released allocation per library, never its guest address.
    std::vector<Byte> spare_buffer;
    jclass boot_class(JNIEnv* env, const char* descriptor);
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
