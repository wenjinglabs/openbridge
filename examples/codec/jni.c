#include <jni.h>
#include <stdlib.h>
#include <zlib.h>

extern int deflate_block(unsigned char*, unsigned long*, const unsigned char*, unsigned long, int);
extern int inflate_block(unsigned char*, unsigned long*, const unsigned char*, unsigned long);

JNIEXPORT jint JNICALL Java_dev_opengale_codec_Codec_transform(
        JNIEnv* env, jclass cls, jbyteArray input, jbyteArray output, jint level) {
    (void)cls;
    if (!input || !output) return Z_STREAM_ERROR;
    const jsize n = (*env)->GetArrayLength(env, input);
    const jsize capacity = (*env)->GetArrayLength(env, output);
    if (n > 65536 || capacity < 1 || capacity > 65536 || level < -2 || level > 9) return Z_STREAM_ERROR;
    unsigned char* data = malloc((size_t)n + capacity);
    if (!data) return Z_MEM_ERROR;
    unsigned char* dst = data + n;
    int rc = Z_STREAM_ERROR;
    if (n) {
        (*env)->GetByteArrayRegion(env, input, 0, n, (jbyte*)data);
        if ((*env)->ExceptionCheck(env)) goto done;
    }
    unsigned long used = (unsigned long)capacity;
    rc = level == -2 ? inflate_block(dst, &used, data, (unsigned long)n) :
                       deflate_block(dst, &used, data, (unsigned long)n, level);
    if (rc == Z_OK) {
        if (used) {
            (*env)->SetByteArrayRegion(env, output, 0, (jsize)used, (const jbyte*)dst);
            if ((*env)->ExceptionCheck(env)) { rc = Z_STREAM_ERROR; goto done; }
        }
        rc = (int)used;
    }
done:
    free(data);
    return rc;
}
