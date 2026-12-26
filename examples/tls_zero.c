typedef unsigned long long u64;
_Thread_local volatile u64 tally;
u64 tls_bump(u64 delta) { return tally += delta; }
