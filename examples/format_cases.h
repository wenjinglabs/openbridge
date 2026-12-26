#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdarg.h>

static int via_list(char* out, size_t cap, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(out, cap, fmt, ap);
    va_end(ap);
    return n;
}

// Built for both the ARM64 shared object and the independent native caller.
static int render_case(char* out, size_t cap, unsigned seed, unsigned which) {
    const int v = (int32_t)(seed | 0x80000000u);
    const double x = (double)v / 32768.0;
    const unsigned long long y = ((unsigned long long)seed << 32) | (seed ^ 0xffffffffu);
    switch (which) {
        case 0:
            return snprintf(out, cap, "%+d %u %016llx %#llo %lld %zu %td", v, seed, y, y,
                            (long long)y, (size_t)seed, (ptrdiff_t)v);
        case 1:
            return via_list(out, cap, "%hhd %hhu %hd %hu %X %#x %04o % 14i", v, seed,
                            v, seed, seed, seed, seed, v);
        case 2:
            return snprintf(out, cap, "%*.*d|%-*.*s|%c|%%", (int)(seed % 40)-20, (int)(seed % 20)-5,
                            v, 10, (int)(seed % 8), "windmill", (int)(seed % 128));
        case 3:
            return via_list(out, cap, "%+014.4f %.6g %.3e % .5G %#.0f %.2a %f %.7f %.4f %.3f",
                            x, -x, x/7, x*3, -0.0, x, x+7, x-8, -x, x+1);
        case 4:
            return snprintf(out, cap, "%u/%g/%u/%.2f/%u/%f/%u/%g/%u/%f/%u/%g/%u/%f/%u/%f/%u/%.2f",
                            seed, x, seed+1, -x, seed+2, x, seed+3, x, seed+4, x,
                            seed+5, x, seed+6, x, seed+7, -x, seed+8, x/2);
        case 5:
            return via_list(out, cap, "%.*s|%#08X|%.0u|%#.0o|%.25lld|%-16s|%04d", 5,
                            "arm64-v8a", seed, 0u, 1u, (long long)y, "OpenGale", 42);
        case 6:
            return snprintf(out, cap, "%c / %s / %.3s / %08x / %03d", 0, "疾风", "模拟", seed, -1);
        case 7:
            return via_list(out, cap, "%-8ld %08ld %ld %lu %jd %jx %zd %zu %03o", (long)v, (long)v,
                            (long)v, (unsigned long)seed, (intmax_t)v, (uintmax_t)y,
                            (ptrdiff_t)v, (size_t)y, seed);
        default:
            return snprintf(out, cap, "%#.0o|%p %p %18p", 0u, (void*)(uintptr_t)seed,
                            (void*)(uintptr_t)y, (void*)(uintptr_t)0x1234);
    }
}
