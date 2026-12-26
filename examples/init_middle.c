typedef unsigned long long u64;
extern void append_digit(u64);
extern u64 advance_trace(u64);

__attribute__((constructor)) static void fourth(void) { append_digit(4); }
u64 through_middle(u64 n) { return advance_trace(n); }

#ifdef WITH_FINI
__attribute__((destructor)) static void cleanup_fourth(void) { append_digit(4); }
#endif
