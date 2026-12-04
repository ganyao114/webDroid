#pragma once

#include "wasmandroid/softmmu_linker.h"
#include "wasmandroid/surfaceflinger.h"

#include <array>
#include <chrono>
#include <deque>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

struct _JNIEnv;
class _jobject;
namespace wa::interp { class Vm; }

namespace wa::system {

class HybridJniBridge;
class CodecSurface;

struct VideoCodecInfo {
    const char* mime;
    const char* name;
    uint32_t kind;
};

std::span<const VideoCodecInfo> VideoDecoderCatalog();
const VideoCodecInfo* FindVideoDecoder(std::string_view name, bool by_type);

struct VideoFormat {
    std::string mime;
    int32_t width = 0, height = 0, rotation = 0;
    std::array<std::vector<uint8_t>, 3> csd;
};

// Owns all Java and NDK decoders on the foreground VM thread and demultiplexes
// the scene's single codec event ring.
class MediaCodecs {
  public:
    inline static constexpr int32_t InvalidObject = -10003, InvalidParameter = -10004,
        InvalidOperation = -10005, Unsupported = -10002, CodecError = -10000;
    inline static constexpr int32_t TryAgain = -1, FormatChanged = -2;
    inline static constexpr int32_t SurfaceColorFormat = 0x7f000789;
    inline static constexpr uint32_t OutputBufferCount = 12;
    inline static constexpr uint32_t KeyFrame = 1, CodecConfig = 2, EndOfStream = 4;

    struct BufferInfo {
        int32_t offset = 0, size = 0;
        int64_t timestamp = 0;
        uint32_t flags = 0;
    };
    struct Decoder;

    explicit MediaCodecs(wa_sf_t* scene);
    ~MediaCodecs();
    MediaCodecs(const MediaCodecs&) = delete;
    MediaCodecs& operator=(const MediaCodecs&) = delete;
    void RegisterJava(interp::Vm& vm);
    static MediaCodecs* Find(_JNIEnv* env);

    uint32_t Create(const VideoCodecInfo& info);
    Decoder* Get(uint32_t handle);
    const VideoCodecInfo& Info(const Decoder& codec) const;
    int32_t Configure(Decoder& codec, VideoFormat format, std::unique_ptr<CodecSurface> surface);
    int32_t Start(Decoder& codec);
    int32_t Stop(Decoder& codec);
    int32_t Reset(Decoder& codec);
    int32_t Flush(Decoder& codec);
    void Delete(uint32_t handle);
    int32_t SetCallback(Decoder& codec, _jobject* owner);
    static bool IsAsync(const Decoder& codec);
    int32_t SetSurface(Decoder& codec, std::unique_ptr<CodecSurface> surface);
    int32_t SetScaling(Decoder& codec, int32_t mode);
    int32_t DequeueInput(Decoder& codec);
    bool OwnsInput(const Decoder& codec, uint64_t index) const;
    int32_t QueueInput(Decoder& codec, uint64_t index, std::vector<uint8_t> bytes,
                       int64_t timestamp, uint32_t flags);
    int32_t DequeueOutput(Decoder& codec, BufferInfo& info);
    int32_t ReleaseOutput(Decoder& codec, uint64_t index, bool render, int64_t time_ns);
    const VideoFormat* Format(const Decoder& codec, bool input) const;
    bool HasVideoStreams() const { return !streams_.empty(); }
    void Pump();
    bool TakeSurfaceRedraw();
#ifdef __EMSCRIPTEN__
    class JavaDequeueCapture {
      public:
        JavaDequeueCapture(MediaCodecs* media, wa_dbt_t& dbt);
        ~JavaDequeueCapture();
        JavaDequeueCapture(const JavaDequeueCapture&) = delete;
        JavaDequeueCapture& operator=(const JavaDequeueCapture&) = delete;
        void WaitAfterCall(bool input, int32_t result) const;

      private:
        friend class MediaCodecs;
        MediaCodecs* media_;
        wa_dbt_t& dbt_;
        uint64_t thread_;
        JavaDequeueCapture* previous_ = nullptr;
        std::chrono::steady_clock::time_point deadline_{};
        uint32_t handle_ = 0;
        bool input_ = false;
    };
    void PumpNativeWaiters(wa_dbt_t& dbt);
    void WakeNativeWaiters(wa_dbt_t& dbt);
    static void WaitForJavaDequeue(wa_dbt_t& dbt, _JNIEnv* env, _jobject* owner,
                                   bool input, int64_t timeout_us, int32_t result);
    void NoteJavaDequeue(_JNIEnv* env, _jobject* owner, bool input, int64_t timeout_us, int32_t result);
#endif

  private:
    struct Request {
        uint32_t action, stream;
        wa_codec_desc_t desc{};
        uint32_t flags = 0, token = 0;
        // Access unit PTS in microseconds or render deadline in monotonic nanoseconds.
        int64_t timestamp = 0;
        std::vector<uint8_t> bytes;
    };
    void OpenStream(Decoder& codec);
    void CloseStream(Decoder& codec, bool clear_callback = false);
    void PollEvents();
    void SendRequests();
    bool CanDequeueInput(const Decoder& codec) const;
    static bool CanDequeueOutput(const Decoder& codec);
    int32_t TakeInput(Decoder& codec);
    int32_t TakeOutput(Decoder& codec, BufferInfo& info);
    enum class CallbackEvent : int32_t { Input = 1, Output = 2, Error = 3, Format = 4 };
    void DispatchCallbacks(Decoder& codec);
    void CancelCallbacks(Decoder& codec, bool clear);
    void RemoveCallbackMessages(_jobject* owner, bool clear);
    void PostCallback(_jobject* owner, CallbackEvent event, int32_t argument, const BufferInfo* info = nullptr,
                      const VideoFormat* format = nullptr);
    void BindSurface(Decoder& codec);
    void BindEnvironment(_JNIEnv* env);
#ifdef __EMSCRIPTEN__
    bool DeferInputWaitForOutput(uint32_t handle);
#endif

    wa_sf_t* const scene_;
    _JNIEnv* env_ = nullptr;
    uint32_t next_handle_ = 1, next_stream_ = 1;
    std::map<uint32_t, std::unique_ptr<Decoder>> decoders_;
    std::map<uint32_t, Decoder*> streams_;
    std::deque<Request> requests_;
    bool surface_redraw_ = false;
#ifdef __EMSCRIPTEN__
    JavaDequeueCapture* java_dequeue_ = nullptr;
#endif
};

class CodecSurface {
  public:
    ~CodecSurface();
    CodecSurface(const CodecSurface&) = delete;
    CodecSurface& operator=(const CodecSurface&) = delete;
    static std::unique_ptr<CodecSurface> FromJava(_JNIEnv* env, _jobject* surface);
    void Bind(uint32_t stream, int32_t rotation, bool crop);
    void Unbind(uint32_t stream);
    void Present(uint32_t stream, int64_t timestamp_ns);

  private:
    struct Peer;
    explicit CodecSurface(std::unique_ptr<Peer> peer);
    std::unique_ptr<Peer> peer_;
};

class GuestMedia {
  public:
    void Register(wa_dbt_t* dbt);
    void BindWindows(HybridJniBridge& windows) { windows_ = &windows; }

  private:
    enum class FormatOp {
        New, Delete, GetInt, GetString, GetBuffer, SetInt, SetFloat, SetString, SetBuffer, String,
    };
    enum class CodecOp {
        CreateType, CreateName, Delete, Configure, Start, Stop, Flush, SetSurface,
        GetInput, GetOutput, DequeueInput, QueueInput, DequeueOutput, ReleaseOutput,
        ReleaseAtTime, GetFormat, GetInputFormat, GetName, ReleaseName,
    };
    using Value = std::variant<int32_t, float, std::string, std::vector<uint8_t>>;
    struct Format {
        std::map<std::string, Value, std::less<>> values;
        std::map<std::string, uint64_t, std::less<>> buffers;
        uint64_t text = 0;

        template<class T> T Get(std::string_view key) const {
            const auto found = values.find(key);
            if (found != values.end()) {
                if (const auto* value = std::get_if<T>(&found->second)) return *value;
            }
            return T{};
        }
    };
    struct NativeCodec {
        uint32_t handle;
        uint64_t input = 0;
    };
    template<FormatOp operation> static int32_t FormatCall(wa_host_call_ctx_t* ctx, void* user);
    template<FormatOp operation> void DispatchFormat(wa_host_call_ctx_t& ctx);
    template<CodecOp operation> static int32_t CodecCall(wa_host_call_ctx_t* ctx, void* user);
    void DispatchCodec(CodecOp operation, wa_host_call_ctx_t& ctx);
    uint64_t NewFormat(wa_dbt_t& dbt, Format format);

    HybridJniBridge* windows_ = nullptr;
    std::map<uint64_t, Format> formats_;
    std::map<uint64_t, NativeCodec> codecs_;
};

} // namespace wa::system
