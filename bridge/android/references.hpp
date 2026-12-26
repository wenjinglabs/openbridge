#pragma once
#include "call.hpp"
#include <map>

namespace ob::art {
// Never recycle an issued token. Keep only live references beyond the common
// first 16, so a loop can discard many temporary frames at bounded space.
template<class Object>
class LocalRefs {
    static constexpr std::size_t max_live = 512, max_issued = 65535;
    const U64 base_;
    std::array<Object, 16> local_;
    std::size_t issued_{}, live_{};
    std::map<std::size_t, Object> extra_;

    Object slot(U64 index) const {
        if (index >= issued_) throw AbiError("unknown guest JNI reference");
        if (index < local_.size()) {
            if (local_[index]) return local_[index];
        } else {
            auto it = extra_.find(index);
            if (it != extra_.end()) return it->second;
        }
        throw AbiError("deleted guest JNI reference");
    }
public:
    explicit LocalRefs(U64 base) : base_(base) {}
    bool available(std::size_t count) const {
        return count <= max_live - live_ && count <= max_issued - issued_;
    }
    U64 add(Object value) {
        if (!value) return 0;
        if (!available(1)) throw AbiError("JNI reference limit reached");
        if (issued_ < local_.size()) local_[issued_] = value;
        else extra_.emplace(issued_, value);
        ++live_;
        return base_ + ++issued_;
    }
    Object get(U64 token) const { return token ? slot(token - base_ - 1) : Object{}; }
    Object remove(U64 token) {
        if (!token) return {};
        const auto index = token - base_ - 1;
        const auto value = slot(index);
        if (index < local_.size()) local_[index] = Object{};
        else extra_.erase(index);
        --live_;
        return value;
    }
    std::size_t mark() const { return issued_; }
    // PopLocalFrame has already removed this range from ART.
    void trim(std::size_t mark) {
        for (auto i = mark; i < local_.size() && i < issued_; ++i) {
            if (local_[i]) --live_;
            local_[i] = Object{};
        }
        while (!extra_.empty() && extra_.rbegin()->first >= mark) {
            extra_.erase(std::prev(extra_.end()));
            --live_;
        }
    }
};
} // namespace ob::art
