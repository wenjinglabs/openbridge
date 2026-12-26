#pragma once
#include "call.hpp"

namespace ob::art {
enum class Kind { Regular, Critical, Load, Unload };
struct Method {
    std::string name, shorty;
    Kind kind;
    U64 address{};
    bool registered{};
};
void validate(const Method& method);
// For validated shorties only. No actual argument or JNI pointer is cached.
struct GeneralPlan {
    AbiType result{};
    Byte count{}, refs{}, narrow{};
    static GeneralPlan bind(const Method& method);
};
std::string field_class(std::string_view descriptor);
// Optional ordered list of reference parameter classes for JNI argument checks.
std::string descriptor_shorty(std::string_view descriptor, std::vector<std::string>* classes = nullptr);
AbiType type(char code);
} // namespace ob::art
