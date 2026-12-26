#pragma once
#include "function.hpp"
#include "call.hpp"
#include <cstring>

namespace ob {
// The AArch64 JNI family always orders its entries as (...), (va_list), (jvalue*).
enum class ArgForm : unsigned { Direct, List, Array };

class VarArgs {
    const Machine& state_;
    const ArgForm form_;
    unsigned gp_, fp_{};
    // Android ARM64 passes a pointer to the 32-byte AAPCS64 va_list.
    struct List {
        U64 stack, gr_top, vr_top;
        std::int32_t gr_offs, vr_offs;
    } list_{};
    static_assert(sizeof(List) == 32);

    template<class T> T read(U64 address) const {
        if (address & 7) throw AbiError("unaligned guest variable arguments");
        auto bytes = state_.read(address, sizeof(T));
        if (bytes.empty()) throw AbiError("unmapped guest variable arguments");
        T value;
        std::memcpy(&value, bytes.data(), sizeof(value));
        return value;
    }
    U64 stacked() {
        const auto value = read<U64>(list_.stack);
        list_.stack += 8;
        return value;
    }
public:
    U64 fetch(bool fp = false) {
        if (form_ == ArgForm::Direct) {
            if (!fp && gp_ < 8) return state_.x[gp_++];
            if (fp && fp_ < 8) return state_.v[fp_++].lo;
        } else if (form_ == ArgForm::List) {
            auto& offset = fp ? list_.vr_offs : list_.gr_offs;
            const int stride = fp ? 16 : 8;
            if (offset < 0) {
                const auto top = fp ? list_.vr_top : list_.gr_top;
                if (offset < -8 * stride || offset % stride || top < U64(-offset))
                    throw AbiError("invalid guest va_list offset");
                const auto value = read<U64>(top - U64(-offset));
                offset += stride;
                return value;
            }
        }
        return stacked();
    }
    ArgForm form() const { return form_; }
    VarArgs(const Machine& s, ArgForm form, unsigned first)
        : state_(s), form_(form), gp_(first) {
        if (first >= 8) throw AbiError("invalid variable argument index");
        if (form == ArgForm::List) list_ = read<List>(s.x[first]);
        else list_.stack = form == ArgForm::Array ? s.x[first] : s.sp;
    }
};
} // namespace ob
