#include "foreground_test.h"
#include "foreground_test_access.h"
#include "guest_audio.h"
#include "guest_media.h"
#include "jni_bridge.h"
#include "../../runtime/hal_browser/audio_ring.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <ctime>
#include <iostream>
#include <map>
#include <thread>
#include <utility>

namespace {

using namespace hybrid_test;

void RunPlaybackClock() {
    using namespace wa::audio;
    auto& ring = *Ring();
    // Cross the shared cursor's 32-bit wrap during the first write.
    Cursor(ring.read_pos).store(UINT32_MAX - 3);
    Cursor(ring.write_pos).store(UINT32_MAX - 3);
    const auto drain = [&](uint32_t frames) {
        const auto available = Cursor(ring.write_pos).load() - Cursor(ring.read_pos).load();
        Require(available >= frames, "The consumer must have PCM to drain");
        Cursor(ring.read_pos).fetch_add(frames, std::memory_order_release);
    };
    PcmStream track(Backend::AudioTrack, 24000, 1, Encoding::S16);
    PcmStream other(Backend::OpenSLES, 48000, 1, Encoding::S16);
    const std::array<uint8_t, 8> pcm{};
    track.SetPlaying(true);
    other.SetPlaying(true);
    Require(other.Write(pcm) == 4 && track.Write(pcm) == 4, "Queue two PCM streams");
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    Require(track.Position() == 0, "Wall time alone must not advance the playback head");
    drain(4);
    Require(other.Position() == 4 && track.Position() == 0, "Ignore another stream's frames across wrap");
    drain(4);
    Require(track.Position() == 2, "Convert consumed ring frames to the source rate");
    track.SetPlaying(false);
    drain(4);
    Require(track.Position() == 2, "Pause holds the head while the output drains");
    track.SetPlaying(true);
    Require(track.Position() == 4, "Resume accounts for PCM the output actually consumed");

    track.Write(pcm);
    track.SetRate(48000);
    track.Write(pcm);
    drain(8);
    Require(track.Position() == 8, "Queued PCM retains its original playback rate");
    track.Reset();
    track.Write(pcm);
    drain(4);
    Require(track.Position() == 0, "Flush removes the old playback range from the head");
    drain(4);
    Require(track.Position() == track.Written() && track.Position() == 4, "The head is clamped to submitted frames");
    Require(MinimumBufferFrames(48000) == 5760 && MinimumBufferFrames(44101) == 5293,
            "120 ms buffer floor rounds up to a full source frame");
}

void RunPlaybackGc() {
    using namespace wa::interp;
    constexpr size_t kOldCount = 384 * 1024;
    constexpr size_t kDirtyCount = 256;
    constexpr size_t kCollections = 24;
    Vm vm({.gc_interval = 4096});
    auto& runtime = JniBridge::From(vm.JniEnv()).Vm();
    ScopedHandleScope roots(vm);
    auto& plain = runtime.linker.Resolve("Ljava/lang/Object;");
    vm.SetGcPaused(true);
    auto* holders = roots.Hold(runtime.NewArray(runtime.linker.Resolve("[Ljava/lang/Object;"), kOldCount));
    for (size_t i = 0; i < kOldCount; ++i) holders->SetReferenceElement(i, runtime.heap.Allocate(runtime, plain));
    const auto before = vm.Collect();
    vm.SetGcPaused(false);
    vm.SetGcLatencySensitive(true);

    std::array<double, kCollections> collection_cpu_ms{};
    for (size_t collection = 0; collection < kCollections; ++collection) {
        const auto old = holders->ReferenceArray();
        for (size_t i = 0; i < kDirtyCount; ++i) {
            auto* holder = old[i * (kOldCount / kDirtyCount)];
            // Trace through both survivor ages, then leave a collection with
            // no old holders to trace once the targets promote.
            if (collection % 4 == 0) holder->payload = Value::Ref(runtime.heap.Allocate(runtime, plain));
        }
        while (!runtime.heap.ShouldCollect(runtime.options.gc_interval)) runtime.heap.Allocate(runtime, plain);
        const auto start = std::clock();
        vm.CollectIfNeeded();
        collection_cpu_ms[collection] = double(std::clock() - start) * 1000 / CLOCKS_PER_SEC;
        const size_t expected = collection % 4 == 3 ? 0 : kDirtyCount;
        Require(runtime.heap.LastMinorOldObjectsTraced() == expected,
                "Minor GC traces remembered holders until their targets promote");
        runtime.heap.VerifyRememberedSet();
    }
    const auto after = vm.HeapStats();
    Require(after.major_count == before.major_count && after.minor_count - before.minor_count == kCollections,
            "Playback churn collects the nursery without major collections");
    // Browser E2E measures wall pauses. Check collector work here so host
    // preemption during a concurrent build cannot fail the unit test.
    std::ranges::sort(collection_cpu_ms);
    const auto cpu_p95 = collection_cpu_ms[kCollections - 1 - kCollections / 20];
    Require(cpu_p95 < 5.0, "Playback minor GC CPU p95 was " + std::to_string(cpu_p95));
    std::cout << "Playback minor GC CPU p95 " << cpu_p95 << " ms\n";
}

void CheckSystemDisplay(std::string_view expected) {
    const auto read_display = [](wa::interp::Vm& vm, wa::interp::Object*) {
        wa::interp::ScopedHandleScope roots(vm);
        auto* resources = roots.Hold(vm.CallStatic("Landroid/content/res/Resources;", "getSystem",
                                                   "()Landroid/content/res/Resources;").ref());
        auto* metrics = roots.Hold(vm.CallVirtual(resources, "getDisplayMetrics", "()Landroid/util/DisplayMetrics;").ref());
        return std::to_string(vm.ReadField(metrics, "widthPixels", "I").i()) + 'x' +
            std::to_string(vm.ReadField(metrics, "heightPixels", "I").i()) + " @ " +
            std::to_string(vm.ReadField(metrics, "densityDpi", "I").i()) + " dpi";
    };
    std::array<char, 64> actual{};
    Check(wa::system::RunForegroundProbe(read_display, actual.data(), actual.size()), "Read system display metrics");
    Require(actual.data() == expected, "System display " + std::string(actual.data()) +
            ", expected " + std::string(expected));
}

struct Pump {
    struct Stream {
        uint32_t width, height, token = 0;
    };
    wa_sf_t* scene;
    uint32_t expected_kind, expected_flags;
    bool fail_decode = false;
    std::map<uint32_t, Stream> streams;
    uint32_t configured = 0, decoded = 0, rendered = 0, discarded = 0, closed = 0, eos = 0;

    void Event(const wa_codec_event_t& event) {
        Require(wa_codec_push_event(scene, &event) == WA_SF_OK, "Publish deterministic codec event");
    }

    void Read() {
        auto* ring = wa_sf_codec_requests(scene);
        auto read = __atomic_load_n(&ring->header.read_index, __ATOMIC_RELAXED);
        const auto write = __atomic_load_n(&ring->header.write_index, __ATOMIC_ACQUIRE);
        while (read != write) {
            const auto& req = ring->entries[read % WA_CODEC_REQUEST_CAPACITY];
            const auto id = req.decoder_id;
            const bool in_band = expected_flags == WA_CODEC_MANAGED_OUTPUT;
            switch (req.action) {
                case WA_CODEC_CONFIGURE:
                    Require(req.codec == expected_kind && req.flags == expected_flags &&
                        req.width == 1280 && req.height == 720 && (in_band ? req.byte_size == 0 : req.byte_size > 7),
                        "Codec configuration, CSD representations, and dimensions");
                    Require(streams.try_emplace(id, Stream{req.width, req.height}).second, "Unique codec stream");
                    ++configured;
                    Event({id, WA_CODEC_CONFIGURED, req.width, req.height});
                    break;
                case WA_CODEC_ACCESS_UNIT: {
                    auto& stream = streams.at(id);
                    if (req.byte_size) {
                        if (fail_decode) {
                            Event({id, WA_CODEC_ERROR});
                            Event({id, WA_CODEC_ERROR});
                            break;
                        }
                        Require(req.data[0] == 0 && req.data[1] == 0 &&
                            (req.data[2] == 1 || (req.data[2] == 0 && req.data[3] == 1)),
                            "Guest copied the access unit at the requested offset");
                        Require(stream.token || (req.flags & WA_CODEC_KEY_FRAME), "First AU is a key frame");
                        if (in_band && !stream.token) {
                            Require(req.byte_size > 7 && (req.data[4] & 31) == 7,
                                "First AVC access unit carries its SPS");
                        }
                        Event({id, WA_CODEC_DECODED, stream.width, stream.height,
                               req.timestamp_us, ++stream.token});
                        ++decoded;
                    }
                    if (req.flags & WA_CODEC_END_OF_STREAM) {
                        ++eos;
                        Event({id, WA_CODEC_EOS, 0, 0, req.timestamp_us});
                    }
                    break;
                }
                case WA_CODEC_RELEASE_OUTPUT:
                    Require(req.duration_us != 0 && req.duration_us <= streams.at(id).token, "Release token");
                    if (req.flags & WA_CODEC_RENDER) ++rendered;
                    else ++discarded;
                    break;
                case WA_CODEC_CLOSE:
                    Require(streams.erase(id) == 1, "Close exactly one stream");
                    // A delayed browser callback from the previous stream must not surface after flush.
                    Event({id, WA_CODEC_DECODED, 1, 1, -100, 1});
                    ++closed;
                    break;
                default: Require(false, "Unknown codec request");
            }
            __atomic_store_n(&ring->header.read_index, ++read, __ATOMIC_RELEASE);
        }
    }
};

struct Frame {
    uint32_t video = 0;
    float alpha = 0;
    bool command = false, overlay = false, complete = false, stopped = false, error_handled = false;
};

Frame ReadFrame(wa_sf_t* scene, bool rotated) {
    const auto* packet = wa_sf_frame_acquire(scene);
    Require(packet, "SurfaceFlinger packet");
    Frame result;
    const auto* layers = wa_sf_frame_layers(packet);
    for (uint32_t i = 0; i < packet->layer_count; ++i) {
        const auto& layer = layers[i];
        if (layer.desc.surface_kind == WA_SF_SURFACE_VIDEO_DECODER) {
            Require(layer.desc.parent_id && layer.desc.flags & WA_SF_INLINE_VIDEO, "Inline SurfaceFlinger video layer");
            result.video = layer.desc.resource_id;
        }
        const auto* list = wa_sf_frame_list(packet, &layer);
        for (uint32_t p = 0; p < layer.list_size;) {
            wa_canvas_record_t header;
            std::memcpy(&header, list + p, sizeof(header));
            Require(header.byte_size >= sizeof(header) && header.byte_size <= layer.list_size - p, "DisplayList size");
            if (header.opcode == WA_CANVAS_DRAW_VIDEO) {
                wa_canvas_video_t draw;
                std::memcpy(&draw, list + p + sizeof(header), sizeof(draw));
                Require(draw.rotation_deg == (rotated ? 90 : 0) && draw.alpha > 0 &&
                    draw.alpha <= 1 && draw.dst.r == 256 && draw.dst.b == 240, "View video geometry");
                result.alpha = draw.alpha;
                result.command = true;
            }
            if (header.opcode == WA_CANVAS_DRAW_TEXT) {
                wa_canvas_text_t text;
                std::memcpy(&text, list + p + sizeof(header), sizeof(text));
                const std::string_view label(reinterpret_cast<const char*>(list + p + text.utf8_offset), text.utf8_len);
                if (label == "VIDEO OVERLAY" || label == "VIDEO") result.overlay |= result.command;
                if (label == "Playback complete") result.complete = true;
                if (label == "Playback stopped") result.stopped = true;
                if (label == "Decoder error handled") result.error_handled = true;
            }
            p += header.byte_size;
        }
    }
    wa_sf_frame_release(scene, packet);
    return result;
}

void Run(char** assets, const char* path, const std::string& suffix, uint32_t kind, uint32_t config, bool texture) {
    Foreground foreground(assets[0], assets[1], assets[2]);
    const std::string activity = "com.wasmandroid.video.MediaActivity" + suffix;
    Check(foreground.Boot(path, activity.c_str()), activity);
    if (suffix.empty()) {
        CheckSystemDisplay("480x800 @ 160 dpi");
        Check(wa_system_app_resize(504, 816, 240), "Resize foreground display");
        CheckSystemDisplay("504x816 @ 240 dpi");
        Check(wa_system_app_resize(480, 800, 160), "Restore fixture display");
    }
    auto* scene = wa_system_app_sf_ctx();
    Pump pump{scene, kind, config | WA_CODEC_MANAGED_OUTPUT};
    const bool rebind = suffix == "$Rebind";
    const bool control = suffix == "$SurfaceControlHandoff";
    const uint32_t extra = rebind ? 36 : control ? 18 : 0;
    const int64_t last_frame = rebind ? 245 : 205 + extra;
    constexpr std::array handoffs{
        std::pair{1u, false}, std::pair{3u, true}, std::pair{7u, false}, std::pair{10u, true},
        std::pair{13u, false}, std::pair{15u, true}, std::pair{17u, false}, std::pair{19u, true},
    };
    size_t handoff = 0;
    bool drew_rebind = false;
    for (int64_t frame = 1; frame <= last_frame; ++frame) {
        Check(wa_system_app_tick(frame * 16'666'667), "Decode video on frame " + std::to_string(frame));
        pump.Read();
        if (suffix.starts_with("$Async")) Check(wa_system_app_pump_workers(), "Dispatch codec callbacks");
        if (rebind && pump.configured == 1 && pump.rendered >= 8 && !drew_rebind) {
            const auto active = ReadFrame(scene, texture);
            Require(active.video && pump.streams.contains(active.video) && active.command && active.overlay,
                    "A rebind during background drawing must reach the next display list");
            drew_rebind = true;
        }
        if (control && handoff < handoffs.size() && pump.configured == 1 &&
                pump.rendered == handoffs[handoff].first) {
            const auto [rendered, visible] = handoffs[handoff++];
            const auto active = ReadFrame(scene, true);
            Require(visible ? pump.streams.contains(active.video) && active.command && active.overlay : !active.video,
                    "SurfaceControl visibility after releasing " + std::to_string(rendered) + " frames");
            if (visible && rendered < 19) {
                Require(active.alpha > 0.49f && active.alpha < 0.51f, "Transaction alpha reaches the video draw");
            }
        }
    }
    Require(!rebind || drew_rebind, "Checked the TextureView handoff before flush");
    Require(!control || handoff == handoffs.size(), "Checked each SurfaceControl handoff before flush");
    const auto frame = ReadFrame(scene, texture);
    Require(frame.video && pump.streams.contains(frame.video) && frame.command && frame.overlay && frame.complete,
        "Active video layer and later UI overlay at EOS: " + State());
    if (texture && !control) Require(frame.alpha < 0.85f, "TextureView alpha reaches the video draw");
    Require(pump.configured == 2 && pump.closed == 1 && pump.eos == 1 && pump.decoded >= 186 + extra &&
        pump.rendered == 184 + extra && pump.discarded == 2, "Decoded, discarded and rendered negotiated video buffers");

    const double stop_time_ms = 3420.0 + (last_frame - 205) * 1000.0 / 60;
    for (const auto action : {WA_ACTION_DOWN, WA_ACTION_UP}) {
        const wa_input_event_t tap{.kind = WA_INPUT_MOTION, .action = action,
            .event_time_ms = stop_time_ms + (action == WA_ACTION_UP ? 1 : 0), .x = 90, .y = 348};
        Require(wa_input_push(wa_sf_input(scene), &tap) == WA_SF_OK, "Tap stop video");
    }
    for (int64_t frame = last_frame + 1; frame <= last_frame + 6; ++frame) {
        Check(wa_system_app_tick(frame * 16'666'667), "Stop video");
        pump.Read();
    }
    const auto stopped = ReadFrame(scene, texture);
    Require(pump.closed == 2 && pump.streams.empty() && stopped.stopped && !stopped.video,
            "Stop/release clears the video layer: " + State());
    std::cout << activity << " " << path << ": " << pump.decoded << " decoded, "
              << pump.rendered << " rendered, " << pump.discarded << " discarded\n";
}

void RunAsyncError(char** assets, const char* path) {
    Foreground foreground(assets[0], assets[1], assets[2]);
    Check(foreground.Boot(path, "com.wasmandroid.video.MediaActivity$AsyncError"), "Boot async error test");
    auto* scene = wa_system_app_sf_ctx();
    Pump pump{scene, WA_CODEC_H264, WA_CODEC_MANAGED_OUTPUT, true};
    for (int64_t frame = 1; frame <= 16; ++frame) {
        Check(wa_system_app_tick(frame * 16'666'667), "Dispatch decoder error");
        pump.Read();
    }
    const auto frame = ReadFrame(scene, true);
    Require(frame.error_handled && !frame.video && pump.configured == 1 && pump.closed == 1 &&
        pump.streams.empty(), "One async CodecException callback releases the failed stream: " + State());
}

void RunTimedRelease(char** assets, const char* path) {
    Foreground foreground(assets[0], assets[1], assets[2]);
    Check(foreground.Boot(path, "com.wasmandroid.video.MediaActivity"), "Boot timed codec release test");
    Check(wa::system::RunForegroundVmProbe([](wa::interp::Vm& vm) {
        using namespace std::chrono;
        using wa::system::MediaCodecs;
        auto* scene = wa_system_app_sf_ctx();
        auto* env = vm.JniEnv();
        auto* media = MediaCodecs::Find(env);
        const auto* avc = wa::system::FindVideoDecoder("video/avc", true);
        const auto handle = media->Create(*avc);
        auto& codec = *media->Get(handle);
        wa::interp::ScopedHandleScope roots(vm);
        auto* texture = roots.Hold(vm.NewObject("Landroid/graphics/SurfaceTexture;", "(I)V",
                                               std::array{wa::interp::Value::Int(0)}));
        auto* surface = roots.Hold(vm.NewObject("Landroid/view/Surface;", "(Landroid/graphics/SurfaceTexture;)V",
                                               std::array{wa::interp::Value::Ref(texture)}));
        auto& jni = wa::interp::JniBridge::From(env);
        const auto local = jni.Local(surface);
        auto peer = wa::system::CodecSurface::FromJava(env, local);
        jni.DeleteLocal(local);
        Check(media->Configure(codec, {.mime = avc->mime, .width = 320, .height = 180}, std::move(peer)),
              "Configure timed codec");
        Check(media->Start(codec), "Start timed codec");
        const auto input = media->DequeueInput(codec);
        Require(input >= 0, "Lease one input for the timed release");
        Check(media->QueueInput(codec, input, {1}, 0, MediaCodecs::KeyFrame), "Submit timed codec input");

        auto& ring = *wa_sf_codec_requests(scene);
        const auto next = ring.header.write_index;
        const auto stream = ring.entries[(next - 1) % WA_CODEC_REQUEST_CAPACITY].decoder_id;
        ring.header.read_index = next;
        const wa_codec_event_t event{stream, WA_CODEC_DECODED, 320, 180, 0, 1};
        Check(wa_codec_push_event(scene, &event), "Deliver timed codec output");
        MediaCodecs::BufferInfo info;
        Require(media->DequeueOutput(codec, info) == MediaCodecs::FormatChanged, "Deliver timed codec format");
        const auto slot = media->DequeueOutput(codec, info);
        Require(slot >= 0, "Lease the timed codec output");

        for (uint32_t i = 0; i < WA_CODEC_REQUEST_CAPACITY; ++i)
            Check(wa_codec_control(scene, stream, WA_CODEC_FLUSH), "Fill codec request ring");
        const auto due = steady_clock::now() + milliseconds(500);
        Check(media->ReleaseOutput(codec, slot, true, duration_cast<nanoseconds>(due.time_since_epoch()).count()),
              "Release timed output while the request ring is full");
        std::this_thread::sleep_until(due);
        const auto release = ring.header.write_index;
        ring.header.read_index = release;
        media->Pump();
        const auto& request = ring.entries[release % WA_CODEC_REQUEST_CAPACITY];
        Require(ring.header.write_index == release + 1 && request.action == WA_CODEC_RELEASE_OUTPUT &&
                    request.timestamp_us == 0,
                "Overdue queued frame should be ready to present immediately. Delay in microseconds was " +
                    std::to_string(request.timestamp_us));
        media->Delete(handle);
    }), "Check a timed release after codec backpressure");
}

} // namespace

int main(int argc, char** argv) try {
    Require(argc == 6, "Expected upstream/fallback DEX, framework resources, and ARM64/ARMv7 APKs");
    RunPlaybackClock();
    RunPlaybackGc();
    RunTimedRelease(argv + 1, argv[4]);
    Run(argv + 1, argv[4], "", WA_CODEC_H264, 0, true);
    Run(argv + 1, argv[4], "$JavaHevc", WA_CODEC_HEVC, WA_CODEC_HVCC, true);
    Run(argv + 1, argv[4], "$AsyncAvc", WA_CODEC_H264, 0, true);
    Run(argv + 1, argv[4], "$AsyncHevc", WA_CODEC_HEVC, WA_CODEC_HVCC, true);
    Run(argv + 1, argv[4], "$Rebind", WA_CODEC_H264, 0, true);
    Run(argv + 1, argv[4], "$SurfaceControlHandoff", WA_CODEC_H264, 0, true);
    RunAsyncError(argv + 1, argv[4]);
    for (const auto* apk : {argv[4], argv[5]}) {
        Run(argv + 1, apk, "$NdkAvc", WA_CODEC_H264, WA_CODEC_AVCC, false);
        Run(argv + 1, apk, "$NdkHevc", WA_CODEC_HEVC, WA_CODEC_PARAMETER_SETS, false);
    }
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
