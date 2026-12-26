#include <android/log.h>
#include "format_cases.h"

int render(char* out, size_t cap, unsigned seed, unsigned which) {
    return render_case(out, cap, seed, which);
}

static int log_values(const char* tag, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int result = __android_log_vprint(ANDROID_LOG_INFO, tag, fmt, ap);
    va_end(ap);
    return result;
}

int test_log(const char* tag, const char* msg) {
    if (!__android_log_is_loggable(ANDROID_LOG_INFO, tag, ANDROID_LOG_INFO)) return 1;
    if (!__android_log_is_loggable_len(ANDROID_LOG_INFO, tag, 4, ANDROID_LOG_INFO)) return 2;
    if (__android_log_write(ANDROID_LOG_INFO, tag, msg) != 1) return 3;
    if (__android_log_buf_write(LOG_ID_MAIN, ANDROID_LOG_DEBUG, tag, "direct") != 1) return 4;
    if (__android_log_print(ANDROID_LOG_INFO, tag, "%s count=%d %0.2f%%", msg, 42, 98.25) != 1) return 5;
    if (__android_log_buf_print(LOG_ID_MAIN, ANDROID_LOG_INFO, tag, "buffer=%d", 7) != 1) return 6;
    if (log_values(tag, "list:%s %d %.1f %lld", msg, -3, 2.5, 42LL) != 1) return 7;
    return 0;
}

int log_level(int level, const char* tag, int fallback) {
    return __android_log_is_loggable(level, tag, fallback);
}
int log_format(const char* fmt, const char* arg) {
    return __android_log_print(ANDROID_LOG_INFO, "OGTest", fmt, arg);
}
int custom_format(char* dst, size_t cap, const char* fmt, const char* arg) {
    return snprintf(dst, cap, fmt, arg);
}

extern int __snprintf_chk(char*, size_t, int, size_t, const char*, ...);
extern int __sprintf_chk(char*, int, size_t, const char*, ...);
extern int __vsnprintf_chk(char*, size_t, int, size_t, const char*, va_list);
extern int __vsprintf_chk(char*, int, size_t, const char*, va_list);

static int checked_list(char* dst, size_t cap, size_t bound, int mode, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n;
    if (mode == 3) n = __vsnprintf_chk(dst, cap, 0, bound, fmt, ap);
    else if (mode == 4) n = __vsprintf_chk(dst, 0, bound, fmt, ap);
    else n = vsprintf(dst, fmt, ap);
    va_end(ap);
    return n;
}

int checked_format(char* dst, size_t cap, size_t bound, int mode) {
    const char* fmt = "%s-%02d";
    if (mode == 0) return sprintf(dst, fmt, "arm", 7);
    if (mode == 1) return __snprintf_chk(dst, cap, 0, bound, fmt, "arm", 7);
    if (mode == 2) return __sprintf_chk(dst, 0, bound, fmt, "arm", 7);
    return checked_list(dst, cap, bound, mode, fmt, "arm", 7);
}
