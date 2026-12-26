typedef unsigned long long u64;
_Alignas(64) _Thread_local volatile u64 balance = 7;
static _Thread_local volatile u64 calls;

__attribute__((constructor)) static void start(void) { balance += 2; }
__attribute__((destructor)) static void stop(void) { balance += calls; }

u64 tls_add(u64 delta) {
    ++calls;
    return balance += delta;
}

u64 tls_calls(void) { return calls; }
