typedef unsigned long long u64;
extern _Thread_local volatile u64 balance;
extern u64 tls_add(u64);
extern u64 tls_calls(void);

_Thread_local volatile u64 credit = 11;
_Thread_local volatile u64 last;
static u64 *sink;

__attribute__((constructor)) static void init(void) { credit += balance; }
__attribute__((destructor)) static void finish(void) {
    if (sink) *sink = last + tls_calls();
}

u64 tls_step(u64 *out, u64 delta) {
    sink = out;
    const u64 current = tls_add(delta);
    last = current + credit;
    ++credit;
    return last;
}

u64 tls_read(void) { return credit + balance + last; }
