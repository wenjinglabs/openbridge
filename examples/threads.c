typedef unsigned long long u64;
typedef struct { u64 total, local; } Counts;
static volatile u64 total;
_Thread_local volatile u64 local = 3;

__attribute__((constructor)) static void init(void) {
    total += 100;
    local += 2;
}

Counts record(u64 delta) {
    total += delta;
    local += delta;
    return (Counts){total, local};
}

volatile u64 *local_address(void) { return &local; }
u64 peek(volatile u64 *p) { return *p; }

// A synchronous callback enters this same image before the outer call returns.
u64 callback(u64 (*invoke)(u64), u64 value) {
    volatile u64 stack_value = value + 1;
    total += 2;
    local += 3;
    return invoke(value) + stack_value + total + local;
}

void fail_after_update(volatile u64 *out) {
    ++total;
    ++local;
    out[0] = total;
    out[1] = local;
}
