// Built for both AArch64 translation and the native Bionic reference.
#define _GNU_SOURCE
#include <stdint.h>
#include <string.h>

__attribute__((noinline))
static size_t add_suffix(char *dst, const char *src, size_t cap) {
    return strlcat(dst, src, cap);
}

// Leave lengths as dynamic arguments so that the NDK emits fortified calls.
// The reference driver passes initialized data and valid sizes only.
uint64_t format_record(char *out, const char *input, size_t length, unsigned seed) {
    char block[64];
    memset(block, 0, sizeof(block));
    memcpy(block, input, length);
    if (length >= sizeof(block)) return 0;
    block[length] = 0;
    size_t size = strlen(block);
    unsigned char marker = 'a' + ((seed >> 5) % 16);
    size_t shift = size > 3 ? size - 3 : 0;
    memmove(block + 1, block, shift);
    memset(block, marker, seed % 7);
    block[63] = 0;
    size_t budget = (seed >> 12) % 65;
    size_t total = add_suffix(block, "/arm", budget);
    const char *first = strchr(block, marker);
    const char *last = strrchr(block, marker);
    const char *found = memchr(block, marker, length);
    const char *tail = memrchr(block, marker, length);
    uint64_t hash = total * 71 + size;
    hash = hash * 71 + (first ? first - block + 1 : 0);
    hash = hash * 71 + (last ? last - block + 1 : 0);
    hash = hash * 71 + (found ? found - block + 1 : 0);
    hash = hash * 71 + (tail ? tail - block + 1 : 0);
    memcpy(out, block, sizeof(block));
    return hash;
}

#ifdef __aarch64__
static volatile unsigned long updates;
unsigned long committed_updates(void) { return updates; }

// A guest exits normally only when Bionic's destination check succeeds.
// Invalid lengths are exercised in the bridge, never in the native control.
unsigned long store_record(char *out, const char *src, size_t n) {
    updates++;
    char bytes[16] = {0};
    memcpy(bytes, src, n);
    memcpy(out, bytes, sizeof(bytes));
    return updates;
}

extern void __stack_chk_fail(void) __attribute__((noreturn));
void stack_check_signal(unsigned char *out) {
    updates++;
    *out = 88;
    __stack_chk_fail();
}
#endif
