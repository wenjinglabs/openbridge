// One source for plain RELA, APS2, RELR and the combined layouts.
typedef unsigned long long u64;
extern u64 increment;
extern u64 bump(u64);

static _Thread_local volatile u64 local = 3;
static const u64 numbers[] = {1, 13, 5, 9, 17, 2};
#define ROW &numbers[5], &numbers[0], &numbers[3], &numbers[1], &numbers[2], &numbers[4]
#define FOUR ROW, ROW, ROW, ROW
// Three full RELR bitmap windows, with null gaps and external ABS64
// references. Access through volatile pointers to retain each load.
static const u64 * const slots[] = {
    FOUR, FOUR, 0, FOUR, FOUR, &increment,
    FOUR, FOUR, FOUR, 0, FOUR, FOUR, &increment,
};
static volatile u64 initial;
__attribute__((constructor)) static void initialize(void) {
    initial = *slots[0] + local;
}
u64 packed_sum(u64 seed) {
    u64 total = seed + initial + local++ + increment;
    for (unsigned i = 0; i < sizeof(slots) / sizeof(*slots); ++i) {
        const u64 *value = ((const u64 * const volatile *)slots)[i];
        if (value) total += *value;
    }
    return bump(total);
}
