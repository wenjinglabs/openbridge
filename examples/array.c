// Transform each element, write it back, then return the 64-bit sum.
typedef unsigned u32;
typedef unsigned long long u64;
u64 transform(u32 *values, u32 count, u32 delta) {
    u64 sum = 0;
    while (count != 0) {
        u32 value = *values + delta;
        *values++ = value;
        sum += value;
        --count;
    }
    return sum;
}
