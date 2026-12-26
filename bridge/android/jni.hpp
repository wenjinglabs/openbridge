#pragma once
#include "process.hpp"
#include "signature.hpp"
#include <jni.h>

namespace ob::art {
struct HostArgs {
    U64 gpr[6], fp[8];
    const U64* overflow;
};
static_assert(sizeof(HostArgs) == 120 && offsetof(HostArgs, overflow) == 112);
void* register_target(GuestProcess& process, Method method);
class JavaHandles;
U64 invoke(GuestProcess& process, JavaHandles& handles, GuestProcess::Thread thread,
           const Method& method, const HostArgs& host);
} // namespace ob::art
