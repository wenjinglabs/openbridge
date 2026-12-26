// The same source is built for arm64-v8a and the x86_64 native control.
#include <stdint.h>
#include <jni.h>

#define METHOD(name) JNIEXPORT jint JNICALL Java_ob_Bench_##name

METHOD(arch)(JNIEnv *e, jclass cls) {
#if defined(__aarch64__)
    return 64;
#elif defined(__x86_64__)
    return 86;
#else
#error unsupported ABI
#endif
}

METHOD(add)(JNIEnv *e, jclass cls, jint a, jint b) {
    return (jint)((uint32_t)a + (uint32_t)b);
}

METHOD(mix)(JNIEnv *e, jclass cls, jint seed) {
    uint32_t x = (uint32_t)seed;
    for (int i = 0; i < 256; ++i) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
    }
    return (jint)x;
}

METHOD(chars)(JNIEnv *e, jclass cls, jstring value) {
    jsize n = (*e)->GetStringLength(e, value);
    const jchar *s = (*e)->GetStringChars(e, value, 0);
    if (!s) return -1;
    jint result = s[0] + s[n-1] + n;
    (*e)->ReleaseStringChars(e, value, s);
    return result;
}

METHOD(bytes)(JNIEnv *e, jclass cls, jbyteArray data) {
    uint8_t block[4096];
    (*e)->GetByteArrayRegion(e, data, 0, 4096, (jbyte *)block);
    for (unsigned i = 0; i < 4096; ++i) block[i] += 3;
    (*e)->SetByteArrayRegion(e, data, 0, 4096, (const jbyte *)block);
    return block[0] + block[4095];
}

METHOD(floats)(JNIEnv *e, jclass cls, jfloatArray data) {
    float block[1024];
    (*e)->GetFloatArrayRegion(e, data, 0, 1024, block);
    for (unsigned i = 0; i < 1024; ++i) block[i] += 0.25f;
    (*e)->SetFloatArrayRegion(e, data, 0, 1024, block);
    return (int)(block[0] * 4.0f);
}
