#include <android/api-level.h>
#include <stdint.h>
#include <string.h>
#include <sys/system_properties.h>

struct result {
    const prop_info* handle;
    unsigned depth;
    int error;
    char value[PROP_VALUE_MAX];
};

static void collect(void* cookie, const char* name, const char* value, uint32_t serial) {
    struct result* r = cookie;
    if (__system_property_find(name) != r->handle || __system_property_serial(r->handle) != serial)
        r->error = 1;
    if (r->depth) {
        --r->depth;
        __system_property_read_callback(r->handle, collect, r);
        if (strcmp(r->value, value)) r->error = 2;
    } else {
        strlcpy(r->value, value, sizeof(r->value));
    }
    if (strcmp(name, "ro.product.cpu.abi")) r->error = 3;
}

const prop_info* property_find(const char* key) { return __system_property_find(key); }
uint32_t property_serial(const prop_info* p) { return __system_property_serial(p); }
int property_read(const prop_info* p, char* key, char* dst) { return __system_property_read(p, key, dst); }
int property_get(const char* key, char* dst) { return __system_property_get(key, dst); }
uint32_t property_area(void) { return __system_property_area_serial(); }

int property_check(unsigned depth) {
    const prop_info* p = __system_property_find("ro.product.cpu.abi");
    struct result r = {p, depth, 0, {0}};
    __system_property_read_callback(p, collect, &r);
    if (r.error || strcmp(r.value, "arm64-v8a")) return 1;
    char sdk[PROP_VALUE_MAX];
    if (__system_property_get("ro.build.version.sdk", sdk) < 1) return 2;
    int level = 0;
    for (const char* v = sdk; *v; ++v) level = level * 10 + *v - '0';
    return level == android_get_device_api_level() ? level : 3;
}

static void invalid_write(void* cookie, const char* name, const char* value, uint32_t serial) {
    *(volatile char*)value = '!';
}

static void save_pointer(void* cookie, const char* name, const char* value, uint32_t serial) {
    *(const char**)cookie = value;
}

int property_fault(unsigned mode, uintptr_t address) {
    const prop_info* p = __system_property_find("ro.arch");
    const char* ptr = 0;
    if (!mode) __system_property_read_callback(p, invalid_write, 0);
    if (mode == 1) {
        __system_property_read_callback(p, save_pointer, &ptr);
        return *(volatile const char*)ptr;
    }
    if (mode == 2)
        __system_property_read_callback(p, (void (*)(void*,const char*,const char*,uint32_t))address, 0);
    return 0;
}
