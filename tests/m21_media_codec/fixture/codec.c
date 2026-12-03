#include <android/native_window_jni.h>
#include <jni.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>
#include <stdint.h>
#include <string.h>

#define JNI(name) Java_com_wasmandroid_video_MediaActivity_native##name
#define PTR(codec) ((AMediaCodec *)(uintptr_t)(codec))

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
