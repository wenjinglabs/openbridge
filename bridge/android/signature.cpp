#include "signature.hpp"

namespace ob::art {
AbiType type(char code) {
    switch (code) {
        case 'V': return AbiType::Void;
        case 'Z': return AbiType::U8;
        case 'B': return AbiType::I8;
        case 'C': return AbiType::U16;
        case 'S': return AbiType::I16;
        case 'I': return AbiType::I32;
        case 'J': return AbiType::I64;
        case 'L': return AbiType::U64;
        case 'F': return AbiType::F32;
        case 'D': return AbiType::F64;
        default: throw AbiError("invalid JNI shorty");
    }
}

namespace {
std::string_view take_type(std::string_view& descriptor, bool result) {
    const auto initial = descriptor;
    unsigned rank = 0;
    while (descriptor.starts_with('[')) {
        if (++rank > 255) throw AbiError("invalid JNI array rank");
        descriptor.remove_prefix(1);
    }
    if (descriptor.empty()) throw AbiError("incomplete JNI descriptor");
    const char ch = descriptor.front();
    descriptor.remove_prefix(1);
    if (ch == 'L') {
        const auto end = descriptor.find(';');
        const auto name = descriptor.substr(0, end);
        if (end == descriptor.npos || name.empty() || name.starts_with('/') || name.ends_with('/') ||
            name.find("//") != name.npos || name.find_first_of(".()[") != name.npos ||
            name.find('\0') != name.npos)
            throw AbiError("invalid JNI class descriptor");
        descriptor.remove_prefix(end + 1);
    } else if (type(ch) == AbiType::Void && (rank || !result)) {
        throw AbiError("invalid void JNI descriptor");
    }
    return initial.substr(0, initial.size() - descriptor.size());
}
} // namespace

std::string field_class(std::string_view descriptor) {
    auto item = take_type(descriptor, false);
    if (!descriptor.empty()) throw AbiError("trailing JNI field descriptor data");
    if (item[0] == '[') return std::string(item);
    if (item[0] == 'L') return std::string(item.substr(1, item.size()-2));
    return {};
}

std::string descriptor_shorty(std::string_view descriptor, std::vector<std::string>* classes) {
    if (!descriptor.starts_with('(')) throw AbiError("missing JNI parameter list");
    descriptor.remove_prefix(1);
    std::string shorty = "V";
    if (classes) classes->clear();
    while (!descriptor.starts_with(')')) {
        if (shorty.size() >= CallFrame::max_arguments - 1) throw AbiError("too many JNI arguments");
        auto item = take_type(descriptor, false);
        shorty.push_back(item.size() == 1 ? item.front() : 'L');
        if (classes && shorty.back() == 'L') classes->push_back(field_class(item));
    }
    descriptor.remove_prefix(1);
    auto item = take_type(descriptor, true);
    shorty[0] = item.size() == 1 ? item.front() : 'L';
    if (!descriptor.empty()) throw AbiError("trailing JNI descriptor data");
    return shorty;
}

GeneralPlan GeneralPlan::bind(const Method& method) {
    if (method.kind != Kind::Regular && method.kind != Kind::Critical) return {};
    const bool regular = method.kind == Kind::Regular;
    if (method.shorty.empty() || method.shorty.size() > (regular ? 5u : 7u)) return {};
    GeneralPlan plan;
    plan.result = type(method.shorty[0]);
    if (regular) {
        plan.count = 2;
        plan.refs = 1 << 1;
    }
    for (const char ch : std::string_view(method.shorty).substr(1)) {
        if (ch == 'I') plan.narrow |= 1u << plan.count;
        else if (ch == 'L' && regular) plan.refs |= 1u << plan.count;
        else if (ch != 'J') return {};
        ++plan.count;
    }
    return plan;
}

void validate(const Method& method) {
    if (method.shorty.empty() || method.shorty.size() > CallFrame::max_arguments - 1)
        throw AbiError("invalid JNI signature length");
    for (std::size_t i = 0; i < method.shorty.size(); ++i) {
        const char ch = method.shorty[i];
        if (type(ch) == AbiType::Void && i) throw AbiError("void JNI parameter");
        if (ch == 'L' && method.kind == Kind::Critical) throw AbiError("reference in critical native");
    }
}
} // namespace ob::art
