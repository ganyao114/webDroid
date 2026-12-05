#include "guest_audio.h"
#include "kernel_internal.h"

#include "../hal_browser/audio_ring.h"

#include <array>
#include <bit>
#include <cmath>
#include <new>
#include <vector>

#ifdef __EMSCRIPTEN__
#include <emscripten/emscripten.h>
#endif

namespace wa::audio {
namespace {

constexpr uint32_t kCapacity = 32768;
constexpr uint32_t kBatchFrames = 256;
static_assert(std::endian::native == std::endian::little);

struct RingStorage {
    wa_audio_ring_header_t header{WA_AUDIO_RING_MAGIC, kCapacity, WA_AUDIO_CHANNELS, WA_AUDIO_SAMPLE_RATE};
    std::array<float, kCapacity * WA_AUDIO_CHANNELS> pcm{};
};
static_assert(offsetof(RingStorage, pcm) == sizeof(wa_audio_ring_header_t));

struct Signal {
    Metrics metrics;
    float previous = 0;

    void Include(const float* pcm, uint32_t frames) {
        for (uint32_t i = 0; i < frames; ++i) {
            const float left = pcm[2 * i], right = pcm[2 * i + 1];
            metrics.nonzero_frames += left != 0 || right != 0;
            metrics.square_sum += double(left) * left + double(right) * right;
            metrics.peak = std::max({metrics.peak, std::abs(left), std::abs(right)});
            const auto sample = std::abs(left) >= std::abs(right) ? left : right;
            if (previous <= 0 && sample > 0) {
                const auto frame = metrics.frames + i;
                if (metrics.rising_edges++ == 0) metrics.first_edge = frame;
                metrics.last_edge = frame;
            }
            previous = sample;
        }
        metrics.frames += frames;
    }
};

#if defined(__EMSCRIPTEN__)
wa::FutexMutex output_mutex;
std::unique_ptr<RingStorage> output;
std::array<Signal, 2> signals;
uint64_t output_read = 0;
#else
thread_local wa::FutexMutex output_mutex;
thread_local std::unique_ptr<RingStorage> output;
thread_local std::array<Signal, 2> signals;
thread_local uint64_t output_read = 0;
#endif

wa_audio_ring_header* OutputLocked() {
    if (!output) output.reset(new (std::nothrow) RingStorage);
    return output ? &output->header : nullptr;
}

uint64_t ReadPosition(wa_audio_ring_header& ring) {
    const auto read = Cursor(ring.read_pos).load(std::memory_order_acquire);
    output_read += read - static_cast<uint32_t>(output_read);
    return output_read;
}

thread_local std::vector<std::weak_ptr<WorkerPump>> worker_pumps;

float ReadSample(const uint8_t* bytes, Encoding encoding) {
    switch (encoding) {
    case Encoding::U8: return (int(*bytes) - 128) / 128.f;
    case Encoding::S16: {
        int16_t sample;
        std::memcpy(&sample, bytes, sizeof(sample));
        return sample / 32768.f;
    }
    case Encoding::Float: {
        float sample;
        std::memcpy(&sample, bytes, sizeof(sample));
        return std::isfinite(sample) ? std::clamp(sample, -1.f, 1.f) : 0.f;
    }
    }
    return 0;
}

} // namespace

wa_audio_ring_header* Ring() {
    std::lock_guard lock(output_mutex);
    return OutputLocked();
}

Metrics ReadMetrics(Backend backend) {
    std::lock_guard lock(output_mutex);
    return signals[static_cast<size_t>(backend)].metrics;
}

void ResetMetrics() {
    std::lock_guard lock(output_mutex);
    signals = {};
}

void RegisterWorkerPump(const std::shared_ptr<WorkerPump>& pump) { worker_pumps.emplace_back(pump); }

void PumpWorkers(bool track_playing) {
    for (size_t i = 0; i < worker_pumps.size(); ++i) {
        if (const auto pump = worker_pumps[i].lock()) {
            for (unsigned slice = 0; slice < 64 && (*pump)(track_playing); ++slice) {}
        }
    }
    std::erase_if(worker_pumps, [](const auto& pump) { return pump.expired(); });
}

uint32_t SampleBytes(Encoding encoding) {
    switch (encoding) {
    case Encoding::U8: return 1;
    case Encoding::S16: return 2;
    case Encoding::Float: return 4;
    }
    return 0;
}

bool SupportsPcm(uint32_t rate, uint32_t channels, Encoding encoding) {
    return rate >= 4000 && rate <= 192000 && (channels == 1 || channels == 2) && SampleBytes(encoding);
}

uint32_t MinimumBufferFrames(uint32_t rate) {
    constexpr uint32_t kMinimumBufferMs = 120;
    return (rate * kMinimumBufferMs + 999) / 1000;
}

bool IsAudioPlaybackThread(std::string_view name) {
    return name.starts_with("AOutle2") || name.starts_with("AudioTrack") || name == "audio_queue_worker";
}

bool IsPlaybackThread(std::string_view name) {
    return IsAudioPlaybackThread(name) || name.starts_with("VOutle2") || name.starts_with("MediaCodec");
}

PcmStream::PcmStream(Backend backend, uint32_t rate, uint32_t channels, Encoding encoding)
    : backend_(backend), encoding_(encoding), rate_(rate), channels_(channels) {}

uint32_t PcmStream::Write(std::span<const uint8_t> pcm) {
    std::lock_guard lock(output_mutex);
    if (!SupportsPcm(rate_, channels_, encoding_) || pcm.empty()) return 0;
    auto* storage = OutputLocked();
    if (!storage) return 0;
    const auto read = ReadPosition(*storage);
    UpdatePosition(read);
    const auto sample_bytes = SampleBytes(encoding_);
    const auto frame_bytes = FrameBytes();
    auto& ring = *storage;
    auto& signal = signals[static_cast<size_t>(backend_)];
    std::array<float, kBatchFrames * WA_AUDIO_CHANNELS> batch;
    const size_t frames = pcm.size() / frame_bytes;
    uint32_t accepted = 0;
    const auto cursor = Cursor(ring.write_pos).load(std::memory_order_relaxed);
    const auto begin = read + (cursor - static_cast<uint32_t>(read));
    // Adjacent writes at the same rate share a range. Other tracks can submit
    // to the same ring without contributing to this track's playback head.
    if (queued_.empty() || queued_.back().end != begin || queued_.back().rate != rate_) {
        queued_.push_back({begin, begin, written_, rate_});
    }
    auto& queued = queued_.back();
    while (accepted < frames) {
        const auto write = Cursor(ring.write_pos).load(std::memory_order_relaxed);
        const auto available = std::min(kBatchFrames, RingWritable(ring, write));
        uint32_t filled = 0;
        for (; accepted < frames; ++accepted) {
            const auto total = phase_ + WA_AUDIO_SAMPLE_RATE;
            const auto emit = total / rate_;
            if (emit > available - filled) break;
            const auto* frame = pcm.data() + size_t(accepted) * frame_bytes;
            const float left = ReadSample(frame, encoding_);
            const float right = channels_ == 1 ? left : ReadSample(frame + sample_bytes, encoding_);
            if (written_ == 0 && accepted == 0) {
                previous_left_ = left;
                previous_right_ = right;
            }
            // Carry the previous input frame and the fractional phase across guest writes.
            for (uint32_t i = 0; i < emit; ++i) {
                const auto mix = float((i + 1) * rate_ - phase_) / WA_AUDIO_SAMPLE_RATE;
                batch[2 * filled] = std::lerp(previous_left_, left, mix) * left_gain_;
                batch[2 * filled + 1] = std::lerp(previous_right_, right, mix) * right_gain_;
                ++filled;
            }
            previous_left_ = left;
            previous_right_ = right;
            phase_ = total % rate_;
        }
        if (!filled) break;
        const auto submitted = WriteRing(ring, batch.data(), filled);
        signal.Include(batch.data(), submitted);
        queued.end += submitted;
    }
    written_ += accepted;
    queued.source_end = written_;
    if (queued.begin == queued.end) queued_.pop_back();
    return accepted;
}

void PcmStream::SetVolume(float left, float right) {
    std::lock_guard lock(output_mutex);
    left_gain_ = left;
    right_gain_ = right;
}

void PcmStream::SetRate(uint32_t rate) {
    std::lock_guard lock(output_mutex);
    phase_ = static_cast<uint32_t>(uint64_t(phase_) * rate / rate_);
    rate_ = rate;
}

void PcmStream::SetPlaying(bool playing) {
    std::lock_guard lock(output_mutex);
    if (output) UpdatePosition(ReadPosition(output->header));
    playing_ = playing;
}

void PcmStream::Reset() {
    std::lock_guard lock(output_mutex);
    queued_.clear();
    written_ = 0;
    consumed_units_ = 0;
    position_ = 0;
    phase_ = 0;
}

void PcmStream::UpdatePosition(uint64_t read) {
    if (!playing_) return;
    while (!queued_.empty()) {
        auto& head = queued_.front();
        if (read <= head.begin) break;
        const auto consumed = std::min(read, head.end);
        consumed_units_ += (consumed - head.begin) * head.rate;
        if (consumed < head.end) {
            head.begin = consumed;
            break;
        }
        consumed_units_ = head.source_end * WA_AUDIO_SAMPLE_RATE;
        queued_.pop_front();
    }
    position_ = std::clamp(consumed_units_ / WA_AUDIO_SAMPLE_RATE, position_, written_);
}

uint32_t PcmStream::Rate() const {
    std::lock_guard lock(output_mutex);
    return rate_;
}

uint64_t PcmStream::Written() const {
    std::lock_guard lock(output_mutex);
    return written_;
}

uint64_t PcmStream::Position() {
    std::lock_guard lock(output_mutex);
    if (output) UpdatePosition(ReadPosition(output->header));
    return position_;
}

} // namespace wa::audio

#ifdef __EMSCRIPTEN__
EMSCRIPTEN_KEEPALIVE
#endif
wa_audio_ring_header* wa_guest_audio_ring() { return wa::audio::Ring(); }
