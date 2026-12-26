typedef unsigned long long u64;
extern u64 chain(u64);
extern u64 bump(u64);

// The direct and transitive imports of libprovider must share the same counter.
u64 combined(u64 value) {
    return bump(chain(value));
}
