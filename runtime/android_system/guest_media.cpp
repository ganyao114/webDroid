#include "guest_media.h"

#include "bionic_internal.h"
#include "native_workers.h"
#include "bionic_math.h"
#include "hybrid_jni_bridge.h"
#include "jni_bridge.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <sstream>

namespace wa::system {
namespace {

constexpr size_t kInputQueueLimit = WA_CODEC_REQUEST_CAPACITY;
thread_local std::map<JNIEnv*, MediaCodecs*> codec_sessions;

constexpr VideoCodecInfo kVideoDecoders[] = {
    {"video/avc", "c2.webdroid.webcodecs.avc.decoder", WA_CODEC_H264},
    {"video/hevc", "c2.webdroid.webcodecs.hevc.decoder", WA_CODEC_HEVC},
    {"video/x-vnd.on2.vp9", "c2.webdroid.webcodecs.vp9.decoder", WA_CODEC_VP9},
    {"video/av01", "c2.webdroid.webcodecs.av1.decoder", WA_CODEC_AV1},
};

bool EqualIgnoreCase(std::string_view left, std::string_view right) {
    const auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? char(c + ('a' - 'A')) : c; };
    return std::ranges::equal(left, right, {}, lower, lower);
}

bool HasStartCode(std::span<const uint8_t> bytes) {
    const auto first = std::ranges::find_if(bytes, [](uint8_t byte) { return byte != 0; });
    return first != bytes.end() && first - bytes.begin() >= 2 && *first == 1;
}

size_t CsdSize(std::span<const std::vector<uint8_t>> buffers) {
    size_t size = 0;
    for (const auto& bytes : buffers) {
        if (bytes.size() > WA_CODEC_AU_CAPACITY || size > WA_CODEC_AU_CAPACITY)
            return WA_CODEC_AU_CAPACITY + 1;
        if (!bytes.empty()) size += bytes.size() + 4;
    }
    return size;
}

int64_t SystemTimeNs() {
    using namespace std::chrono;
    return duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
}

int64_t PresentationDeadline(int64_t time_ns) {
    if (!time_ns) return 0;
    const auto now = SystemTimeNs();
    constexpr int64_t one_second = 1'000'000'000;
    // MediaCodec treats timestamps far from the system clock as immediate.
    return time_ns > now && time_ns <= now + one_second ? time_ns : 0;
}

int64_t PresentationDelay(int64_t deadline_ns) {
    return deadline_ns ? std::max<int64_t>(0, deadline_ns - SystemTimeNs()) / 1000 : 0;
}

int64_t SurfaceTimestamp(int64_t timestamp_us) {
    return std::clamp(timestamp_us, INT64_MIN / 1000, INT64_MAX / 1000) * 1000;
}

// Extractor and encoder services remain unavailable in this runtime.
void NoMediaObject(wa_host_call_ctx_t&) {}

void InvalidMediaObject(wa_host_call_ctx_t& ctx) { ctx.ret0 = MediaCodecs::InvalidObject; }

void NoSample(wa_host_call_ctx_t& ctx) { ctx.ret0 = UINT64_MAX; }

void NoSampleTime(wa_host_call_ctx_t& ctx) {
    dbt::SetScalarResult(ctx, dbt::ArgKind::Long, UINT64_MAX);
}

} // namespace

std::span<const VideoCodecInfo> VideoDecoderCatalog() { return kVideoDecoders; }

const VideoCodecInfo* FindVideoDecoder(std::string_view name, bool by_type) {
    for (const auto& codec : kVideoDecoders)
        if (by_type ? EqualIgnoreCase(name, codec.mime) : name == codec.name) return &codec;
    return nullptr;
}

struct MediaCodecs::Decoder {
    enum class State { Initial, Configured, Started, Flushed };
    const VideoCodecInfo& info;
    State state = State::Initial;
    VideoFormat input, output;
    std::unique_ptr<CodecSurface> surface;
    std::vector<std::vector<uint8_t>> csd;
    std::deque<wa_codec_event_t> outputs;
    std::map<uint32_t, wa_codec_event_t> dequeued;
    uint32_t stream = 0, next_buffer = 0;
#ifdef __EMSCRIPTEN__
    uint64_t output_progress = 0;
    uint64_t input_yielded_at = UINT64_MAX;
#endif
    int32_t error = 0;
    bool input_owned = false, eos = false, format_changed = false, crop = false;
    jweak callback_owner = nullptr;
    bool error_posted = false;
};

MediaCodecs::MediaCodecs(wa_sf_t* scene) : scene_(scene) {}

MediaCodecs::~MediaCodecs() {
    if (!env_) return;
    auto& jni = interp::JniBridge::From(env_);
    for (const auto& [_, codec] : decoders_)
        if (codec->callback_owner) jni.DeleteWeak(codec->callback_owner);
    codec_sessions.erase(env_);
}

void MediaCodecs::BindEnvironment(JNIEnv* env) {
    codec_sessions.emplace(env, this);
    env_ = env;
}

MediaCodecs* MediaCodecs::Find(JNIEnv* env) {
    const auto found = codec_sessions.find(env);
    return found == codec_sessions.end() ? nullptr : found->second;
}

uint32_t MediaCodecs::Create(const VideoCodecInfo& info) {
    const auto handle = next_handle_++;
    decoders_.emplace(handle, std::make_unique<Decoder>(Decoder{.info = info}));
    return handle;
}

MediaCodecs::Decoder* MediaCodecs::Get(uint32_t handle) {
    const auto found = decoders_.find(handle);
    return found == decoders_.end() ? nullptr : found->second.get();
}

const VideoCodecInfo& MediaCodecs::Info(const Decoder& codec) const { return codec.info; }

int32_t MediaCodecs::Configure(Decoder& codec, VideoFormat format, std::unique_ptr<CodecSurface> surface) {
    if (codec.state != Decoder::State::Initial) return InvalidOperation;
    if (!surface || !EqualIgnoreCase(format.mime, codec.info.mime) || format.width <= 0 ||
        format.height <= 0 || format.rotation % 90 || CsdSize(format.csd) > WA_CODEC_AU_CAPACITY)
        return InvalidParameter;
    std::vector<std::vector<uint8_t>> csd;
    for (const auto& bytes : format.csd)
        if (!bytes.empty()) csd.push_back(bytes);
    VideoFormat output{.mime = codec.info.mime, .width = format.width, .height = format.height};
    codec.input = std::move(format);
    codec.output = std::move(output);
    codec.csd = std::move(csd);
    codec.surface = std::move(surface);
    codec.state = Decoder::State::Configured;
    return 0;
}

int32_t MediaCodecs::Start(Decoder& codec) {
    if (codec.state != Decoder::State::Configured && codec.state != Decoder::State::Flushed)
        return InvalidOperation;
    codec.state = Decoder::State::Started;
    DispatchCallbacks(codec);
    return 0;
}

bool MediaCodecs::IsAsync(const Decoder& codec) { return codec.callback_owner != nullptr; }

int32_t MediaCodecs::SetCallback(Decoder& codec, jobject owner) {
    if (codec.state != Decoder::State::Initial && codec.state != Decoder::State::Configured)
        return InvalidOperation;
    if (!owner) {
        CancelCallbacks(codec, true);
    } else if (!codec.callback_owner) {
        auto& jni = interp::JniBridge::From(env_);
        codec.callback_owner = jni.Weak(jni.Read(owner));
    }
    return 0;
}

void MediaCodecs::CancelCallbacks(Decoder& codec, bool clear) {
    if (!codec.callback_owner) return;
    RemoveCallbackMessages(codec.callback_owner, clear);
    if (clear) interp::JniBridge::From(env_).DeleteWeak(std::exchange(codec.callback_owner, nullptr));
}

void MediaCodecs::BindSurface(Decoder& codec) {
    if (codec.stream) {
        codec.surface->Bind(codec.stream, codec.input.rotation, codec.crop);
        surface_redraw_ = true;
    }
}

bool MediaCodecs::TakeSurfaceRedraw() {
    return std::exchange(surface_redraw_, false);
}

int32_t MediaCodecs::SetSurface(Decoder& codec, std::unique_ptr<CodecSurface> surface) {
    if (codec.state == Decoder::State::Initial) return InvalidOperation;
    if (!surface) return InvalidParameter;
    if (codec.stream) codec.surface->Unbind(codec.stream);
    codec.surface = std::move(surface);
    BindSurface(codec);
    return 0;
}

int32_t MediaCodecs::SetScaling(Decoder& codec, int32_t mode) {
    if (codec.state == Decoder::State::Initial) return InvalidOperation;
    if (mode != 1 && mode != 2) return InvalidParameter;
    codec.crop = mode == 2;
    BindSurface(codec);
    return 0;
}

void MediaCodecs::OpenStream(Decoder& codec) {
    const uint32_t stream = next_stream_++;
    Request request{WA_CODEC_CONFIGURE, stream, {.codec = codec.info.kind,
        .width = static_cast<uint32_t>(codec.input.width), .height = static_cast<uint32_t>(codec.input.height),
        .flags = WA_CODEC_MANAGED_OUTPUT}};
    if (!codec.csd.empty()) {
        const auto& first = codec.csd.front();
        const auto kind = codec.info.kind;
        if ((kind == WA_CODEC_H264 || kind == WA_CODEC_HEVC) &&
            first.size() >= (kind == WA_CODEC_H264 ? 7u : 23u) && first[0] == 1) {
            request.desc.flags |= kind == WA_CODEC_H264 ? WA_CODEC_AVCC : WA_CODEC_HVCC;
            request.bytes = first;
        } else if (kind == WA_CODEC_H264 || kind == WA_CODEC_HEVC) {
            request.desc.flags |= WA_CODEC_PARAMETER_SETS;
            request.bytes.reserve(CsdSize(codec.csd));
            for (const auto& chunk : codec.csd) {
                if (!HasStartCode(chunk)) request.bytes.insert(request.bytes.end(), {0, 0, 0, 1});
                request.bytes.insert(request.bytes.end(), chunk.begin(), chunk.end());
            }
        } else {
            request.bytes = first;
        }
    }
    streams_.emplace(stream, &codec);
    try {
        requests_.push_back(std::move(request));
    } catch (...) {
        streams_.erase(stream);
        throw;
    }
    codec.stream = stream;
    BindSurface(codec);
}

void MediaCodecs::CloseStream(Decoder& codec, bool clear_callback) {
    if (codec.stream) {
        const auto stream = codec.stream;
        const bool unsent = std::ranges::any_of(requests_, [stream](const Request& request) {
            return request.stream == stream && request.action == WA_CODEC_CONFIGURE;
        });
        if (!unsent) requests_.push_back({WA_CODEC_CLOSE, stream});
        std::erase_if(requests_, [stream](const Request& request) {
            return request.stream == stream && request.action != WA_CODEC_CLOSE;
        });
        streams_.erase(stream);
        codec.stream = 0;
        codec.surface->Unbind(stream);
        surface_redraw_ = true;
    }
    codec.input_owned = codec.eos = codec.format_changed = false;
    codec.error = 0;
    codec.error_posted = false;
    codec.outputs.clear();
#ifdef __EMSCRIPTEN__
    ++codec.output_progress;
#endif
    codec.dequeued.clear();
    CancelCallbacks(codec, clear_callback);
    SendRequests();
}

int32_t MediaCodecs::Flush(Decoder& codec) {
    if (codec.state != Decoder::State::Started && codec.state != Decoder::State::Flushed)
        return InvalidOperation;
    if (IsAsync(codec)) codec.state = Decoder::State::Flushed;
    CloseStream(codec);
    return 0;
}

int32_t MediaCodecs::Stop(Decoder& codec) {
    if (codec.state == Decoder::State::Initial) return InvalidOperation;
    CloseStream(codec, true);
    codec.surface.reset();
    codec.csd.clear();
    codec.input = {};
    codec.output = {};
    codec.crop = false;
    codec.state = Decoder::State::Initial;
    return 0;
}

int32_t MediaCodecs::Reset(Decoder& codec) {
    if (codec.state != Decoder::State::Initial) return Stop(codec);
    CancelCallbacks(codec, true);
    return 0;
}

void MediaCodecs::Delete(uint32_t handle) {
    if (auto* codec = Get(handle)) {
        CloseStream(*codec, true);
        decoders_.erase(handle);
    }
}

void MediaCodecs::SendRequests() {
    while (!requests_.empty()) {
        const auto& request = requests_.front();
        const auto size = static_cast<uint32_t>(request.bytes.size());
        int32_t result;
        switch (request.action) {
            case WA_CODEC_CONFIGURE:
                result = wa_codec_configure(scene_, request.stream, &request.desc, request.bytes.data(), size);
                break;
            case WA_CODEC_ACCESS_UNIT:
                result = wa_codec_submit(scene_, request.stream, request.bytes.data(), size,
                    request.timestamp, 0, request.flags);
                break;
            case WA_CODEC_RELEASE_OUTPUT:
                result = wa_codec_release_output(scene_, request.stream, request.token,
                    request.flags, PresentationDelay(request.timestamp));
                break;
            default:
                result = wa_codec_control(scene_, request.stream, request.action);
                break;
        }
        if (result == WA_SF_FULL) return;
        if (result != WA_SF_OK) {
            if (const auto found = streams_.find(request.stream); found != streams_.end())
                found->second->error = CodecError;
        }
        requests_.pop_front();
    }
}

void MediaCodecs::PollEvents() {
    wa_codec_event_t event;
    while (wa_codec_poll(scene_, &event) > 0) {
        const auto found = streams_.find(event.decoder_id);
        if (found == streams_.end()) continue;
        auto& codec = *found->second;
        switch (event.status) {
            case WA_CODEC_DECODED: case WA_CODEC_EOS: codec.outputs.push_back(event); break;
            case WA_CODEC_UNSUPPORTED: codec.error = Unsupported; break;
            case WA_CODEC_ERROR: codec.error = CodecError; break;
        }
    }
    SendRequests();
}

void MediaCodecs::Pump() {
    PollEvents();
    for (auto it = decoders_.begin(); it != decoders_.end();) {
        auto& [handle, codec] = *it++;
        if (!IsAsync(*codec)) continue;
        if (interp::JniBridge::Read(codec->callback_owner)) DispatchCallbacks(*codec);
        else Delete(handle);
    }
}

void MediaCodecs::DispatchCallbacks(Decoder& codec) {
    if (!IsAsync(codec) || codec.state != Decoder::State::Started || env_->ExceptionCheck()) return;
    const auto owner = codec.callback_owner;
    if (codec.error) {
        if (codec.error_posted) return;
        CancelCallbacks(codec, false);
        codec.input_owned = false;
        codec.outputs.clear();
        codec.dequeued.clear();
        PostCallback(owner, CallbackEvent::Error, codec.error);
        codec.error_posted = !env_->ExceptionCheck();
        return;
    }
    while (CanDequeueOutput(codec) && !env_->ExceptionCheck()) {
        BufferInfo info;
        const auto index = TakeOutput(codec, info);
        if (index == FormatChanged) PostCallback(owner, CallbackEvent::Format, 0, nullptr, &codec.output);
        else PostCallback(owner, CallbackEvent::Output, index, &info);
    }
    if (CanDequeueInput(codec) && !env_->ExceptionCheck()) PostCallback(owner, CallbackEvent::Input, TakeInput(codec));
}

bool MediaCodecs::CanDequeueInput(const Decoder& codec) const {
    return !codec.input_owned && !codec.eos && requests_.size() < kInputQueueLimit &&
        codec.outputs.size() < OutputBufferCount;
}

bool MediaCodecs::CanDequeueOutput(const Decoder& codec) {
    return !codec.outputs.empty() && codec.dequeued.size() < OutputBufferCount;
}

#ifdef __EMSCRIPTEN__
void MediaCodecs::PumpNativeWaiters(wa_dbt_t& dbt) {
    PollEvents();
    WakeNativeWaiters(dbt);
}

bool MediaCodecs::DeferInputWaitForOutput(uint32_t handle) {
    auto* codec = Get(handle);
    if (!codec || codec->outputs.size() < OutputBufferCount || !CanDequeueOutput(*codec) ||
        codec->input_yielded_at == codec->output_progress) return false;
    codec->input_yielded_at = codec->output_progress;
    return true;
}

void MediaCodecs::WakeNativeWaiters(wa_dbt_t& dbt) {
    if (dbt.native_workers) {
        dbt.native_workers->WakeMediaWaiters([this](dbt::WaitKind kind, uint64_t address) {
            const auto* codec = Get(address);
            return !codec || codec->state != Decoder::State::Started || codec->error ||
                (kind == dbt::WaitKind::MediaCodecInput ? CanDequeueInput(*codec) : CanDequeueOutput(*codec));
        });
        return;
    }
    for (auto& [id, thread] : dbt.bionic->threads) {
        auto& wait = thread.wait;
        const bool input = wait.kind == dbt::WaitKind::MediaCodecInput;
        if (wait.ready || (!input && wait.kind != dbt::WaitKind::MediaCodecOutput)) continue;
        const auto* codec = Get(wait.address);
        if (!codec || codec->state != Decoder::State::Started || codec->error ||
            (input ? CanDequeueInput(*codec) : CanDequeueOutput(*codec))) {
            wait.ready = true;
            dbt.bionic->signaled_pending = true;
        }
    }
}
#endif

int32_t MediaCodecs::DequeueInput(Decoder& codec) {
    if (codec.state != Decoder::State::Started || IsAsync(codec)) return InvalidOperation;
    PollEvents();
    if (codec.error) return codec.error;
    return TakeInput(codec);
}

int32_t MediaCodecs::TakeInput(Decoder& codec) {
    // A client can retain dequeued output while submitting its next input.
    // DequeueOutput limits those leases independently of the pending frames.
    if (!CanDequeueInput(codec)) return TryAgain;
    codec.input_owned = true;
    return 0;
}

bool MediaCodecs::OwnsInput(const Decoder& codec, uint64_t index) const {
    return index == 0 && codec.input_owned;
}

int32_t MediaCodecs::QueueInput(Decoder& codec, uint64_t index, std::vector<uint8_t> bytes,
                               int64_t timestamp, uint32_t flags) {
    if (codec.state != Decoder::State::Started || codec.eos) return InvalidOperation;
    if (!OwnsInput(codec, index) || bytes.size() > WA_CODEC_AU_CAPACITY ||
        (flags & ~(KeyFrame | CodecConfig | EndOfStream))) return InvalidParameter;
    if (codec.error) return codec.error;
    if (flags & CodecConfig) {
        if (!bytes.empty() && !std::ranges::contains(codec.csd, bytes)) {
            if (codec.csd.size() >= 8 || CsdSize(codec.csd) + bytes.size() + 4 > WA_CODEC_AU_CAPACITY)
                return InvalidParameter;
            codec.csd.push_back(std::move(bytes));
            CloseStream(codec);
        }
        bytes.clear();
    }
    if (!bytes.empty() || (flags & EndOfStream)) {
        if (!codec.stream) OpenStream(codec);
        const uint32_t request_flags = ((flags & KeyFrame) ? WA_CODEC_KEY_FRAME : 0) |
            ((flags & EndOfStream) ? WA_CODEC_END_OF_STREAM : 0);
        requests_.push_back({WA_CODEC_ACCESS_UNIT, codec.stream, {}, request_flags, 0,
            timestamp, std::move(bytes)});
        codec.eos = flags & EndOfStream;
        SendRequests();
    }
    codec.input_owned = false;
    DispatchCallbacks(codec);
    return 0;
}

int32_t MediaCodecs::DequeueOutput(Decoder& codec, BufferInfo& info) {
    if (codec.state != Decoder::State::Started || IsAsync(codec)) return InvalidOperation;
    PollEvents();
    if (codec.error) return codec.error;
    return TakeOutput(codec, info);
}

int32_t MediaCodecs::TakeOutput(Decoder& codec, BufferInfo& info) {
    if (!CanDequeueOutput(codec)) return TryAgain;
    const auto& event = codec.outputs.front();
    const bool eos = event.status == WA_CODEC_EOS;
    const auto width = eos ? codec.output.width : static_cast<int32_t>(event.width);
    const auto height = eos ? codec.output.height : static_cast<int32_t>(event.height);
    if (!codec.format_changed || codec.output.width != width || codec.output.height != height) {
        codec.format_changed = true;
        codec.output.width = width;
        codec.output.height = height;
        return FormatChanged;
    }
    // The deprecated Java output array must remain indexable for every dequeued buffer.
    uint32_t index = codec.next_buffer;
    while (codec.dequeued.contains(index)) index = (index + 1) % OutputBufferCount;
    codec.next_buffer = (index + 1) % OutputBufferCount;
    codec.dequeued.emplace(index, event);
    info = {.size = eos ? 0 : 1, .timestamp = event.timestamp_us, .flags = eos ? EndOfStream : 0};
    codec.outputs.pop_front();
#ifdef __EMSCRIPTEN__
    ++codec.output_progress;
#endif
    return static_cast<int32_t>(index);
}

int32_t MediaCodecs::ReleaseOutput(Decoder& codec, uint64_t index, bool render, int64_t time_ns) {
    if (codec.state != Decoder::State::Started) return InvalidOperation;
    if (index > INT32_MAX) return InvalidParameter;
    const auto found = codec.dequeued.find(static_cast<uint32_t>(index));
    if (found == codec.dequeued.end()) return InvalidParameter;
    const auto event = found->second;
    if (event.detail) {
        // Convert to the browser's relative delay when the request can enter the ring.
        requests_.push_back({WA_CODEC_RELEASE_OUTPUT, codec.stream, {}, render, event.detail,
                             PresentationDeadline(time_ns)});
        SendRequests();
    }
    codec.dequeued.erase(found);
#ifdef __EMSCRIPTEN__
    ++codec.output_progress;
#endif
    if (event.detail && render)
        codec.surface->Present(codec.stream, time_ns ? time_ns : SurfaceTimestamp(event.timestamp_us));
    DispatchCallbacks(codec);
    return 0;
}

const VideoFormat* MediaCodecs::Format(const Decoder& codec, bool input) const {
    if (codec.state == Decoder::State::Initial) return nullptr;
    return input ? &codec.input : &codec.output;
}

uint64_t GuestMedia::NewFormat(wa_dbt_t& dbt, Format format) {
    const auto address = dbt::AllocateGuest(dbt, 1);
    if (!address) throw std::bad_alloc();
    try {
        formats_.emplace(address, std::move(format));
    } catch (...) {
        dbt::FreeGuest(dbt, address);
        throw;
    }
    return address;
}

template<GuestMedia::FormatOp operation>
int32_t GuestMedia::FormatCall(wa_host_call_ctx_t* ctx, void* user) {
    try {
        static_cast<GuestMedia*>(user)->DispatchFormat<operation>(*ctx);
        return WA_OK;
    } catch (const dbt::GuestFault& fault) {
        return fault.status;
    } catch (const std::bad_alloc&) {
        return WA_ERR_NOMEM;
    }
}

template<GuestMedia::FormatOp operation> void GuestMedia::DispatchFormat(wa_host_call_ctx_t& ctx) {
    auto& dbt = *ctx.dbt;
    const dbt::GuestMemory memory(ctx);
    if constexpr (operation == FormatOp::New) {
        ctx.ret0 = NewFormat(dbt, {});
    } else {
        const auto found = formats_.find(ctx.args[0]);
        if (found == formats_.end()) {
            if constexpr (operation == FormatOp::Delete) ctx.ret0 = MediaCodecs::InvalidObject;
            return;
        }
        auto& format = found->second;
        if constexpr (operation == FormatOp::Delete) {
            for (const auto& [_, buffer] : format.buffers) dbt::FreeGuest(dbt, buffer);
            dbt::FreeGuest(dbt, format.text);
            dbt::FreeGuest(dbt, found->first);
            formats_.erase(found);
        } else if constexpr (operation == FormatOp::String) {
            std::ostringstream text;
            bool first = true;
            for (const auto& [name, value] : format.values) {
                if (!std::exchange(first, false)) text << ", ";
                text << name << " = ";
                std::visit([&](const auto& field) {
                    if constexpr (std::is_same_v<std::decay_t<decltype(field)>, std::vector<uint8_t>>)
                        text << "buffer(" << field.size() << ')';
                    else text << field;
                }, value);
            }
            const auto address = dbt::CopyString(dbt, text.str());
            dbt::FreeGuest(dbt, std::exchange(format.text, address));
            ctx.ret0 = address;
        } else {
            dbt::CallReader args(ctx);
            args.Next();
            const auto name = memory.String(args.Next());
            if constexpr (operation == FormatOp::GetInt || operation == FormatOp::GetString ||
                          operation == FormatOp::GetBuffer) {
                const auto value = format.values.find(name);
                if (value == format.values.end()) return;
                if constexpr (operation == FormatOp::GetInt) {
                    if (const auto* number = std::get_if<int32_t>(&value->second)) {
                        memory.Write(args.Next(), *number);
                        ctx.ret0 = 1;
                    }
                } else if constexpr (operation == FormatOp::GetString) {
                    if (const auto* text = std::get_if<std::string>(&value->second)) {
                        memory.WriteWord(args.Next(), dbt::InternString(dbt, *text));
                        ctx.ret0 = 1;
                    }
                } else if (const auto* bytes = std::get_if<std::vector<uint8_t>>(&value->second)) {
                    auto [buffer, inserted] = format.buffers.try_emplace(name, 0);
                    if (inserted && !bytes->empty()) {
                        try {
                            dbt::GuestBuffer storage(dbt, bytes->size());
                            memory.Write(storage.address, bytes->data(), bytes->size());
                            buffer->second = std::exchange(storage.address, 0);
                        } catch (...) {
                            format.buffers.erase(buffer);
                            throw;
                        }
                    }
                    memory.WriteWord(args.Next(), buffer->second);
                    memory.WriteWord(args.Next(), bytes->size());
                    ctx.ret0 = 1;
                }
            } else if constexpr (operation == FormatOp::SetInt) {
                format.values.insert_or_assign(name, static_cast<int32_t>(args.Next()));
            } else if constexpr (operation == FormatOp::SetFloat) {
                format.values.insert_or_assign(name, dbt::ReadFloat<float>(args));
            } else if constexpr (operation == FormatOp::SetString) {
                format.values.insert_or_assign(name, memory.String(args.Next()));
            } else if constexpr (operation == FormatOp::SetBuffer) {
                const auto data = args.Next();
                const auto size = args.Next();
                std::vector<uint8_t> buffer;
                if (size > buffer.max_size()) throw std::bad_alloc();
                dbt::CheckGuest(dbt::CheckMappedAccess(&dbt, data, static_cast<size_t>(size), WA_PROT_READ));
                buffer.resize(static_cast<size_t>(size));
                memory.Read(data, buffer.data(), buffer.size());
                format.values.insert_or_assign(name, std::move(buffer));
                if (const auto old = format.buffers.find(name); old != format.buffers.end()) {
                    dbt::FreeGuest(dbt, old->second);
                    format.buffers.erase(old);
                }
            }
        }
    }
}

template<GuestMedia::CodecOp operation>
int32_t GuestMedia::CodecCall(wa_host_call_ctx_t* ctx, void* user) {
    try {
        static_cast<GuestMedia*>(user)->DispatchCodec(operation, *ctx);
        return WA_OK;
    } catch (const dbt::GuestFault& fault) {
        return fault.status;
    } catch (const std::bad_alloc&) {
        return WA_ERR_NOMEM;
    }
}

void GuestMedia::DispatchCodec(CodecOp operation, wa_host_call_ctx_t& ctx) {
    auto& dbt = *ctx.dbt;
    const dbt::GuestMemory memory(ctx);
    auto* env = windows_ ? windows_->MediaEnvironment() : nullptr;
    auto* media = env ? MediaCodecs::Find(env) : nullptr;
    if (operation == CodecOp::CreateType || operation == CodecOp::CreateName) {
        if (!media || !ctx.args[0]) return;
        const auto* info = FindVideoDecoder(memory.String(ctx.args[0]), operation == CodecOp::CreateType);
        if (!info) return;
        dbt::GuestBuffer object(dbt, 1);
        const auto id = media->Create(*info);
        try {
            codecs_.emplace(object.address, NativeCodec{id});
        } catch (...) {
            media->Delete(id);
            throw;
        }
        ctx.ret0 = std::exchange(object.address, 0);
        return;
    }
    if (operation == CodecOp::ReleaseName) {
        dbt::FreeGuest(dbt, ctx.args[1]);
        return;
    }
    const auto found = codecs_.find(ctx.args[0]);
    auto* codec = media && found != codecs_.end() ? media->Get(found->second.handle) : nullptr;
    if (operation == CodecOp::GetInput || operation == CodecOp::GetOutput) {
        if (ctx.args[2]) memory.WriteWord(ctx.args[2], 0);
        if (!codec || operation == CodecOp::GetOutput || !media->OwnsInput(*codec, ctx.args[1])) return;
        auto& input = found->second.input;
        if (!input) {
            input = dbt::AllocateGuest(dbt, WA_CODEC_AU_CAPACITY);
            if (!input) throw std::bad_alloc();
        }
        if (ctx.args[2]) memory.WriteWord(ctx.args[2], WA_CODEC_AU_CAPACITY);
        ctx.ret0 = input;
        return;
    }
    if (!codec) {
        if (operation != CodecOp::GetFormat && operation != CodecOp::GetInputFormat)
            ctx.ret0 = MediaCodecs::InvalidObject;
        return;
    }
    auto get_surface = [&](uint64_t window) {
        interp::JniBridge& jni = interp::JniBridge::From(env);
        jni.PushFrame(12);
        struct Pop { interp::JniBridge& jni; ~Pop() { jni.PopFrame(nullptr); } } pop{jni};
        auto surface = CodecSurface::FromJava(env, windows_->NativeWindowSurface(window));
        if (env->ExceptionCheck()) env->ExceptionClear();
        return surface;
    };
    int32_t status = 0;
    switch (operation) {
        case CodecOp::Delete:
            media->Delete(found->second.handle);
            dbt::FreeGuest(dbt, found->second.input);
            dbt::FreeGuest(dbt, found->first);
            codecs_.erase(found);
            break;
        case CodecOp::Configure: {
            const auto format = formats_.find(ctx.args[1]);
            if (ctx.args[3] || ctx.args[4]) {
                status = MediaCodecs::Unsupported;
                break;
            }
            if (format == formats_.end()) {
                status = MediaCodecs::InvalidParameter;
                break;
            }
            const auto& source = format->second;
            VideoFormat video{.mime = source.Get<std::string>("mime"), .width = source.Get<int32_t>("width"),
                .height = source.Get<int32_t>("height"), .rotation = source.Get<int32_t>("rotation-degrees")};
            for (size_t i = 0; i < video.csd.size(); ++i)
                video.csd[i] = source.Get<std::vector<uint8_t>>("csd-" + std::to_string(i));
            status = media->Configure(*codec, std::move(video), get_surface(ctx.args[2]));
            break;
        }
        case CodecOp::SetSurface: status = media->SetSurface(*codec, get_surface(ctx.args[1])); break;
        case CodecOp::Start: status = media->Start(*codec); break;
        case CodecOp::Stop: status = media->Stop(*codec); break;
        case CodecOp::Flush: status = media->Flush(*codec); break;
        case CodecOp::DequeueInput:
            // The browser or test pump needs the VM thread to yield between polls.
            status = media->DequeueInput(*codec);
            break;
        case CodecOp::QueueInput: {
            dbt::CallReader args(ctx);
            args.Next();
            const auto index = args.Next(), offset = args.Next(), size = args.Next();
            const auto time = std::bit_cast<int64_t>(args.Next(dbt::ArgKind::Long));
            const auto flags = static_cast<uint32_t>(args.Next());
            const auto input = found->second.input;
            if (offset > WA_CODEC_AU_CAPACITY || size > WA_CODEC_AU_CAPACITY - offset ||
                (size && !input) || !media->OwnsInput(*codec, index)) {
                status = MediaCodecs::InvalidParameter;
                break;
            }
            std::vector<uint8_t> bytes(size);
            if (size) memory.Read(input + offset, bytes.data(), bytes.size());
            status = media->QueueInput(*codec, index, std::move(bytes), time, flags);
            break;
        }
        case CodecOp::DequeueOutput: {
            if (!ctx.args[1]) {
                status = MediaCodecs::InvalidParameter;
                break;
            }
            dbt::CheckGuest(dbt::CheckMappedAccess(&dbt, ctx.args[1], 24, WA_PROT_WRITE));
            MediaCodecs::BufferInfo info;
            status = media->DequeueOutput(*codec, info);
            if (status >= 0) {
                const auto output = ctx.args[1];
                memory.Write(output, info.offset);
                memory.Write(output + 4, info.size);
                memory.Write(output + 8, info.timestamp);
                memory.Write(output + 16, info.flags);
            }
            break;
        }
        case CodecOp::ReleaseOutput:
            status = media->ReleaseOutput(*codec, ctx.args[1], ctx.args[2] != 0, 0);
            break;
        case CodecOp::ReleaseAtTime: {
            dbt::CallReader args(ctx);
            args.Next();
            const auto index = args.Next();
            const auto time = std::bit_cast<int64_t>(args.Next(dbt::ArgKind::Long));
            status = media->ReleaseOutput(*codec, index, true, time);
            break;
        }
        case CodecOp::GetFormat: case CodecOp::GetInputFormat: {
            const bool input = operation == CodecOp::GetInputFormat;
            const auto* video = media->Format(*codec, input);
            if (!video) return;
            Format format;
            format.values = {{"mime", video->mime}, {"width", video->width}, {"height", video->height}};
            if (input) {
                format.values["rotation-degrees"] = video->rotation;
                format.values["max-input-size"] = int32_t(WA_CODEC_AU_CAPACITY);
                for (size_t i = 0; i < video->csd.size(); ++i)
                    if (!video->csd[i].empty()) format.values["csd-" + std::to_string(i)] = video->csd[i];
            } else {
                format.values["color-format"] = MediaCodecs::SurfaceColorFormat;
            }
            ctx.ret0 = NewFormat(dbt, std::move(format));
            return;
        }
        case CodecOp::GetName: {
            if (!ctx.args[1]) {
                status = MediaCodecs::InvalidParameter;
                break;
            }
            const auto name = dbt::CopyString(dbt, media->Info(*codec).name);
            try {
                memory.WriteWord(ctx.args[1], name);
            } catch (...) {
                dbt::FreeGuest(dbt, name);
                throw;
            }
            break;
        }
        default: break;
    }
    ctx.ret0 = static_cast<int64_t>(status);
}

void GuestMedia::Register(wa_dbt_t* dbt) {
    constexpr std::pair<const char*, std::string_view> keys[]{
        {"AMEDIAFORMAT_KEY_AAC_PROFILE", "aac-profile"},
        {"AMEDIAFORMAT_KEY_BIT_RATE", "bitrate"},
        {"AMEDIAFORMAT_KEY_CHANNEL_COUNT", "channel-count"},
        {"AMEDIAFORMAT_KEY_COLOR_FORMAT", "color-format"},
        {"AMEDIAFORMAT_KEY_FRAME_RATE", "frame-rate"},
        {"AMEDIAFORMAT_KEY_HEIGHT", "height"},
        {"AMEDIAFORMAT_KEY_I_FRAME_INTERVAL", "i-frame-interval"},
        {"AMEDIAFORMAT_KEY_MAX_INPUT_SIZE", "max-input-size"},
        {"AMEDIAFORMAT_KEY_MIME", "mime"},
        {"AMEDIAFORMAT_KEY_ROTATION", "rotation-degrees"},
        {"AMEDIAFORMAT_KEY_SAMPLE_RATE", "sample-rate"},
        {"AMEDIAFORMAT_KEY_STRIDE", "stride"},
        {"AMEDIAFORMAT_KEY_WIDTH", "width"},
    };
    const dbt::GuestMemory memory(dbt->mmu, dbt->arch);
    auto slot = dbt::AllocateGuest(*dbt, std::size(keys) * memory.width());
    if (!slot) throw dbt::GuestFault{WA_ERR_NOMEM};
    for (const auto& [name, key] : keys) {
        memory.WriteWord(slot, dbt::InternString(*dbt, key));
        dbt::CheckGuest(wa_dbt_register_data(dbt, "libmediandk.so", name, slot));
        slot += memory.width();
    }

    constexpr dbt::Builtin formats[]{
        {"AMediaFormat_new", FormatCall<FormatOp::New>},
        {"AMediaFormat_delete", FormatCall<FormatOp::Delete>},
        {"AMediaFormat_getInt32", FormatCall<FormatOp::GetInt>},
        {"AMediaFormat_getString", FormatCall<FormatOp::GetString>},
        {"AMediaFormat_getBuffer", FormatCall<FormatOp::GetBuffer>},
        {"AMediaFormat_setInt32", FormatCall<FormatOp::SetInt>},
        {"AMediaFormat_setFloat", FormatCall<FormatOp::SetFloat>},
        {"AMediaFormat_setString", FormatCall<FormatOp::SetString>},
        {"AMediaFormat_setBuffer", FormatCall<FormatOp::SetBuffer>},
        {"AMediaFormat_toString", FormatCall<FormatOp::String>},
    };
    for (const auto& entry : formats) {
        dbt::CheckGuest(wa_dbt_register_symbol(dbt, "libmediandk.so", entry.name, entry.function, this));
    }
    constexpr dbt::Builtin codecs[]{
        {"AMediaCodec_createDecoderByType", CodecCall<CodecOp::CreateType>},
        {"AMediaCodec_createCodecByName", CodecCall<CodecOp::CreateName>},
        {"AMediaCodec_configure", CodecCall<CodecOp::Configure>},
        {"AMediaCodec_delete", CodecCall<CodecOp::Delete>},
        {"AMediaCodec_dequeueInputBuffer", CodecCall<CodecOp::DequeueInput>},
        {"AMediaCodec_dequeueOutputBuffer", CodecCall<CodecOp::DequeueOutput>},
        {"AMediaCodec_flush", CodecCall<CodecOp::Flush>},
        {"AMediaCodec_getInputBuffer", CodecCall<CodecOp::GetInput>},
        {"AMediaCodec_getOutputBuffer", CodecCall<CodecOp::GetOutput>},
        {"AMediaCodec_getOutputFormat", CodecCall<CodecOp::GetFormat>},
        {"AMediaCodec_getInputFormat", CodecCall<CodecOp::GetInputFormat>},
        {"AMediaCodec_queueInputBuffer", CodecCall<CodecOp::QueueInput>},
        {"AMediaCodec_releaseOutputBuffer", CodecCall<CodecOp::ReleaseOutput>},
        {"AMediaCodec_releaseOutputBufferAtTime", CodecCall<CodecOp::ReleaseAtTime>},
        {"AMediaCodec_setOutputSurface", CodecCall<CodecOp::SetSurface>},
        {"AMediaCodec_getName", CodecCall<CodecOp::GetName>},
        {"AMediaCodec_releaseName", CodecCall<CodecOp::ReleaseName>},
        {"AMediaCodec_start", CodecCall<CodecOp::Start>},
        {"AMediaCodec_stop", CodecCall<CodecOp::Stop>},
    };
    for (const auto& entry : codecs)
        dbt::CheckGuest(wa_dbt_register_symbol(dbt, "libmediandk.so", entry.name, entry.function, this));
    constexpr dbt::Builtin media[]{
        {"AMediaCodec_createEncoderByType", dbt::Dispatch<NoMediaObject>},
        {"AMediaExtractor_new", dbt::Dispatch<NoMediaObject>},
        {"AMediaExtractor_delete", dbt::Dispatch<InvalidMediaObject>},
        {"AMediaExtractor_setDataSourceFd", dbt::Dispatch<InvalidMediaObject>},
        {"AMediaExtractor_getTrackCount", dbt::Dispatch<NoMediaObject>},
        {"AMediaExtractor_getTrackFormat", dbt::Dispatch<NoMediaObject>},
        {"AMediaExtractor_selectTrack", dbt::Dispatch<InvalidMediaObject>},
        {"AMediaExtractor_getSampleTime", dbt::Dispatch<NoSampleTime>},
        {"AMediaExtractor_readSampleData", dbt::Dispatch<NoSample>},
        {"AMediaExtractor_advance", dbt::Dispatch<NoMediaObject>},
        {"AMediaExtractor_seekTo", dbt::Dispatch<InvalidMediaObject>},
    };
    dbt::Register(*dbt, "libmediandk.so", media);
}

} // namespace wa::system
