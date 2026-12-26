typedef unsigned long long u64;

u64 increment = 7;
static u64 count;

u64 bump(u64 value) {
    return value + ++count;
}
