#include "runtime_internal.hpp"
#include <algorithm>
#include <cstring>
#include <string>
#ifdef __ANDROID__
#include <android/api-level.h>
#include <sys/system_properties.h>
#endif

namespace ob::runtime {
namespace {
constexpr std::size_t legacy_name = 32, legacy_value = 92;
#ifdef __ANDROID__
static_assert(PROP_NAME_MAX == legacy_name && PROP_VALUE_MAX == legacy_value);
#endif

// Architecture is a property of this translation target. All other Android
// lookups use the actual calling application's view of Bionic's property area.
const char* fixed_value(std::string_view name) {
    if (name == "ro.arch") return "arm64";
    if (name == "ro.product.cpu.abi") return "arm64-v8a";
#ifndef __ANDROID__
    if (name == "ro.build.version.sdk") return "36";
#endif
    return nullptr;
}

struct Property {
    std::string name;
    const char* fixed{};
#ifdef __ANDROID__
    const prop_info* native{};
#endif

    explicit Property(std::string key) : name(std::move(key)), fixed(fixed_value(name)) {
#ifdef __ANDROID__
        if (!fixed) native = __system_property_find(name.c_str());
#endif
    }
    bool present() const {
#ifdef __ANDROID__
        if (native) return true;
#endif
        return fixed != nullptr;
    }
    Word serial() const {
#ifdef __ANDROID__
        if (native) return __system_property_serial(native);
#endif
        return Word(std::strlen(fixed)) << 24;
    }
    std::string legacy() const {
#ifdef __ANDROID__
        if (native) {
            char data[legacy_value];
            const auto length = __system_property_read(native, nullptr, data);
            return std::string(data, length);
        }
#endif
        return fixed ? fixed : "";
    }
};

void write_string(Machine& s, U64 address, std::string_view data) {
    if (!charge(s, data.size() + 1)) return;
    const auto dst = s.write(address, data.size() + 1);
    if (dst.empty()) return fail(s, Fault::Write, address);
    if (!data.empty()) std::memcpy(dst.data(), data.data(), data.size());
    dst.back() = 0;
}
} // namespace

// A prop_info* may be cached in guest globals for the life of the image.
// Return an opaque, image-specific guest token. Native pointers never escape.
struct Properties {
    explicit Properties(U64 image) : base(0x5800000000000000ULL | (image << 20)) {}
    const U64 base;
    std::mutex mutex;
    std::vector<std::unique_ptr<const Property>> entries;

    U64 remember(Machine& s, Property entry) {
        if (!entry.present()) return 0;
        std::lock_guard lock(mutex);
        for (std::size_t i = 0; i < entries.size(); ++i)
            if (entries[i]->name == entry.name) return base + i * 4;
        if (entries.size() == (1u << 18)) {
            fail(s, Fault::Runtime, s.pc);
            return 0;
        }
        entries.push_back(std::make_unique<Property>(std::move(entry)));
        return base + (entries.size() - 1) * 4;
    }

    const Property* lookup(Machine& s) {
        const auto offset = s.x[0] - base;
        std::lock_guard lock(mutex);
        if (!(offset & 3) && offset / 4 < entries.size()) return entries[offset / 4].get();
        fail(s, Fault::Runtime, s.x[0]);
        return nullptr;
    }
};

std::shared_ptr<Properties> make_properties(const Imports& mask, U64 image_id) {
    if (!imports(mask, Service::PropertyFind, Service::PropertySerial)) return {};
    return std::make_shared<Properties>(image_id);
}

void property_service(Machine& s, Properties* properties, Service service) {
    if (service == Service::ApiLevel) {
#ifdef __ANDROID__
        s.x[0] = Word(android_get_device_api_level());
#else
        s.x[0] = 36;
#endif
        return;
    }
    if (service == Service::PropertyArea) {
#ifdef __ANDROID__
        s.x[0] = __system_property_area_serial();
#else
        s.x[0] = 1;
#endif
        return;
    }
    if (service == Service::Property || service == Service::PropertyFind) {
        const auto bytes = s.read_window(s.x[0], 4096);
        const auto end = std::find(bytes.begin(), bytes.end(), Byte(0));
        if (end == bytes.end()) return fail(s, Fault::Read, s.x[0] + bytes.size());
        const auto size = std::size_t(end - bytes.begin());
        if (!charge(s, size + 1)) return;
        Property entry(std::string(reinterpret_cast<const char*>(bytes.data()), size));
        if (service == Service::PropertyFind) {
            s.x[0] = properties->remember(s, std::move(entry));
            return;
        }
        const auto value = entry.legacy();
        write_string(s, s.x[1], value);
        if (s.fault == Fault::None) s.x[0] = value.size();
        return;
    }
    const auto* entry = properties->lookup(s);
    if (!entry) return;
    if (service == Service::PropertySerial) {
        s.x[0] = entry->serial();
        return;
    }
    if (s.x[1]) write_string(s, s.x[1], std::string_view(entry->name).substr(0, legacy_name - 1));
    if (s.fault != Fault::None) return;
    const auto value = entry->legacy();
    write_string(s, s.x[2], value);
    if (s.fault == Fault::None) s.x[0] = value.size();
}

PropertySnapshot property_snapshot(Machine& s, Properties* properties) {
    const auto* entry = properties->lookup(s);
    if (!entry) return {};
    PropertySnapshot result;
    // Copy the consistent (name, value, serial) tuple before entering guest
    // code. Bionic is free to discard the value buffer as soon as we return.
    auto capture = [](void* cookie, const char* name, const char* value, Word serial) {
        auto& snapshot = *static_cast<PropertySnapshot*>(cookie);
        snapshot.value_offset = std::strlen(name) + 1;
        const auto length = std::strlen(value) + 1;
        snapshot.bytes.resize(snapshot.value_offset + length);
        std::memcpy(snapshot.bytes.data(), name, snapshot.value_offset);
        std::memcpy(snapshot.bytes.data() + snapshot.value_offset, value, length);
        snapshot.serial = serial;
    };
#ifdef __ANDROID__
    if (entry->native) __system_property_read_callback(entry->native, capture, &result);
    else
#endif
    capture(&result, entry->name.c_str(), entry->fixed, entry->serial());
    if (!charge(s, result.bytes.size())) return {};
    return result;
}
} // namespace ob::runtime
