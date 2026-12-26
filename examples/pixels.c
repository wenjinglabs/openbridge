#include <stdint.h>

// Convert an ARGB scanline to monochrome, preserving alpha. One signed
// exposure correction per pixel lets Clang vectorize the whole scanline.
uint64_t grade_pixels(uint32_t *pixels, uint32_t count, const int16_t *bias,
                      int32_t gain, int32_t divisor) {
    if (!divisor || gain < -1024 || gain > 1024) return UINT64_MAX;
    uint64_t sum = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t p = pixels[i];
        const int32_t red = (p >> 16) & 255, green = (p >> 8) & 255, blue = p & 255;
        const int32_t y = (red * 77 + green * 150 + blue * 29 + 128) >> 8;
        int32_t level = 128 + ((y - 128) * gain + bias[i]) / divisor;
        if (level < 0) level = 0;
        if (level > 255) level = 255;
        pixels[i] = (p & 0xff000000u) | (uint32_t)level * 0x010101u;
        sum += (uint32_t)level;
    }
    return sum;
}
