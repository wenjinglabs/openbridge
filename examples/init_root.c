typedef unsigned long long u64;
extern void append_digit(u64);
extern u64 through_middle(u64);

// libinit_base is reached both directly and through libinit_middle.
void root_init(void) { append_digit(5); }
__attribute__((constructor)) static void sixth(void) { append_digit(6); }
u64 next_trace(u64 n) { return through_middle(n); }

#ifdef WITH_FINI
extern u64 arm_sink(u64 *, u64);
u64 capture_trace(u64 *out, u64 n) { return arm_sink(out, n); }
__attribute__((destructor)) static void cleanup_sixth(void) { append_digit(6); }
void root_fini(void) { append_digit(5); }
#endif
