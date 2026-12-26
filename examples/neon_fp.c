// Identical source for the scalar, vectorized, and contracted builds.
#define MIX(T, name) \
void name(T *restrict dst, const T *restrict left, const T *restrict right, unsigned count) { \
    for (unsigned i = 0; i < count; ++i) \
        dst[i] = (left[i] - right[i]) * dst[i] + right[i]; \
}

MIX(float, mix32)
MIX(double, mix64)
