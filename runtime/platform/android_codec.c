// sshd-quest: copied from the sister Breath of the Wild project (runtime/platform/android_codec.c), compiled only into the Quest flavor (SKY_XR).
// see android_codec.h
#if defined(__ANDROID__) && (defined(SKY_XR) || defined(SSHD_STREAM_HOST))   // (SSHD_STREAM_HOST: the flat flavor as a stream host: the encoder pick)
#include "android_codec.h"

#include <jni.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <SDL3/SDL.h>

#include "../rt.h"

uint64_t codec_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

AMediaCodec *codec_create(const char *mime, int encoder, const char *name) {
    if (name && *name) {
        AMediaCodec *c = AMediaCodec_createCodecByName(name);
        if (c) return c;
        LOG("[codec] createCodecByName(%s) failed: the default %s for %s\n", name, encoder ? "encoder" : "decoder", mime);
    }
    return encoder ? AMediaCodec_createEncoderByType(mime) : AMediaCodec_createDecoderByType(mime);
}

#define JCHK(env) ((*(env))->ExceptionCheck(env) ? ((*(env))->ExceptionClear(env), 1) : 0)

static jobject call_obj(JNIEnv *env, jobject o, const char *name, const char *sig, ...) {
    jclass c = (*env)->GetObjectClass(env, o);
    jmethodID m = c ? (*env)->GetMethodID(env, c, name, sig) : NULL;
    if (!m || JCHK(env)) { if (c) (*env)->DeleteLocalRef(env, c); return NULL; }
    va_list ap;
    va_start(ap, sig);
    jobject r = (*env)->CallObjectMethodV(env, o, m, ap);
    va_end(ap);
    (*env)->DeleteLocalRef(env, c);
    return JCHK(env) ? NULL : r;
}
static int call_bool(JNIEnv *env, jobject o, const char *name, const char *sig, ...) {
    jclass c = (*env)->GetObjectClass(env, o);
    jmethodID m = c ? (*env)->GetMethodID(env, c, name, sig) : NULL;
    if (!m || JCHK(env)) { if (c) (*env)->DeleteLocalRef(env, c); return -1; }
    va_list ap;
    va_start(ap, sig);
    jboolean r = (*env)->CallBooleanMethodV(env, o, m, ap);
    va_end(ap);
    (*env)->DeleteLocalRef(env, c);
    return JCHK(env) ? -1 : (int)r;
}
static int call_int(JNIEnv *env, jobject o, const char *name, const char *sig) {
    jclass c = (*env)->GetObjectClass(env, o);
    jmethodID m = c ? (*env)->GetMethodID(env, c, name, sig) : NULL;
    if (!m || JCHK(env)) { if (c) (*env)->DeleteLocalRef(env, c); return -1; }
    jint r = (*env)->CallIntMethod(env, o, m);
    (*env)->DeleteLocalRef(env, c);
    return JCHK(env) ? -1 : (int)r;
}
static double number_of(JNIEnv *env, jobject boxed) {   // java.lang.Number.doubleValue()
    if (!boxed) return -1;
    jclass c = (*env)->FindClass(env, "java/lang/Number");
    jmethodID m = c ? (*env)->GetMethodID(env, c, "doubleValue", "()D") : NULL;
    double v = -1;
    if (m && !JCHK(env)) v = (*env)->CallDoubleMethod(env, boxed, m);
    JCHK(env);
    if (c) (*env)->DeleteLocalRef(env, c);
    return v;
}
static int range_of(JNIEnv *env, jobject range, double *lo, double *hi) {   // android.util.Range<?>
    if (!range) return 0;
    jobject l = call_obj(env, range, "getLower", "()Ljava/lang/Comparable;");
    jobject u = call_obj(env, range, "getUpper", "()Ljava/lang/Comparable;");
    *lo = number_of(env, l), *hi = number_of(env, u);
    if (l) (*env)->DeleteLocalRef(env, l);
    if (u) (*env)->DeleteLocalRef(env, u);
    return *lo >= 0;
}
static void jstr(JNIEnv *env, jstring s, char *out, size_t cap) {
    out[0] = 0;
    if (!s) return;
    const char *u = (*env)->GetStringUTFChars(env, s, NULL);
    if (u) { snprintf(out, cap, "%s", u); (*env)->ReleaseStringUTFChars(env, s, u); }
}

int codec_pick(const char *mime, int encoder, int w, int h, int fps, char *name, size_t cap, char *summary, size_t scap) {
    if (name && cap) name[0] = 0;
    if (summary && scap) summary[0] = 0;
    JNIEnv *env = (JNIEnv *)SDL_GetAndroidJNIEnv();
    if (!env) { LOG("[codec] no JNI environment: the codec list cannot be read\n"); return 0; }
    (*env)->PushLocalFrame(env, 128);
    int found = 0;
    char best[96] = "", best_sum[400] = "";
    int best_score = -1;
    jclass cl = (*env)->FindClass(env, "android/media/MediaCodecList");
    jmethodID ctor = cl ? (*env)->GetMethodID(env, cl, "<init>", "(I)V") : NULL;
    if (!cl || !ctor || JCHK(env)) { LOG("[codec] MediaCodecList is not reachable\n"); goto out; }
    jobject list = (*env)->NewObject(env, cl, ctor, 0 /* REGULAR_CODECS */);
    if (!list || JCHK(env)) goto out;
    jobjectArray infos = (jobjectArray)call_obj(env, list, "getCodecInfos", "()[Landroid/media/MediaCodecInfo;");
    if (!infos) goto out;
    jsize n = (*env)->GetArrayLength(env, infos);
    for (jsize i = 0; i < n; i++) {
        (*env)->PushLocalFrame(env, 32);
        jobject ci = (*env)->GetObjectArrayElement(env, infos, i);
        if (ci && call_bool(env, ci, "isEncoder", "()Z") == (encoder ? 1 : 0)) {
            jobjectArray types = (jobjectArray)call_obj(env, ci, "getSupportedTypes", "()[Ljava/lang/String;");
            int has = 0;
            for (jsize t = 0; types && t < (*env)->GetArrayLength(env, types); t++) {
                char ty[64];
                jstr(env, (jstring)(*env)->GetObjectArrayElement(env, types, t), ty, sizeof ty);
                if (!strcasecmp(ty, mime)) has = 1;
            }
            if (has) {
                char nm[96];
                jstr(env, (jstring)call_obj(env, ci, "getName", "()Ljava/lang/String;"), nm, sizeof nm);
                int hw = call_bool(env, ci, "isHardwareAccelerated", "()Z"), sw = call_bool(env, ci, "isSoftwareOnly", "()Z");
                char sum[400];
                snprintf(sum, sizeof sum, "%s hw=%d software_only=%d", nm, hw, sw);
                jstring jm = (*env)->NewStringUTF(env, mime);
                jobject caps = jm ? call_obj(env, ci, "getCapabilitiesForType", "(Ljava/lang/String;)Landroid/media/MediaCodecInfo$CodecCapabilities;", jm) : NULL;
                jobject vc = caps ? call_obj(env, caps, "getVideoCapabilities", "()Landroid/media/MediaCodecInfo$VideoCapabilities;") : NULL;
                if (vc) {
                    int sz = call_bool(env, vc, "isSizeSupported", "(II)Z", w, h);
                    int rate = call_bool(env, vc, "areSizeAndRateSupported", "(IID)Z", w, h, (double)fps);
                    double lo = 0, hi = 0, flo = 0, fhi = 0, alo = 0, ahi = 0;
                    range_of(env, call_obj(env, vc, "getBitrateRange", "()Landroid/util/Range;"), &lo, &hi);
                    range_of(env, call_obj(env, vc, "getSupportedFrameRatesFor", "(II)Landroid/util/Range;", w, h), &flo, &fhi);
                    int ach = range_of(env, call_obj(env, vc, "getAchievableFrameRatesFor", "(II)Landroid/util/Range;", w, h), &alo, &ahi);
                    jstring jf = (*env)->NewStringUTF(env, "low-latency");
                    int ll = jf ? call_bool(env, caps, "isFeatureSupported", "(Ljava/lang/String;)Z", jf) : -1;
                    int inst = call_int(env, caps, "getMaxSupportedInstances", "()I");
                    size_t l = strlen(sum);
                    snprintf(sum + l, sizeof sum - l, " | %dx%d supported=%d, %dx%d@%d supported=%d | bitrate %.0f..%.0f Mbit/s | rates %.0f..%.0f fps%s%.0f..%.0f | low-latency feature=%d | instances=%d",
                             w, h, sz, w, h, fps, rate, lo / 1e6, hi / 1e6, flo, fhi, ach ? ", achievable " : ", achievable n/a ", ach ? alo : 0, ach ? ahi : 0, ll, inst);
                    int score = (hw == 1 ? 4 : 0) + (sw == 1 ? -4 : 0) + (sz == 1 ? 2 : 0) + (rate == 1 ? 1 : 0) + (!strncmp(nm, "c2.android.", 11) || !strncmp(nm, "OMX.google.", 11) ? -8 : 0);
                    LOG("[codec] %s candidate: %s (score %d)\n", encoder ? "encoder" : "decoder", sum, score);
                    if (score > best_score) { best_score = score; snprintf(best, sizeof best, "%s", nm); snprintf(best_sum, sizeof best_sum, "%s", sum); found = hw == 1; }
                } else {
                    LOG("[codec] %s candidate: %s (no video capabilities)\n", encoder ? "encoder" : "decoder", sum);
                    if (best_score < 0) { best_score = 0; snprintf(best, sizeof best, "%s", nm); snprintf(best_sum, sizeof best_sum, "%s", sum); found = hw == 1; }
                }
            }
        }
        (*env)->PopLocalFrame(env, NULL);
    }
out:
    (*env)->PopLocalFrame(env, NULL);
    if (name && cap) snprintf(name, cap, "%s", best);
    if (summary && scap) snprintf(summary, scap, "%s", best_sum);
    LOG("[codec] chosen %s for %s: %s\n", encoder ? "encoder" : "decoder", mime, best[0] ? best : "(none found: the default by type)");
    return found;
}

// This device hosts a headset (MainActivity.computeHosting): wake lock, Wi-Fi low-latency lock, multicast lock and the foreground service "Hosting a
// headset" while on, all released when off. While on, plat_compute_hosting_active() is true: the app does not pause audio / the game in the background.
static volatile int g_hosting;
int plat_compute_hosting_active(void) { return g_hosting; }
void plat_compute_hosting(int on) {
    g_hosting = on != 0;
    SDL_SetHint(SDL_HINT_ANDROID_BLOCK_ON_PAUSE, on ? "0" : "1");   // (SDL's event pump blocks while the activity is paused: not while hosting)
    JNIEnv *env = (JNIEnv *)SDL_GetAndroidJNIEnv();
    jobject act = (jobject)SDL_GetAndroidActivity();
    if (!env || !act) return;
    jclass c = (*env)->GetObjectClass(env, act);
    jmethodID m = (*env)->GetStaticMethodID(env, c, "computeHosting", "(Z)V");
    if (m) (*env)->CallStaticVoidMethod(env, c, m, (jboolean)(on != 0));
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    (*env)->DeleteLocalRef(env, c);
    (*env)->DeleteLocalRef(env, act);
    LOG("[host] hosting a headset: %s\n", on ? "on (wake lock, Wi-Fi low-latency lock, multicast lock, foreground service; no pause in the background)" : "off (everything released)");
}
#endif
