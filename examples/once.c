#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>

_Static_assert(sizeof(pthread_once_t) == sizeof(uint32_t), "ARM64 once control");

static pthread_once_t primary = PTHREAD_ONCE_INIT, nested = PTHREAD_ONCE_INIT;
static volatile uint32_t count, inner_count;
static uint32_t mode;
static uint32_t *allocation;
static _Thread_local uint32_t owner;

static void inner(void) {
    ++inner_count;
    *allocation = 40;
}

static void initialize(void) {
    ++count;
    ++owner;
    allocation = malloc(sizeof(*allocation));
    pthread_once(&nested, inner);
    if (mode == 1) pthread_once(&primary, initialize);
    if (mode == 2) primary = PTHREAD_ONCE_INIT;
    if (mode == 3) *(volatile uint32_t*)(uintptr_t)1 = 1;
    *allocation += 2;
}

uint32_t once_call(uint32_t action) {
    mode = action;
    if (pthread_once(&primary, initialize)) return 0;
    return *allocation;
}

uint32_t once_counts(void) { return count * 100 + inner_count * 10 + owner; }
void once_release(void) { free(allocation); }

static void increment(void) { ++count; }
int once_at(pthread_once_t* control) { return pthread_once(control, increment); }
int once_invalid(pthread_once_t* control, uintptr_t target) {
    return pthread_once(control, (void (*)(void))target);
}

static const pthread_once_t immutable = PTHREAD_ONCE_INIT;
int once_readonly(void) { return pthread_once((pthread_once_t*)&immutable, increment); }

// Observe guest SIMD status on caller-provided logical threads.
uint32_t status_read(void) {
    uint64_t x;
    __asm__ volatile("mrs %0, fpsr" : "=r"(x));
    return (uint32_t)x;
}

void status_write(uint64_t x) {
    __asm__ volatile("msr fpsr, %0" :: "r"(x));
}
