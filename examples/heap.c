#include <errno.h>
#include <malloc.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static uint8_t *persistent;
static uint8_t *output;

__attribute__((constructor)) static void prepare(void) {
    persistent = calloc(3, 1);
    if (persistent) persistent[1] = 73;
}
__attribute__((destructor)) static void cleanup(void) {
    if (output && persistent) *output = persistent[1];
    free(persistent);
}

void watch(uint8_t *p) { output = p; }
uint8_t *initial(void) { return persistent; }
void *allocate(size_t n) { return malloc(n); }
void *zeros(size_t n, size_t size) { return calloc(n, size); }
void *resize(void *p, size_t n) { return realloc(p, n); }
void *array(void *p, size_t n, size_t size) { return reallocarray(p, n, size); }
void *aligned(size_t alignment, size_t n) { return aligned_alloc(alignment, n); }
void *align_any(size_t alignment, size_t n) { return memalign(alignment, n); }
int posix(void **out, size_t alignment, size_t n) { return posix_memalign(out, alignment, n); }
size_t usable(void *p) { return malloc_usable_size(p); }
void release(void *p) { free(p); }
int error_code(void) { return errno; }
void set_error(int n) { errno = n; }
void *fill(void *p, int x, size_t n) { return memset(p, x, n); }
uint8_t peek(const volatile uint8_t *p) { return *p; }
void poke(volatile uint8_t *p, uint8_t data) { *p = data; }

void partial_update(uint8_t *old, size_t n, volatile uint8_t *unmapped) {
    memset(old, 0x34, n);
    persistent[1] = 0;
    errno = 7;
    free(old);
    uint8_t *next = malloc(n * 2);
    if (next) memset(next, 0x67, n * 2);
    *unmapped = 1;
}

// Exercised unchanged on native Android x86_64 and via the ARM64 bridge.
// Use only portable allocator guarantees. No dependence on address or capacity.
uint64_t workload(unsigned seed) {
    size_t count = 13 + (seed & 63);
    uint32_t *p = calloc(count, sizeof(*p));
    if (!p) return 0;
    for (size_t i = 0; i < count; ++i) {
        if (p[i]) { free(p); return 0; }
        p[i] = seed += 2654435769u;
    }
    uint32_t *grown = reallocarray(p, count + 1, sizeof(*p));
    if (!grown) { free(p); return 0; }
    grown[count] = 42;
    void *memory = NULL;
    if (posix_memalign(&memory, 64, (count + 1) * sizeof(*grown))) {
        free(grown);
        return 0;
    }
    uint32_t *copy = memory;
    memcpy(copy, grown, (count + 1) * sizeof(*grown));
    free(grown);
    uint64_t sum = persistent[1];
    for (size_t i = 0; i <= count; ++i) sum = sum * 31 + copy[i];
    free(copy);
    return sum;
}
