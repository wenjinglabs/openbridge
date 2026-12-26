#define _GNU_SOURCE
#include "math_cases.h"
#include <errno.h>

void guest_math(struct MathOutput *out, double x, double y, double z, float a, float b, float c, int n) {
    probe_all(out, x, y, z, a, b, c, n);
}

double guest_fraction(double number, int *exponent) {
    return frexp(number, exponent);
}

double guest_split(double number, double *integer) {
    return modf(number, integer);
}

double guest_remainder(double a, double b, int *quotient) {
    return remquo(a, b, quotient);
}

void guest_sincos(double angle, double *sine, double *cosine) {
    sincos(angle, sine, cosine);
}

double guest_scale(double number, long exponent) {
    return scalbln(number, exponent);
}

long guest_long(double number) {
    return lround(number);
}

double guest_tail(double x) {
    return sin(x);
}

unsigned guest_status(double number, unsigned op) {
    errno = 123;
    unsigned long flags;
    __asm__ volatile("msr fpsr, %0" :: "r"(1UL << 27) : "memory");
    volatile double value;
    if (op == 0) value = sqrt(number);
    else if (op == 1) value = log(number);
    else if (op == 2) value = exp(number);
    else value = sqrt(number);
    __asm__ volatile("mrs %0, fpsr" : "=r"(flags) :: "memory");
    return errno == 123 ? flags : 0xffffffffu;
}
