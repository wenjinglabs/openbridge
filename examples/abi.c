typedef unsigned long long u64;
typedef long long i64;
typedef unsigned int u32;
typedef int i32;
typedef struct { u64 first, second; } Pair;

Pair split11(u64 a, u64 b, u64 c, u64 d, u64 e, u64 f, u64 g, u64 h,
             u64 i, u64 j, u64 k) {
    return (Pair){a + c + e + g + i + k, b + d + f + h + j};
}

u64 mixed(signed char a, unsigned char b, short c, unsigned short d,
          i32 e, u32 f, i64 g, u64 h, i32 i, u32 j) {
    return (u64)a + b + c + d + e + f + g + h + i + j;
}

Pair pair_boundary(u64 a, u64 b, u64 c, u64 d, u64 e, u64 f, u64 g, Pair p, u64 tail) {
    return (Pair){p.first + a + b + c + d, p.second + e + f + g + tail};
}

void write_last(u64 a, u64 b, u64 c, u64 d, u64 e, u64 f, u64 g, u64 h, void *out) {
    // The byte buffer can start at an unaligned offset.
    u64 sum = a + b + c + d + e + f + g + h;
    __builtin_memcpy(out, &sum, sizeof(sum));
}

u32 *advance(u32 *p) { return p + 1; }
i32 difference(i32 a, i32 b) { return (i32)((u32)a - (u32)b); }
unsigned __int128 wide(u64 first, unsigned __int128 pair, u64 last) {
    return pair ^ ((unsigned __int128)first << 64) ^ last;
}

Pair in_registers(u64 a, Pair p, u64 b) {
    return (Pair){p.first + a, p.second + b};
}

Pair wide_stack(u64 a, u64 b, u64 c, u64 d, u64 e, u64 f, u64 g, u64 h,
                u64 i, unsigned __int128 p, u64 tail) {
    return (Pair){(u64)p + a + b + c + d + i, (u64)(p >> 64) + e + f + g + h + tail};
}
