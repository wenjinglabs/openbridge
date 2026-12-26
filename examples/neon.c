#include <arm_neon.h>

// Same source compiled twice, with and without the loop vectorizer.
void offset32(uint32_t *p, uint32_t n, uint32_t delta) {
    for (uint32_t i = 0; i < n; ++i) p[i] += delta;
}

void adjust8(uint8_t *p, uint32_t n, uint8_t delta, uint8_t mask) {
    for (uint32_t i = 0; i < n; ++i) p[i] = (p[i] - delta) ^ mask;
}

#ifndef SCALAR_ONLY
// Replace only selected bits in a full 32-byte block.
void combine32(uint8_t *out, const uint8_t *a, const uint8_t *b, const uint8_t *mask) {
    uint8x16_t lo = vbslq_u8(vld1q_u8(mask), vld1q_u8(a), vld1q_u8(b));
    uint8x16_t hi = vbslq_u8(vld1q_u8(mask + 16), vld1q_u8(a + 16), vld1q_u8(b + 16));
    vst1q_u8(out, lo);
    vst1q_u8(out + 16, hi);
}
#endif
