#include <jni.h>
#include <stdint.h>

#define METHOD(name) JNIEXPORT jint JNICALL Java_ob_Transfer_##name

METHOD(arch)(JNIEnv *e, jclass cls) {
#if defined(__aarch64__)
    return 64;
#elif defined(__x86_64__)
    return 86;
#else
#error unsupported ABI
#endif
}

METHOD(chars)(JNIEnv *e, jclass cls, jstring s) {
    jsize n = (*e)->GetStringLength(e, s);
    const jchar *p = (*e)->GetStringChars(e, s, NULL);
    if (!p) return -1;
    jint r = n ? p[0] + p[n - 1] : 0;
    (*e)->ReleaseStringChars(e, s, p);
    return r + n;
}

METHOD(scan)(JNIEnv *e, jclass cls, jstring s) {
    jsize n = (*e)->GetStringLength(e, s);
    const jchar *p = (*e)->GetStringChars(e, s, NULL);
    if (!p) return -1;
    uint32_t hash = 0;
    for (jsize i = 0; i < n; ++i) hash = 31 * hash + p[i];
    (*e)->ReleaseStringChars(e, s, p);
    return (jint)hash;
}

METHOD(utf)(JNIEnv *e, jclass cls, jstring s) {
    jsize n = (*e)->GetStringUTFLength(e, s);
    const char *p = (*e)->GetStringUTFChars(e, s, NULL);
    if (!p) return -1;
    jint r = n ? (uint8_t)p[0] + (uint8_t)p[n - 1] : 0;
    if (p[n]) r = -1;
    (*e)->ReleaseStringUTFChars(e, s, p);
    return r + n;
}

METHOD(text)(JNIEnv *e, jclass cls, jstring s, jint n) {
    jchar tmp[4097];
    if ((unsigned)n > 4097) return -1;
    (*e)->GetStringRegion(e, s, 0, n, tmp);
    return n ? tmp[0] + tmp[n - 1] + n : 0;
}

METHOD(region)(JNIEnv *e, jclass cls, jbyteArray a, jint n) {
    _Alignas(16) jbyte tmp[4099];
    if ((unsigned)n > 4097) return -1;
    (*e)->GetByteArrayRegion(e, a, 1, n, tmp + 1);
    if (n) tmp[1 + n / 2] ^= 1;
    (*e)->SetByteArrayRegion(e, a, 1, n, tmp + 1);
    return n ? (uint8_t)tmp[1 + n / 2] : 0;
}

// All borrows on the read paths are released unchanged. JNI_ABORT is
// allowed to retain writes on VMs that return a pinned Java array.
METHOD(elements)(JNIEnv *e, jclass cls, jbyteArray a, jint op) {
    jsize n = (*e)->GetArrayLength(e, a);
    jint r = 0;
    const int repeat = op == 2 ? 2 : 1;
    for (int i = 0; i < repeat; ++i) {
        jbyte *p = (*e)->GetByteArrayElements(e, a, NULL);
        if (!p) return -1;
        if (n) {
            if (op == 1) p[n / 2] ^= 1;
            r += (uint8_t)p[n / 2];
        }
        (*e)->ReleaseByteArrayElements(e, a, p, op == 1 ? 0 : JNI_ABORT);
    }
    return r;
}

METHOD(badRange)(JNIEnv *e, jclass cls, jstring s, jbyteArray a, jboolean text) {
    jchar c;
    jbyte b = 1;
    if (text) (*e)->GetStringRegion(e, s, (*e)->GetStringLength(e, s), 1, &c);
    else (*e)->SetByteArrayRegion(e, a, (*e)->GetArrayLength(e, a), 1, &b);
    return 0;
}

// Force a collection and a nested native call while a string view is live.
METHOD(hold)(JNIEnv *e, jclass cls, jstring s) {
    jmethodID collect = (*e)->GetStaticMethodID(e, cls, "collect", "(Ljava/lang/String;)I");
    if (!collect) return -1;
    jsize n = (*e)->GetStringLength(e, s);
    jweak weak = (*e)->NewWeakGlobalRef(e, s);
    if (!weak) return -1;
    jboolean copied = 7;
    const jchar *p = (*e)->GetStringChars(e, (jstring)weak, &copied);
    if (!p) {
        (*e)->DeleteWeakGlobalRef(e, weak);
        return -1;
    }
    jvalue arg;
    arg.l = s;
    jint nested = (*e)->CallStaticIntMethodA(e, cls, collect, &arg);
    jint result = -1;
    if (!(*e)->ExceptionCheck(e) && copied <= JNI_TRUE && n > 0)
        result = nested + p[0] + p[n - 1] + n;
    (*e)->ReleaseStringChars(e, (jstring)weak, p);
    (*e)->DeleteWeakGlobalRef(e, weak);
    return result;
}

// Fault injection only in the translated process under CheckJNI. All accesses
// go through checked guest spans. The native control never calls this method.
METHOD(reject)(JNIEnv *e, jclass cls, jstring s, jint mode) {
    jsize n = (*e)->GetStringLength(e, s);
    const jchar *p = (*e)->GetStringChars(e, s, NULL);
    if (!p) return -1;
    if (mode == 0) {
        (*e)->GetStringRegion(e, s, 1, 1, (jchar *)p);
    } else if (mode == 1) {
        (*e)->ReleaseStringChars(e, s, p);
        (*e)->NewString(e, p, 1);
    } else {
        jchar c;
        (*e)->GetStringRegion(e, s, n, 1, &c);
        (*e)->ReleaseStringChars(e, s, p);
    }
    return 0;
}

// The bridge promises distinct virtual addresses even after a release.
// Cross the invocation's local range and verify the overflow allocator too.
METHOD(borrowBatch)(JNIEnv *e, jclass cls, jbyteArray a) {
    uintptr_t seen[12];
    for (unsigned i = 0; i < 12; ++i) {
        jbyte *p = (*e)->GetByteArrayElements(e, a, NULL);
        if (!p) return -1;
        seen[i] = (uintptr_t)p;
        p[0] = (jbyte)(i + 1);
        (*e)->ReleaseByteArrayElements(e, a, p, JNI_ABORT);
        for (unsigned j = 0; j < i; ++j) if (seen[j] == seen[i]) return -2;
    }
    return 12;
}
