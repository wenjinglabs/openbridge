#include <stdint.h>
#include <stdlib.h>
#include <stdatomic.h>

static _Thread_local int64_t counter = 5;
static _Atomic int64_t total;
static void cleanup(void) { total = -1; }

__attribute__((constructor)) static void initialize(void) {
    total = 12;
    atexit(cleanup);
}

int64_t accumulate(int64_t delta) {
    atomic_fetch_add_explicit(&total, delta, memory_order_acq_rel);
    counter += delta;
    return counter;
}
int64_t current(void) { return total; }

double combine(double a, int32_t b, float c) { return a - b + c; }
int64_t many(int64_t a, int64_t b, int64_t c, int64_t d, int64_t e,
             int64_t f, int64_t g, int64_t h, int64_t i, int64_t j) {
    return a - b + c - d + e - f + g - h + i - j;
}
