// Thin guest entry points. The actual codec comes from the selected NDK's
// prebuilt libz.a and executes as part of the ARM64 image.
#include <zlib.h>

int deflate_block(unsigned char* dst, unsigned long* capacity, const unsigned char* src,
                  unsigned long n, int level) {
    return compress2(dst, capacity, src, n, level);
}

int inflate_block(unsigned char* dst, unsigned long* capacity, const unsigned char* src,
                  unsigned long n) {
    return uncompress(dst, capacity, src, n);
}

#ifndef OB_CODEC_JNI
#include <stdlib.h>
#include <string.h>

// Exercise window sliding and heap-to-heap transfers beyond the CLI's 16 KiB
// exchange buffer. Return the compressed size only after a full round trip.
int repeat_block(const unsigned char* data, unsigned long length, unsigned long copies) {
    if (!length || !copies || length > (256 * 1024UL) / copies) return -1;
    const unsigned long total = length * copies;
    unsigned long packed = compressBound(total), actual = total;
    unsigned char* input = malloc(total);
    unsigned char* output = malloc(packed);
    unsigned char* decoded = malloc(total);
    int rc = -1;
    if (!input || !output || !decoded) goto cleanup;
    for (unsigned long offset = 0; offset < total; offset += length)
        memcpy(input + offset, data, length);
    if (compress2(output, &packed, input, total, 6) == Z_OK &&
        uncompress(decoded, &actual, output, packed) == Z_OK &&
        total == actual && !memcmp(input, decoded, total)) rc = (int)packed;
cleanup:
    free(decoded);
    free(output);
    free(input);
    return rc;
}
#endif
