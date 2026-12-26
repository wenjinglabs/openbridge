typedef unsigned long long u64;
static volatile u64 trace;

// Append a digit in base eight. Every initializer leaves a visible record.
__attribute__((noinline)) void append_digit(u64 n) { trace = (trace << 3) + n; }
u64 advance_trace(u64 n) { return trace += n; }

void base_init(void) { append_digit(1); }
__attribute__((constructor(300))) static void third(void) { append_digit(3); }
__attribute__((constructor(200))) static void second(void) { append_digit(2); }

#ifdef WITH_FINI
static u64 *sink;
u64 arm_sink(u64 *out, u64 n) {
    sink = out;
    return advance_trace(n);
}
__attribute__((destructor(300))) static void cleanup_third(void) { append_digit(3); }
__attribute__((destructor(200))) static void cleanup_second(void) { append_digit(2); }
void base_fini(void) {
    append_digit(1);
    if (sink) *sink = trace;
}
#endif
