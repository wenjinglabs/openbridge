// The same test body runs in the ARM64 library and the host reference.
static void OB_PROBE(OB_TYPE x, OB_TYPE y, OB_TYPE z, int n, OB_TYPE *out, int *e,
                     int *q, int *exponent, int64_t *rounded) {
    out[0] = OB_OP(acos)(x);
    out[1] = OB_OP(asin)(x);
    out[2] = OB_OP(atan)(x);
    out[3] = OB_OP(cos)(x);
    out[4] = OB_OP(sin)(x);
    out[5] = OB_OP(tan)(x);
    out[6] = OB_OP(acosh)(x);
    out[7] = OB_OP(asinh)(x);
    out[8] = OB_OP(atanh)(x);
    out[9] = OB_OP(cosh)(x);
    out[10] = OB_OP(sinh)(x);
    out[11] = OB_OP(tanh)(x);
    out[12] = OB_OP(exp)(x);
    out[13] = OB_OP(exp2)(x);
    out[14] = OB_OP(expm1)(x);
    out[15] = OB_OP(log)(x);
    out[16] = OB_OP(log10)(x);
    out[17] = OB_OP(log1p)(x);
    out[18] = OB_OP(log2)(x);
    out[19] = OB_OP(logb)(x);
    out[20] = OB_OP(sqrt)(x);
    out[21] = OB_OP(cbrt)(x);
    out[22] = OB_OP(fabs)(x);
    out[23] = OB_OP(ceil)(x);
    out[24] = OB_OP(floor)(x);
    out[25] = OB_OP(trunc)(x);
    out[26] = OB_OP(nearbyint)(x);
    out[27] = OB_OP(round)(x);
    out[28] = OB_OP(rint)(x);
    out[29] = OB_OP(erf)(x);
    out[30] = OB_OP(erfc)(x);
    out[31] = OB_OP(atan2)(x, y);
    out[32] = OB_OP(pow)(x, y);
    out[33] = OB_OP(hypot)(x, y);
    out[34] = OB_OP(fmod)(x, y);
    out[35] = OB_OP(remainder)(x, y);
    out[36] = OB_OP(fdim)(x, y);
    out[37] = OB_OP(fmax)(x, y);
    out[38] = OB_OP(fmin)(x, y);
    out[39] = OB_OP(copysign)(x, y);
    out[40] = OB_OP(nextafter)(x, y);
    out[41] = OB_OP(fma)(x, y, z);
    out[42] = OB_OP(ldexp)(x, n);
    out[43] = OB_OP(scalbn)(x, n);
    out[44] = OB_OP(scalbln)(x, n);
    out[45] = OB_OP(frexp)(x, e);
    out[46] = OB_OP(modf)(x, out + 48);
    out[47] = OB_OP(remquo)(x, y, q);
#if defined(_MSC_VER)
    out[49] = OB_OP(sin)(x);
    out[50] = OB_OP(cos)(x);
#else
    OB_OP(sincos)(x, out + 49, out + 50);
#endif
    *exponent = OB_OP(ilogb)(x);
    rounded[0] = OB_OP(lrint)(x);
    rounded[1] = OB_OP(lround)(x);
    rounded[2] = OB_OP(llrint)(x);
    rounded[3] = OB_OP(llround)(x);
}
#undef OB_PROBE
#undef OB_TYPE
#undef OB_OP
