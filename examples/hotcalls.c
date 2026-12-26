// One source for the x86-64 reference and both ARM64 benchmark DSOs.
#include <stdint.h>

#if defined(_MSC_VER)
#define NOINLINE __declspec(noinline)
#else
#define NOINLINE __attribute__((noinline))
#endif

#ifdef __cplusplus
#define LOCAL thread_local
extern "C" {
#else
#define LOCAL _Thread_local
#endif

static LOCAL volatile uint64_t per_thread = 7;
static volatile uint64_t total = 19;

NOINLINE uint64_t hot_add(uint64_t x, uint64_t delta) {
    return x + delta;
}

NOINLINE uint64_t hot_counter(uint64_t x) {
    per_thread = per_thread + x;
    total = total + per_thread;
    return total;
}

NOINLINE void hot_bytes(uint8_t* bytes, uint32_t count, uint8_t delta) {
    for (uint32_t i = 0; i < count; ++i) bytes[i] += delta;
}

#if defined(OB_HOT_BSS) || defined(__cplusplus)
static volatile uint64_t arena[131072];

NOINLINE uint64_t hot_store(uint64_t x) {
    arena[0] = arena[0] + x;
    arena[131071] = arena[131071] + arena[0];
    return arena[131071];
}
#endif

#ifdef __cplusplus
}
#endif
