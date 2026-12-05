#include <android/native_window_jni.h>
#include <jni.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <string.h>
#include <time.h>

#define JNI(name) Java_com_wasmandroid_video_MediaActivity_native##name
#define PTR(codec) ((AMediaCodec *)(uintptr_t)(codec))

static struct {
    JavaVM *vm;
    jobject track;
    jbyteArray pcm;
    atomic_int result;
} probe;

static jint call_int(JNIEnv *env, jobject target, jmethodID method, ...) {
    va_list arguments;
    va_start(arguments, method);
    jint result = (*env)->CallIntMethodV(env, target, method, arguments);
    va_end(arguments);
    return result;
}

static int check_audio(JNIEnv *env) {
    jclass type = (*env)->GetObjectClass(env, probe.track);
    jmethodID head = (*env)->GetMethodID(env, type, "getPlaybackHeadPosition", "()I");
    jmethodID write = (*env)->GetMethodID(env, type, "write", "([BII)I");
    jmethodID write_mode = (*env)->GetMethodID(env, type, "write", "([BIII)I");
    jmethodID capacity = (*env)->GetMethodID(env, type, "getBufferCapacityInFrames", "()I");
    if (!head || !write || !write_mode || !capacity) return -2;
    if (call_int(env, probe.track, capacity) != 5760) return -3;
    jint previous = 0;
    for (unsigned i = 0; i < 256; ++i) {
        jboolean copy = JNI_FALSE;
        jbyte *bytes = (*env)->GetByteArrayElements(env, probe.pcm, &copy);
        if (!bytes) return -4;
        if (i == 0) {
            bytes[0] = 37;
            (*env)->ReleaseByteArrayElements(env, probe.pcm, bytes, JNI_COMMIT);
            if (bytes[0] != 37) return -5;
            bytes[0] = 9;
        } else if (bytes[0] != 37) {
            return -5;
        }
        (*env)->ReleaseByteArrayElements(env, probe.pcm, bytes, i == 0 ? JNI_ABORT : 0);
        if (!copy) return -6;

        const jint position = call_int(env, probe.track, head);
        if (position < previous) return -7;
        previous = position;
        const jvalue args[] = {{.l = probe.pcm}, {.i = 0}, {.i = 192}, {.i = 1}};
        const jint wrote = i % 2 ? call_int(env, probe.track, write, probe.pcm, 0, 192) :
            (*env)->CallIntMethodA(env, probe.track, write_mode, args);
        if ((*env)->ExceptionCheck(env) || wrote < 0 || wrote > 192 || wrote % 2) return -8;
        nanosleep(&(struct timespec){.tv_nsec = 1000000}, NULL);
    }
    return previous > 0 ? 1 : -9;
}

static void *audio_worker(void *unused) {
    (void)unused;
    pthread_setname_np(pthread_self(), "AudioTrackProbe");
    JNIEnv *env = NULL;
    if ((*probe.vm)->AttachCurrentThread(probe.vm, &env, NULL) != JNI_OK) {
        atomic_store(&probe.result, -1);
        return NULL;
    }
    const int result = check_audio(env);
    (*env)->DeleteGlobalRef(env, probe.pcm);
    (*env)->DeleteGlobalRef(env, probe.track);
    (*probe.vm)->DetachCurrentThread(probe.vm);
    atomic_store(&probe.result, result);
    return NULL;
}

JNIEXPORT jboolean JNICALL JNI(StartAudioProbe)(JNIEnv *env, jclass type, jobject track, jbyteArray pcm) {
    (void)type;
    if ((*env)->GetJavaVM(env, &probe.vm) != JNI_OK) return JNI_FALSE;
    probe.track = (*env)->NewGlobalRef(env, track);
    probe.pcm = (*env)->NewGlobalRef(env, pcm);
    pthread_t worker;
    if (probe.track && probe.pcm && pthread_create(&worker, NULL, audio_worker, NULL) == 0) {
        pthread_detach(worker);
        return JNI_TRUE;
    }
    (*env)->DeleteGlobalRef(env, probe.pcm);
    (*env)->DeleteGlobalRef(env, probe.track);
    return JNI_FALSE;
}

JNIEXPORT jint JNICALL JNI(AudioProbeResult)(JNIEnv *env, jclass type) {
    (void)env;
    (void)type;
    return atomic_load(&probe.result);
}

JNIEXPORT jboolean JNICALL JNI(LegacySurfaceBuffer)(JNIEnv *env, jclass type, jobject buffer) {
    (void)type;
    return (*env)->GetDirectBufferCapacity(env, buffer) == 1
        && (*env)->GetDirectBufferAddress(env, buffer) != NULL;
}

JNIEXPORT jlong JNICALL JNI(Open)(JNIEnv *env, jclass type, jstring mime, jobject surface,
                                 jbyteArray csd0, jint width, jint height) {
    (void)type;
    const char *string = (*env)->GetStringUTFChars(env, mime, NULL);
    if (!string) return 0;
    AMediaFormat *format = AMediaFormat_new();
    AMediaCodec *codec = strcmp(string, "video/avc") == 0
        ? AMediaCodec_createCodecByName("c2.webdroid.webcodecs.avc.decoder")
        : AMediaCodec_createDecoderByType(string);
    AMediaFormat_setString(format, AMEDIAFORMAT_KEY_MIME, string);
    (*env)->ReleaseStringUTFChars(env, mime, string);
    AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_WIDTH, width);
    AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_HEIGHT, height);
    jbyte *config = (*env)->GetByteArrayElements(env, csd0, NULL);
    if (config) {
        AMediaFormat_setBuffer(format, "csd-0", config, (*env)->GetArrayLength(env, csd0));
        (*env)->ReleaseByteArrayElements(env, csd0, config, JNI_ABORT);
    }
    ANativeWindow *window = ANativeWindow_fromSurface(env, surface);
    const int result = codec && window && config ? AMediaCodec_configure(codec, format, window, NULL, 0) : -1;
    if (window) ANativeWindow_release(window);
    AMediaFormat_delete(format);
    if (codec && result == 0 && AMediaCodec_start(codec) == 0) {
        AMediaFormat *input = AMediaCodec_getInputFormat(codec);
        void *csd = NULL;
        size_t size = 0;
        const bool valid = input && AMediaFormat_getBuffer(input, "csd-0", &csd, &size) && csd && size > 0;
        if (input) AMediaFormat_delete(input);
        if (valid) return (jlong)(uintptr_t)codec;
    }
    if (codec) AMediaCodec_delete(codec);
    return 0;
}

JNIEXPORT jint JNICALL JNI(Queue)(JNIEnv *env, jclass type, jlong value, jbyteArray frame,
                                 jlong pts, jint flags) {
    (void)type;
    AMediaCodec *codec = PTR(value);
    const ssize_t index = AMediaCodec_dequeueInputBuffer(codec, 0);
    if (index < 0) return index;
    size_t capacity;
    uint8_t *data = AMediaCodec_getInputBuffer(codec, index, &capacity);
    const jsize size = (*env)->GetArrayLength(env, frame);
    if (!data || (size_t)size + 3 > capacity) return -100;
    (*env)->GetByteArrayRegion(env, frame, 0, size, (jbyte *)(data + 3));
    return AMediaCodec_queueInputBuffer(codec, index, 3, size, pts, flags);
}

JNIEXPORT jlong JNICALL JNI(Output)(JNIEnv *env, jclass type, jlong value, jboolean render,
                                   jint width, jint height) {
    (void)env;
    (void)type;
    AMediaCodec *codec = PTR(value);
    AMediaCodecBufferInfo info;
    const ssize_t index = AMediaCodec_dequeueOutputBuffer(codec, &info, 0);
    if (index == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
        AMediaFormat *format = AMediaCodec_getOutputFormat(codec);
        int32_t w, h, color;
        const bool valid = format && AMediaFormat_getInt32(format, AMEDIAFORMAT_KEY_WIDTH, &w) && w == width
            && AMediaFormat_getInt32(format, AMEDIAFORMAT_KEY_HEIGHT, &h) && h == height
            && AMediaFormat_getInt32(format, AMEDIAFORMAT_KEY_COLOR_FORMAT, &color) && color == 0x7f000789;
        if (format) AMediaFormat_delete(format);
        return valid ? index : -100;
    }
    if (index < 0) return index;
    const bool eos = (info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) != 0;
    size_t count = 1;
    if (AMediaCodec_getOutputBuffer(codec, index, &count) || count || info.offset ||
        (eos ? info.size != 0 : info.size <= 0) || AMediaCodec_releaseOutputBuffer(codec, index, render && !eos))
        return -101;
    return eos ? -3 : info.presentationTimeUs;
}

JNIEXPORT jint JNICALL JNI(Flush)(JNIEnv *env, jclass type, jlong value) {
    (void)env;
    (void)type;
    return AMediaCodec_flush(PTR(value));
}

JNIEXPORT jint JNICALL JNI(Close)(JNIEnv *env, jclass type, jlong value) {
    (void)env;
    (void)type;
    const int stop = AMediaCodec_stop(PTR(value));
    const int release = AMediaCodec_delete(PTR(value));
    return stop ? stop : release;
}
