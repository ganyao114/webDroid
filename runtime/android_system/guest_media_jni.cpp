#include "guest_media.h"

#include "bionic_internal.h"
#include "jni_bridge.h"
#include "native_methods.h"

namespace wa::system {
namespace {

using ui_jni::detail::CallSafely;
using ui_jni::detail::Method;
using ui_jni::detail::Register;
using ui_jni::detail::Throw;
using ui_jni::detail::Utf8;

// MediaCodec.EventHandler owns the callback and its selected Looper.
constexpr jint kEventCallback = 1, kEventSetCallback = 2;

class LocalFrame {
  public:
    explicit LocalFrame(interp::JniBridge& jni, size_t capacity = 24) : jni_(jni) { jni_.PushFrame(capacity); }
    ~LocalFrame() { jni_.PopFrame(nullptr); }

  private:
    interp::JniBridge& jni_;
};

void Init(JNIEnv*, jclass) {}

jfieldID ContextField(JNIEnv* env, jobject codec) {
    return env->GetFieldID(env->GetObjectClass(codec), "mNativeContext", "J");
}

jfieldID InputField(JNIEnv* env, jobject codec) {
    return env->GetFieldID(env->GetObjectClass(codec), "mEmbeddedInputBuffer", "Ljava/nio/ByteBuffer;");
}

jobject CodecException(JNIEnv* env, int32_t status) {
    const auto type = env->FindClass("android/media/MediaCodec$CodecException");
    if (!type) return nullptr;
    const auto init = env->GetMethodID(type, "<init>", "(IILjava/lang/String;)V");
    if (!init) return nullptr;
    const auto message = env->NewStringUTF(status == MediaCodecs::Unsupported
        ? "WebCodecs does not support this video configuration" : "WebCodecs decoder failed");
    return env->NewObject(type, init, status, 0, message);
}

void Check(JNIEnv* env, int32_t status) {
    if (status >= MediaCodecs::FormatChanged || env->ExceptionCheck()) return;
    if (status == MediaCodecs::InvalidParameter) {
        Throw(env, "java/lang/IllegalArgumentException", "Invalid MediaCodec buffer, format, or Surface");
    } else if (status == MediaCodecs::CodecError || status == MediaCodecs::Unsupported) {
        if (auto error = CodecException(env, status)) env->Throw(static_cast<jthrowable>(error));
    } else {
        Throw(env, "java/lang/IllegalStateException", "MediaCodec is not in the required state");
    }
}

template<class F>
auto WithCodec(JNIEnv* env, jobject owner, F&& function) {
    using Result = decltype(function(std::declval<MediaCodecs&>(), std::declval<MediaCodecs::Decoder&>()));
    return CallSafely(env, [&]() -> Result {
        auto* media = MediaCodecs::Find(env);
        auto* codec = media ? media->Get(env->GetLongField(owner, ContextField(env, owner))) : nullptr;
        if (codec) return function(*media, *codec);
        Check(env, MediaCodecs::InvalidObject);
        if constexpr (!std::is_void_v<Result>) return Result{};
    });
}

void Setup(JNIEnv* env, jobject owner, jstring name, jboolean by_type, jboolean encoder, jint, jint) {
    CallSafely(env, [&] {
        auto* media = MediaCodecs::Find(env);
        const auto* info = name && !encoder ? FindVideoDecoder(Utf8(env, name), by_type) : nullptr;
        if (!info || !media) {
            Throw(env, by_type ? "java/io/IOException" : "java/lang/IllegalArgumentException",
                  "No WebCodecs decoder matches the requested codec");
            return;
        }
        env->SetLongField(owner, ContextField(env, owner), media->Create(*info));
    });
}

void Release(JNIEnv* env, jobject owner) {
    CallSafely(env, [&] {
        auto* media = MediaCodecs::Find(env);
        if (!media) return;
        const auto field = ContextField(env, owner);
        media->Delete(env->GetLongField(owner, field));
        env->SetObjectField(owner, InputField(env, owner), nullptr);
        env->SetLongField(owner, field, 0);
    });
}

template<auto Operation>
void StateChange(JNIEnv* env, jobject owner) {
    WithCodec(env, owner, [&](auto& media, auto& codec) {
        const auto status = (media.*Operation)(codec);
        if constexpr (Operation == &MediaCodecs::Stop) {
            if (!status) env->SetObjectField(owner, InputField(env, owner), nullptr);
        }
        Check(env, status);
    });
}

void ResetJava(JNIEnv* env, jobject owner) {
    WithCodec(env, owner, [&](auto& media, auto& codec) {
        Check(env, media.Reset(codec));
        env->SetObjectField(owner, InputField(env, owner), nullptr);
    });
}

std::vector<uint8_t> CopyCsd(JNIEnv* env, jobject buffer) {
    const auto type = env->GetObjectClass(buffer);
    const auto remaining = env->GetMethodID(type, "remaining", "()I");
    if (!remaining) return {};
    const auto count = env->CallIntMethod(buffer, remaining);
    if (count < 0 || count > WA_CODEC_AU_CAPACITY) {
        Check(env, MediaCodecs::InvalidParameter);
        return {};
    }
    const auto duplicate_method = env->GetMethodID(type, "duplicate", "()Ljava/nio/ByteBuffer;");
    const auto get = env->GetMethodID(type, "get", "([B)Ljava/nio/ByteBuffer;");
    if (!duplicate_method || !get) return {};
    const auto duplicate = env->CallObjectMethod(buffer, duplicate_method);
    if (!duplicate) return {};
    const auto bytes = env->NewByteArray(count);
    if (!bytes) return {};
    env->CallObjectMethod(duplicate, get, bytes);
    if (env->ExceptionCheck()) return {};
    std::vector<uint8_t> copy(count);
    if (count) env->GetByteArrayRegion(bytes, 0, count, reinterpret_cast<jbyte*>(copy.data()));
    return copy;
}

void ConfigureJava(JNIEnv* env, jobject owner, jobject format, jobject surface, jobject crypto, jint flags) {
    WithCodec(env, owner, [&](auto& media, auto& codec) {
        if (crypto || flags) return Check(env, MediaCodecs::Unsupported);
        if (!format || !surface) return Check(env, MediaCodecs::InvalidParameter);
        const auto type = env->GetObjectClass(format);
        const auto get_int = env->GetMethodID(type, "getInteger", "(Ljava/lang/String;I)I");
        const auto get_string = env->GetMethodID(type, "getString", "(Ljava/lang/String;)Ljava/lang/String;");
        const auto get_buffer = env->GetMethodID(type, "getByteBuffer", "(Ljava/lang/String;)Ljava/nio/ByteBuffer;");
        const auto integer = [&](const char* key) {
            return env->CallIntMethod(format, get_int, env->NewStringUTF(key), 0);
        };
        const auto mime = static_cast<jstring>(env->CallObjectMethod(format, get_string, env->NewStringUTF("mime")));
        if (!mime) return Check(env, MediaCodecs::InvalidParameter);
        VideoFormat video{.mime = Utf8(env, mime), .width = integer("width"), .height = integer("height"),
                          .rotation = integer("rotation-degrees")};
        for (size_t i = 0; i < video.csd.size() && !env->ExceptionCheck(); ++i) {
            const auto key = env->NewStringUTF(("csd-" + std::to_string(i)).c_str());
            const auto buffer = env->CallObjectMethod(format, get_buffer, key);
            if (buffer) video.csd[i] = CopyCsd(env, buffer);
        }
        if (env->ExceptionCheck()) return;
        auto peer = CodecSurface::FromJava(env, surface);
        if (!env->ExceptionCheck()) Check(env, media.Configure(codec, std::move(video), std::move(peer)));
    });
}

void SetSurfaceJava(JNIEnv* env, jobject owner, jobject surface) {
    WithCodec(env, owner, [&](auto& media, auto& codec) {
        auto peer = CodecSurface::FromJava(env, surface);
        if (!env->ExceptionCheck()) Check(env, media.SetSurface(codec, std::move(peer)));
    });
}

void SetScalingJava(JNIEnv* env, jobject owner, jint mode) {
    WithCodec(env, owner, [&](auto& media, auto& codec) { Check(env, media.SetScaling(codec, mode)); });
}

jint DequeueInputJava(JNIEnv* env, jobject owner, [[maybe_unused]] jlong timeout) {
    return WithCodec(env, owner, [&](auto& media, auto& codec) {
        const auto index = media.DequeueInput(codec);
#ifdef __EMSCRIPTEN__
        media.NoteJavaDequeue(env, owner, true, timeout, index);
#endif
        Check(env, index);
        return index;
    });
}

jobject AllocateDirectBuffer(JNIEnv* env, jclass type, jint capacity) {
    if (!type) return nullptr;
    const auto alloc = env->GetStaticMethodID(type, "allocateDirect", "(I)Ljava/nio/ByteBuffer;");
    return alloc ? env->CallStaticObjectMethod(type, alloc, capacity) : nullptr;
}

jobject InputBuffer(JNIEnv* env, jobject owner) {
    const auto field = InputField(env, owner);
    if (const auto existing = env->GetObjectField(owner, field)) return existing;
    const auto buffer = AllocateDirectBuffer(env, env->FindClass("java/nio/ByteBuffer"), WA_CODEC_AU_CAPACITY);
    if (buffer) env->SetObjectField(owner, field, buffer);
    return buffer;
}

jobjectArray LegacySurfaceBuffers(JNIEnv* env, jclass type) {
    // Codec2 gives legacy graphic output slots distinct read-only views of a shared dummy byte.
    const auto backing = AllocateDirectBuffer(env, type, 1);
    if (!backing) return nullptr;
    const auto read_only = env->GetMethodID(type, "asReadOnlyBuffer", "()Ljava/nio/ByteBuffer;");
    if (!read_only) return nullptr;
    const auto slots = env->NewObjectArray(MediaCodecs::OutputBufferCount, type, nullptr);
    if (!slots) return nullptr;
    for (jsize index = 0; index < MediaCodecs::OutputBufferCount; ++index) {
        const auto view = env->CallObjectMethod(backing, read_only);
        if (!view) return nullptr;
        env->SetObjectArrayElement(slots, index, view);
        env->DeleteLocalRef(view);
    }
    return slots;
}

jobjectArray GetBuffers(JNIEnv* env, jobject owner, jboolean input) {
    return WithCodec(env, owner, [&](auto& media, auto& codec) -> jobjectArray {
        if (MediaCodecs::IsAsync(codec) || !media.Format(codec, input)) {
            Check(env, MediaCodecs::InvalidOperation);
            return nullptr;
        }
        const auto type = env->FindClass("java/nio/ByteBuffer");
        return input ? env->NewObjectArray(1, type, InputBuffer(env, owner)) : LegacySurfaceBuffers(env, type);
    });
}

jobject GetBuffer(JNIEnv* env, jobject owner, jboolean input, jint index) {
    return WithCodec(env, owner, [&](auto& media, auto& codec) -> jobject {
        if (!input || !media.OwnsInput(codec, index)) return nullptr;
        const auto buffer = InputBuffer(env, owner);
        if (!buffer) return nullptr;
        const auto type = env->GetObjectClass(buffer);
        const auto clear = env->GetMethodID(type, "clear", "()Ljava/nio/Buffer;");
        if (!clear) return nullptr;
        env->CallObjectMethod(buffer, clear);
        return buffer;
    });
}

jobject GetImage(JNIEnv*, jobject, jboolean, jint) { return nullptr; }

void QueueInputJava(JNIEnv* env, jobject owner, jint index, jint offset, jint size, jlong pts, jint flags) {
    WithCodec(env, owner, [&](auto& media, auto& codec) {
        if (offset < 0 || size < 0 || offset > WA_CODEC_AU_CAPACITY ||
            size > WA_CODEC_AU_CAPACITY - offset || !media.OwnsInput(codec, index)) {
            return Check(env, MediaCodecs::InvalidParameter);
        }
        std::vector<uint8_t> bytes(size);
        if (size) {
            const auto buffer = env->GetObjectField(owner, InputField(env, owner));
            const auto view = interp::JniBridge::From(env).Vm().DirectBuffer(interp::JniBridge::Read(buffer));
            if (!view || offset > view->capacity || size > view->capacity - offset ||
                !(*view->backing)->Read(view->offset + offset, bytes))
                return Check(env, MediaCodecs::InvalidParameter);
        }
        Check(env, media.QueueInput(codec, index, std::move(bytes), pts, flags));
    });
}

void SetBufferInfo(JNIEnv* env, jobject target, const MediaCodecs::BufferInfo& info) {
    const auto set = env->GetMethodID(env->GetObjectClass(target), "set", "(IIJI)V");
    if (set) env->CallVoidMethod(target, set, info.offset, info.size, jlong(info.timestamp), jint(info.flags));
}

jint DequeueOutputJava(JNIEnv* env, jobject owner, jobject info, [[maybe_unused]] jlong timeout) {
    return WithCodec(env, owner, [&](auto& media, auto& codec) -> jint {
        if (MediaCodecs::IsAsync(codec)) {
            Check(env, MediaCodecs::InvalidOperation);
            return MediaCodecs::InvalidOperation;
        }
        if (!info) {
            Throw(env, "java/lang/NullPointerException", "MediaCodec.BufferInfo");
            return MediaCodecs::TryAgain;
        }
        MediaCodecs::BufferInfo buffer;
        const auto index = media.DequeueOutput(codec, buffer);
#ifdef __EMSCRIPTEN__
        media.NoteJavaDequeue(env, owner, false, timeout, index);
#endif
        if (index < 0) {
            Check(env, index);
        } else {
            SetBufferInfo(env, info, buffer);
        }
        return index;
    });
}

void ReleaseOutputJava(JNIEnv* env, jobject owner, jint index, jboolean render, jboolean timed, jlong ns) {
    WithCodec(env, owner, [&](auto& media, auto& codec) {
        Check(env, media.ReleaseOutput(codec, index, render, timed ? ns : 0));
    });
}

jobject NewMap(JNIEnv* env) {
    const auto type = env->FindClass("java/util/HashMap");
    return env->NewObject(type, env->GetMethodID(type, "<init>", "()V"));
}

jobject GlobalSettings(JNIEnv* env, jclass) { return NewMap(env); }

jobject FormatMap(JNIEnv* env, const VideoFormat& format, bool input) {
    const auto map = NewMap(env);
    if (!map) return nullptr;
    const auto put = env->GetMethodID(env->GetObjectClass(map), "put",
                                      "(Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;");
    const auto integer = env->FindClass("java/lang/Integer");
    const auto box = env->GetStaticMethodID(integer, "valueOf", "(I)Ljava/lang/Integer;");
    const auto value = [&](const char* key, jobject entry) {
        env->CallObjectMethod(map, put, env->NewStringUTF(key), entry);
    };
    const auto number = [&](const char* key, jint n) {
        value(key, env->CallStaticObjectMethod(integer, box, n));
    };
    value("mime", env->NewStringUTF(format.mime.c_str()));
    number("width", format.width);
    number("height", format.height);
    if (input) {
        number("rotation-degrees", format.rotation);
        number("max-input-size", WA_CODEC_AU_CAPACITY);
        const auto byte_buffer = env->FindClass("java/nio/ByteBuffer");
        const auto wrap = env->GetStaticMethodID(byte_buffer, "wrap", "([B)Ljava/nio/ByteBuffer;");
        for (size_t i = 0; i < format.csd.size(); ++i) {
            const auto& csd = format.csd[i];
            if (csd.empty()) continue;
            const auto array = env->NewByteArray(csd.size());
            if (!array) return nullptr;
            env->SetByteArrayRegion(array, 0, csd.size(), reinterpret_cast<const jbyte*>(csd.data()));
            value(("csd-" + std::to_string(i)).c_str(), env->CallStaticObjectMethod(byte_buffer, wrap, array));
        }
    } else {
        number("color-format", MediaCodecs::SurfaceColorFormat);
    }
    return map;
}

jobject GetFormat(JNIEnv* env, jobject owner, jboolean input) {
    return WithCodec(env, owner, [&](auto& media, auto& codec) -> jobject {
        if (const auto* format = media.Format(codec, input)) return FormatMap(env, *format, input);
        Check(env, MediaCodecs::InvalidOperation);
        return nullptr;
    });
}

jobject GetOutputFormat(JNIEnv* env, jobject owner, jint) { return GetFormat(env, owner, JNI_FALSE); }

jstring CanonicalName(JNIEnv* env, jobject owner) {
    return WithCodec(env, owner, [&](auto& media, auto& codec) {
        return env->NewStringUTF(media.Info(codec).name);
    });
}

jobject OwnCodecInfo(JNIEnv* env, jobject owner) {
    if (const auto name = CanonicalName(env, owner)) {
        const auto list = env->FindClass("android/media/MediaCodecList");
        const auto get = env->GetStaticMethodID(list, "getInfoFor", "(Ljava/lang/String;)Landroid/media/MediaCodecInfo;");
        return env->CallStaticObjectMethod(list, get, name);
    }
    return nullptr;
}

void SetCallbackJava(JNIEnv* env, jobject owner, jobject callback) {
    WithCodec(env, owner, [&](auto& media, auto& codec) {
        Check(env, media.SetCallback(codec, callback ? owner : nullptr));
    });
}

void SetParameters(JNIEnv* env, jobject owner, jobjectArray, jobjectArray) {
    WithCodec(env, owner, [&](auto& media, auto& codec) {
        if (!media.Format(codec, true)) Check(env, MediaCodecs::InvalidOperation);
    });
}

jint Count(JNIEnv*, jclass) { return VideoDecoderCatalog().size(); }

const VideoCodecInfo* At(JNIEnv* env, jint index) {
    const auto catalog = VideoDecoderCatalog();
    if (index >= 0 && size_t(index) < catalog.size()) return &catalog[index];
    Throw(env, "java/lang/IllegalArgumentException", "Invalid codec index");
    return nullptr;
}

jstring CodecName(JNIEnv* env, jclass, jint index) {
    const auto* codec = At(env, index);
    return codec ? env->NewStringUTF(codec->name) : nullptr;
}

jint Attributes(JNIEnv* env, jclass, jint index) {
    return At(env, index) ? (1 << 3) : 0; // MediaCodecInfo.FLAG_IS_HARDWARE_ACCELERATED
}

jobjectArray SupportedTypes(JNIEnv* env, jclass, jint index) {
    const auto* codec = At(env, index);
    if (!codec) return nullptr;
    const auto type = env->FindClass("java/lang/String");
    return env->NewObjectArray(1, type, env->NewStringUTF(codec->mime));
}

jint FindByName(JNIEnv* env, jclass, jstring name) {
    return CallSafely(env, [&]() -> jint {
        const auto* codec = name ? FindVideoDecoder(Utf8(env, name), false) : nullptr;
        if (codec) return codec - VideoDecoderCatalog().data();
        Throw(env, "java/lang/IllegalArgumentException", "Unknown codec name");
        return -1;
    });
}

} // namespace

void MediaCodecs::RemoveCallbackMessages(jobject owner_ref, bool clear) {
    auto* env = env_;
    if (env->ExceptionCheck()) return;
    LocalFrame frame(interp::JniBridge::From(env));
    const auto owner = env->NewLocalRef(owner_ref);
    if (!owner) return;
    const auto type = env->GetObjectClass(owner);
    const auto field = env->GetFieldID(type, "mCallbackHandler", "Landroid/media/MediaCodec$EventHandler;");
    if (!field) return;
    if (const auto handler = env->GetObjectField(owner, field)) {
        const auto remove = env->GetMethodID(env->GetObjectClass(handler), "removeMessages", "(I)V");
        if (!remove) return;
        env->CallVoidMethod(handler, remove, kEventCallback);
        if (clear) env->CallVoidMethod(handler, remove, kEventSetCallback);
    }
    if (clear && !env->ExceptionCheck()) {
        const auto callback = env->GetFieldID(type, "mCallback", "Landroid/media/MediaCodec$Callback;");
        if (callback) env->SetObjectField(owner, callback, nullptr);
    }
}

void MediaCodecs::PostCallback(jobject owner_ref, CallbackEvent event, int32_t argument,
                               const BufferInfo* info, const VideoFormat* format) {
    auto* env = env_;
    LocalFrame frame(interp::JniBridge::From(env));
    const auto owner = env->NewLocalRef(owner_ref);
    if (!owner) return;
    const auto type = env->GetObjectClass(owner);
    const auto post = env->GetMethodID(type, "postEventFromNative", "(IIILjava/lang/Object;)V");
    if (!post) return;
    jobject payload = nullptr;
    switch (event) {
        case CallbackEvent::Input:
            break;
        case CallbackEvent::Output: {
            const auto buffer = env->FindClass("android/media/MediaCodec$BufferInfo");
            if (!buffer) return;
            const auto init = env->GetMethodID(buffer, "<init>", "()V");
            if (!init) return;
            payload = env->NewObject(buffer, init);
            if (!payload) return;
            SetBufferInfo(env, payload, *info);
            break;
        }
        case CallbackEvent::Error:
            payload = CodecException(env, argument);
            argument = 0;
            break;
        case CallbackEvent::Format:
            payload = FormatMap(env, *format, false);
            break;
    }
    if (!env->ExceptionCheck())
        env->CallNonvirtualVoidMethod(owner, type, post, kEventCallback, static_cast<jint>(event), argument, payload);
}

#ifdef __EMSCRIPTEN__
MediaCodecs::JavaDequeueCapture::JavaDequeueCapture(MediaCodecs* media, wa_dbt_t& dbt)
    : media_(media), dbt_(dbt), thread_(dbt::CurrentThread(dbt)->id) {
    if (media_) previous_ = std::exchange(media_->java_dequeue_, this);
}

MediaCodecs::JavaDequeueCapture::~JavaDequeueCapture() {
    if (media_) media_->java_dequeue_ = previous_;
}

void MediaCodecs::JavaDequeueCapture::WaitAfterCall(bool input, int32_t result) const {
    if (result != TryAgain || !handle_ || input != input_ || dbt::Clock::now() >= deadline_) return;
    auto& wait = dbt::CurrentThread(dbt_)->wait;
    if (wait.kind == dbt::WaitKind::None) {
        // The delegate has already returned TRY_AGAIN. When input is waiting
        // on an output the player can drain, let its native caller release
        // the mutex before sleeping for more input. Yield once per progress
        // so repeated polls for the same output still park.
        const bool drain_output = input && dbt::CurrentThread(dbt_)->owned_mutexes && media_->DeferInputWaitForOutput(handle_);
        wait = {.kind = input ? dbt::WaitKind::MediaCodecInput : dbt::WaitKind::MediaCodecOutput,
                .address = handle_, .deadline = deadline_, .ready = drain_output, .resume_after_call = true};
    }
}

void MediaCodecs::NoteJavaDequeue(JNIEnv* env, jobject owner, bool input, int64_t timeout_us, int32_t result) {
    auto* capture = java_dequeue_;
    if (!capture || dbt::CurrentThread(capture->dbt_)->id != capture->thread_) return;
    capture->handle_ = 0;
    if (result != TryAgain || timeout_us <= 0 || env->ExceptionCheck()) return;
    const auto handle = env->GetLongField(owner, ContextField(env, owner));
    if (!handle || env->ExceptionCheck()) return;
    using namespace std::chrono;
    const auto now = dbt::Clock::now();
    capture->deadline_ = now + std::min(microseconds(timeout_us), duration_cast<microseconds>(dbt::kNoDeadline - now));
    capture->handle_ = static_cast<uint32_t>(handle);
    capture->input_ = input;
}

void MediaCodecs::WaitForJavaDequeue(wa_dbt_t& dbt, JNIEnv* env, jobject owner,
                                   bool input, int64_t timeout_us, int32_t result) {
    using namespace std::chrono;
    const auto kind = input ? dbt::WaitKind::MediaCodecInput : dbt::WaitKind::MediaCodecOutput;
    const auto previous = dbt::CurrentThread(dbt)->wait;
    // The scheduler restarts the JNI call when an output or slot is
    // available, or when the original deadline expires.
    if (previous.kind == kind) dbt::Park(dbt, kind, previous.address, previous.deadline);
    if (result != TryAgain || timeout_us <= 0 || env->ExceptionCheck()) return;
    const auto now = dbt::Clock::now();
    const auto delay = std::min(microseconds(timeout_us), duration_cast<microseconds>(dbt::kNoDeadline - now));
    const auto deadline = previous.kind == kind ? previous.deadline : now + delay;
    if (deadline <= now) return;
    LocalFrame frame(interp::JniBridge::From(env), 2);
    const auto handle = env->GetLongField(owner, ContextField(env, owner));
    const auto* media = Find(env);
    if (media && handle && !env->ExceptionCheck()) dbt::Park(dbt, kind, handle, deadline);
}
#endif

void MediaCodecs::RegisterJava(interp::Vm& vm) {
    BindEnvironment(vm.JniEnv());
    if (!vm.HasClass("Landroid/media/MediaCodec;")) return;
    Register(vm, "android/media/MediaCodecList",
        Method<Init>(vm, "native_init", "()V"), Method<Count>(vm, "native_getCodecCount", "()I"),
        Method<CodecName>(vm, "getCodecName", "(I)Ljava/lang/String;"),
        Method<CodecName>(vm, "getCanonicalName", "(I)Ljava/lang/String;"),
        Method<Attributes>(vm, "getAttributes", "(I)I"),
        Method<SupportedTypes>(vm, "getSupportedTypes", "(I)[Ljava/lang/String;"),
        Method<FindByName>(vm, "findCodecByName", "(Ljava/lang/String;)I"),
        Method<GlobalSettings>(vm, "native_getGlobalSettings", "()Ljava/util/Map;"));
    Register(vm, "android/media/MediaCodec",
        Method<Init>(vm, "native_init", "()V"),
        Method<Setup>(vm, "native_setup", "(Ljava/lang/String;ZZII)V"),
        Method<Release>(vm, "native_release", "()V"),
        Method<Release>(vm, "native_finalize", "()V"),
        Method<ResetJava>(vm, "native_reset", "()V"),
        Method<ConfigureJava>(vm, "native_configure", "(Landroid/media/MediaFormat;Landroid/view/Surface;Landroid/media/MediaCrypto;I)V"),
        Method<StateChange<&MediaCodecs::Start>>(vm, "native_start", "()V"),
        Method<StateChange<&MediaCodecs::Stop>>(vm, "native_stop", "()V"),
        Method<StateChange<&MediaCodecs::Flush>>(vm, "native_flush", "()V"),
        Method<DequeueInputJava>(vm, "native_dequeueInputBuffer", "(J)I"),
        Method<QueueInputJava>(vm, "native_queueInputBuffer", "(IIIJI)V"),
        Method<GetBuffers>(vm, "getBuffers", "(Z)[Ljava/nio/ByteBuffer;"),
        Method<GetBuffer>(vm, "getBuffer", "(ZI)Ljava/nio/ByteBuffer;"),
        Method<GetImage>(vm, "getImage", "(ZI)Landroid/media/Image;"),
        Method<DequeueOutputJava>(vm, "native_dequeueOutputBuffer", "(Landroid/media/MediaCodec$BufferInfo;J)I"),
        Method<ReleaseOutputJava>(vm, "releaseOutputBuffer", "(IZZJ)V"),
        Method<SetSurfaceJava>(vm, "native_setSurface", "(Landroid/view/Surface;)V"),
        Method<SetScalingJava>(vm, "setVideoScalingMode", "(I)V"),
        Method<GetFormat>(vm, "getFormatNative", "(Z)Ljava/util/Map;"),
        Method<GetOutputFormat>(vm, "getOutputFormatNative", "(I)Ljava/util/Map;"),
        Method<CanonicalName>(vm, "getCanonicalName", "()Ljava/lang/String;"),
        Method<OwnCodecInfo>(vm, "getOwnCodecInfo", "()Landroid/media/MediaCodecInfo;"),
        Method<SetParameters>(vm, "setParameters", "([Ljava/lang/String;[Ljava/lang/Object;)V"),
        Method<SetCallbackJava>(vm, "native_setCallback", "(Landroid/media/MediaCodec$Callback;)V"));
}

} // namespace wa::system
