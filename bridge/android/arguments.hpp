#pragma once
#include "varargs.hpp"
#include <bit>

namespace ob::art {
class JniArguments : public VarArgs {
public:
    using VarArgs::VarArgs;
    U64 next(char type) {
        const U64 value = fetch(type == 'F' || type == 'D');
        // C varargs promote float to double. A jvalue array contains raw bits.
        if (type == 'F' && form() != ArgForm::Array)
            return std::bit_cast<Word>(static_cast<float>(std::bit_cast<double>(value)));
        return value;
    }
};
} // namespace ob::art
