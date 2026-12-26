#include <stdint.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <jni.h>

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

uint32_t increment(uint32_t x) { return x + 1; }
uint32_t decrement(uint32_t x) { return x - 1; }
uint32_t difference(JNIEnv *env, jclass c, uint32_t a, uint32_t b) { return a - b; }
int64_t widen(JNIEnv *env, jclass c, int32_t x, int64_t y) { return x + y; }
jobject echo(JNIEnv *env, jclass c, jobject obj) { return obj; }
jint version(JNIEnv *env, jclass c) { return (*env)->GetVersion(env); }

double combine(double a, int32_t b, float c) { return a - b + c; }
int64_t many(int64_t a, int64_t b, int64_t c, int64_t d, int64_t e,
             int64_t f, int64_t g, int64_t h, int64_t i, int64_t j) {
    return a - b + c - d + e - f + g - h + i - j;
}
