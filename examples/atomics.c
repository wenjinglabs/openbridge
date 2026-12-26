#include <errno.h>
#include <stdatomic.h>
#include <stdint.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/system_properties.h>

static _Atomic uint64_t value;
static _Atomic unsigned __int128 wide;

uint64_t next(uint64_t delta) {
    return atomic_fetch_add_explicit(&value, delta, memory_order_acq_rel);
}

uint64_t get(void) {
    return atomic_load_explicit(&value, memory_order_acquire);
}

void set(uint64_t n) {
    atomic_store_explicit(&value, n, memory_order_release);
}

uint64_t exchange(uint64_t n) {
    return atomic_exchange_explicit(&value, n, memory_order_relaxed);
}

uint64_t replace(uint64_t expected, uint64_t desired) {
    atomic_compare_exchange_strong(&value, &expected, desired);
    return expected;
}

unsigned __int128 change_pair(unsigned __int128 before, unsigned __int128 after) {
    atomic_compare_exchange_strong(&wide, &before, after);
    return before;
}

void bad(volatile uint64_t *p) {
    atomic_fetch_add(&value, 99);
    atomic_thread_fence(memory_order_seq_cst);
    *p = 1;
}

int capabilities(void) {
    char value[PROP_VALUE_MAX];
    if (!(getauxval(AT_HWCAP) & HWCAP_ATOMICS) || getauxval(AT_HWCAP2) || getauxval(AT_PAGESZ) != 4096)
        return 1;
    if (__system_property_get("ro.arch", value) != 5 || strncmp(value, "arm64", sizeof(value))) return 2;
    if (__system_property_get("ro.product.cpu.abi", value) != 9 || strncmp(value, "arm64-v8a", 10)) return 3;
    if (__system_property_get("opengale.missing", value) || value[0]) return 4;
    errno = 0;
    if (getauxval(~0UL) || errno != ENOENT) return 5;
    return 0;
}
