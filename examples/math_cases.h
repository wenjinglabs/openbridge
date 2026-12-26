#pragma once
#include <math.h>
#include <stdint.h>

struct MathOutput {
    double wide[51];
    float narrow[51];
    int extra[6];
    int64_t rounded[8];
};

#define OB_TYPE double
#define OB_OP(name) name
#define OB_PROBE probe_double
#include "math_cases.inc"

#define OB_TYPE float
#define OB_OP(name) name##f
#define OB_PROBE probe_float
#include "math_cases.inc"

static void probe_all(struct MathOutput *out, double x, double y, double z, float a, float b, float c, int n) {
    probe_double(x, y, z, n, out->wide, out->extra, out->extra + 1, out->extra + 2, out->rounded);
    probe_float(a, b, c, n, out->narrow, out->extra + 3, out->extra + 4, out->extra + 5, out->rounded + 4);
}
