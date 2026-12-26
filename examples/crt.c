#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <stdint.h>

static unsigned char *trace;
static volatile int setup;
static void first(void) { if (trace) *trace++ = 1; }
static void extra(void) { *trace++ = 3; }
static void second(void) {
    *trace++ = 2;
    atexit(extra);
}

__attribute__((constructor)) static void startup(void) {
    setup = atexit(first);
}

int start_trace(unsigned char *output) {
    trace = output;
    return setup + atexit(second);
}

int fork_support(void) {
    return pthread_atfork(NULL, NULL, NULL);
}

void *copy_bytes(void *to, const void *from, size_t n) { return memcpy(to, from, n); }
void *move_bytes(void *to, const void *from, size_t n) { return memmove(to, from, n); }
void *fill_bytes(void *to, int c, size_t n) { return memset(to, c, n); }
void *find_byte(const void *from, int c, size_t n) { return memchr(from, c, n); }
int compare_bytes(const void *a, const void *b, size_t n) { return memcmp(a, b, n); }
size_t length(const char *s) { return strlen(s); }
size_t bounded(const char *s, size_t n) { return strnlen(s, n); }

extern int __cxa_atexit(void (*handler)(void *), void *arg, void *handle);
extern void __cxa_finalize(void *handle);
static void marker(void *p) { *(unsigned char *)p = 7; }
int register_marker(void *target, void *handle) { return __cxa_atexit(marker, target, handle); }
void finalize(void *handle) { __cxa_finalize(handle); }
int bad_callback(uintptr_t address) { return __cxa_atexit((void (*)(void *))address, NULL, NULL); }
