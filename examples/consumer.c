typedef unsigned long long u64;
extern u64 increment;
extern u64 bump(u64);

u64 chain(u64 value) {
    return bump(bump(value) + increment);
}

// Force a relocated function pointer and an indirect call with a return.
static u64 (*volatile callback)(u64) = bump;

u64 indirect(u64 value) {
    return callback(value) + increment;
}
