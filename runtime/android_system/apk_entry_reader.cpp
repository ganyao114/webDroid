#include "apk_entry_reader.h"
#include "../softmmu_opfs/boot_profile.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <limits>
#include <new>
#include <optional>
#include <tuple>
#include <unistd.h>
#include <vector>
#include <zlib.h>
#ifdef __EMSCRIPTEN__
#include <emscripten/heap.h>
#endif

#ifdef __EMSCRIPTEN__
#include <emscripten.h>

EM_JS_DEPS(wa_native_apk_backing, "$FS");
EM_JS(bool, HasNativeApkBacking, (int fd), {
    return FS.getStream(fd)?.node?.waNativeApk === true;
});
EM_JS(int, ReadNativeApkBacking, (void* output, size_t length, double offset), {
    const backing = Module['waDbtApkAccess'];
    if (!backing) return -1;
    try {
        const start = output >>> 0;
        return backing.read(HEAPU8.subarray(start, start + length), { at: offset });
    } catch {
        return 0;
    }
});

EM_JS_DEPS(wa_apk_inflate_cache, "$UTF8ToString");
EM_JS(int, OpenApkInflateCache, (const char* name, uint32_t crc, double size,
                                 double offset, double compressed_size), {
    try {
        return Module['waApkInflateCache']?.open(UTF8ToString(name >>> 0), crc >>> 0, size,
                                                offset, compressed_size) ?? 0;
    } catch {
        return 0;
    }
});
EM_JS(bool, ReadApkInflateCache, (int entry, void* output, size_t length, double offset), {
    try {
        const start = output >>> 0;
        return Module['waApkInflateCache']?.read(entry, HEAPU8.subarray(start, start + (length >>> 0)), offset)
            === true;
    } catch {
        return false;
    }
});
#endif

namespace wa::system {
namespace {

bool HasLargeHeap() {
#ifdef __EMSCRIPTEN__
    return emscripten_get_heap_size() > 256 * 1024 * 1024;
#else
    return true;
#endif
}

bool HasInflateHeadroom() {
#ifdef __EMSCRIPTEN__
    // The activity and its native mappings share a fixed linear heap. Limit
    // optional cache growth while there is still room for their allocations.
    constexpr size_t reserve = 96 * 1024 * 1024;
    const auto capacity = emscripten_get_heap_size();
    const auto end = reinterpret_cast<uintptr_t>(sbrk(0));
    return end < capacity && capacity - end >= reserve;
#else
    return true;
#endif
}

} // namespace

struct ApkEntryCache::Buffers {
    std::array<uint8_t, kWindowBytes> input, chunk;
    uint64_t input_entry = 0, input_start = 0, chunk_entry = 0, chunk_start = 0;
    size_t input_size = 0, chunk_size = 0;
};

ApkEntryCache::ApkEntryCache() : large_(HasLargeHeap()), inflated_(large_ ? 768 : 64) {}
ApkEntryCache::~ApkEntryCache() = default;

std::span<ApkEntryCache::Window> ApkEntryCache::Candidates(Contents contents, uint64_t entry,
                                                         uint64_t offset) {
    if (contents == Contents::Compressed) return compressed_;
    // Eight ways per set, with up to 4 MiB on the standard heap and 48 MiB on the large heap.
    constexpr size_t ways = 8;
    const auto key = (entry * 0x9e3779b97f4a7c15ull) ^
                     (offset / kWindowBytes * 0xbf58476d1ce4e5b9ull);
    const auto set = ((key >> 32) * (inflated_.size() / ways)) >> 32;
    return std::span(inflated_).subspan(set * ways, ways);
}

std::span<const uint8_t> ApkEntryCache::Get(Contents contents, uint64_t entry, uint64_t offset) {
    for (auto& window : Candidates(contents, entry, offset)) {
        if (window.data && window.entry == entry && window.offset == offset) {
            window.used = ++sequence_;
            window.speculative = false;
            return {window.data.get(), window.size};
        }
    }
    return {};
}

void ApkEntryCache::Put(Contents contents, uint64_t entry, uint64_t offset,
                        std::span<const uint8_t> bytes, bool speculative) {
    if (bytes.size() > kWindowBytes) return;
    const auto windows = Candidates(contents, entry, offset);
    auto match = std::ranges::find_if(windows, [&](const Window& window) {
        return window.data && window.entry == entry && window.offset == offset;
    });
    if (match != windows.end()) {
        if (!speculative || (large_ && match->speculative)) {
            match->used = ++sequence_;
            match->speculative = speculative;
        }
        return;
    }
    const bool keep_recent = large_ && contents == Contents::Inflated;
    constexpr uint64_t speculative_penalty = 128;
    const auto age = [&](const Window& candidate) {
        const auto penalty = keep_recent && candidate.speculative
            ? std::min(candidate.used, speculative_penalty) : 0;
        return candidate.used - penalty;
    };
    auto victim = std::ranges::min_element(windows, {}, [&](const Window& candidate) {
        return std::tuple{bool(candidate.data), !keep_recent && !candidate.speculative, age(candidate)};
    });
    if (!victim->data && keep_recent && !HasInflateHeadroom()) {
        victim = std::ranges::min_element(windows, {}, [&](const Window& candidate) {
            return std::pair{!candidate.data, age(candidate)};
        });
        if (!victim->data) return;
    }
    auto& window = *victim;
    if (speculative && !window.speculative &&
        (!keep_recent || sequence_ - window.used < speculative_penalty)) return;
    if (!window.data) window.data.reset(new (std::nothrow) uint8_t[kWindowBytes]);
    if (!window.data) return;
    std::memcpy(window.data.get(), bytes.data(), bytes.size());
    window.entry = entry;
    window.offset = offset;
    window.size = bytes.size();
    window.used = ++sequence_;
    window.speculative = speculative;
}

struct ApkEntryReader::Deflate {
    static constexpr size_t kChunkSize = ApkEntryCache::kWindowBytes;
    static constexpr size_t kCheckpointInterval = 128 * 1024;

    Deflate(uint64_t size, size_t max_checkpoints)
        : checkpoint_interval(kChunkSize * std::max<uint64_t>(
              kCheckpointInterval / kChunkSize, size / kChunkSize / max_checkpoints + 1)) {}

    struct Cursor {
        z_stream stream{};
        uint64_t input_end = 0;
        uint64_t position = 0;
        bool ended = false;

        ~Cursor() {
            if (stream.state) inflateEnd(&stream);
        }

        void DetachInput() {
            // Refill from the next compressed byte when resuming with shared staging.
            input_end -= stream.avail_in;
            stream.next_in = nullptr;
            stream.avail_in = 0;
        }

        std::unique_ptr<Cursor> Copy() {
            auto copy = std::make_unique<Cursor>();
            if (inflateCopy(&copy->stream, &stream) != Z_OK) throw std::bad_alloc();
            copy->input_end = input_end;
            copy->position = position;
            copy->ended = ended;
            copy->DetachInput();
            copy->stream.next_out = nullptr;
            copy->stream.avail_out = 0;
            return copy;
        }
    };

    bool Seek(ApkEntryReader& source, ApkEntryCache::Buffers& buffers, uint64_t offset) {
        if (buffers.chunk_entry == source.cache_id_ && offset >= buffers.chunk_start &&
            offset - buffers.chunk_start < buffers.chunk_size) return true;
        const BootProfile::Scope phase(BootProfile::ApkEntryInflate);
        const auto upper = std::ranges::upper_bound(checkpoints, offset, {}, [](const auto& item) {
            return item->position;
        });
        auto* checkpoint = upper == checkpoints.begin() ? nullptr : std::prev(upper)->get();
        if (checkpoint && (!cursor || cursor->position > offset || checkpoint->position > cursor->position))
            cursor = checkpoint->Copy();
        if (!cursor || cursor->position > offset) {
            cursor = std::make_unique<Cursor>();
            const auto status = inflateInit2(&cursor->stream, -MAX_WBITS);
            if (status == Z_MEM_ERROR) throw std::bad_alloc();
            if (status != Z_OK) return false;
        }
        buffers.chunk_entry = source.cache_id_;
        const bool large = source.cache_ && source.cache_->large_;
        while (cursor->position <= offset) {
            buffers.chunk_start = cursor->position;
            buffers.chunk_size = 0;
            const auto count = std::min<uint64_t>(buffers.chunk.size(), source.Size() - cursor->position);
            const auto fresh = cursor->position >= source.crc_position_;
            if (!Fill(source, buffers, count)) return false;
            buffers.chunk_size = count;
            // ELF relocation and code reads revisit the first traversal of
            // each stream. Admit a wider range on fresh inflation and keep
            // replayed windows near the seek target.
            const size_t lookbehind = large ? (fresh ? 128 : 8) : 2;
            if (source.cache_ && cursor->position <= offset &&
                offset - cursor->position < lookbehind * kChunkSize) {
                source.cache_->Put(ApkEntryCache::Contents::Inflated, source.cache_id_,
                                   buffers.chunk_start, std::span(buffers.chunk).first(count), true);
            }
        }
        cursor->DetachInput();
        return true;
    }

    bool Inflate(ApkEntryReader& source, ApkEntryCache::Buffers& buffers, uint8_t* output, size_t size) {
        auto& z = cursor->stream;
        z.next_out = output;
        z.avail_out = static_cast<uInt>(size);
        while (z.avail_out && !cursor->ended) {
            if (!z.avail_in && cursor->input_end < source.entry_.compressed_length) {
                const auto start = cursor->input_end - cursor->input_end % buffers.input.size();
                const auto count = std::min<uint64_t>(buffers.input.size(),
                    source.entry_.compressed_length - start);
                const auto skip = cursor->input_end - start;
                if (buffers.input_entry != source.cache_id_ || buffers.input_start != start ||
                    buffers.input_size != count) {
                    buffers.input_size = 0;
                    if (!source.ReadCompressed(buffers.input.data(), count, start)) return false;
                    buffers.input_entry = source.cache_id_;
                    buffers.input_start = start;
                    buffers.input_size = count;
                }
                cursor->input_end = start + count;
                z.next_in = buffers.input.data() + skip;
                z.avail_in = static_cast<uInt>(count - skip);
            }
            const auto status = inflate(&z, Z_NO_FLUSH);
            if (status == Z_STREAM_END) cursor->ended = true;
            else if (status != Z_OK) return false;
        }
        return true;
    }

    bool Fill(ApkEntryReader& source, ApkEntryCache::Buffers& buffers, size_t count) {
        if (cursor->ended || !count) return false;
        if (!Inflate(source, buffers, buffers.chunk.data(), count) || cursor->stream.avail_out) return false;
        cursor->position += count;
        // Checkpoints all lie inside the contiguous prefix already checksummed.
        // Replay covers the same immutable bytes, so add only the new suffix.
        const auto fresh = cursor->position > source.crc_position_ ? cursor->position - source.crc_position_ : 0;
        if (fresh) {
            source.crc_ = crc32(source.crc_, buffers.chunk.data() + count - fresh, static_cast<uInt>(fresh));
            source.crc_position_ = cursor->position;
        }
        if (auto* profile = BootProfile::active) {
            profile->inflated_bytes += count;
            profile->replayed_inflated_bytes += count - fresh;
            if (profile->collect_hotspots) profile->inflated_entries[source.name_] += count;
        }
        if (cursor->position == source.Size()) {
            uint8_t extra;
            if (!cursor->ended && (!Inflate(source, buffers, &extra, 1) || !cursor->stream.avail_out))
                return false;
            return cursor->ended && source.crc_ == source.entry_.crc32 &&
                cursor->input_end - cursor->stream.avail_in == source.entry_.compressed_length;
        }
        if (cursor->ended) return false;
        if (cursor->position % checkpoint_interval == 0 &&
                (checkpoints.empty() || cursor->position > checkpoints.back()->position)) {
            auto* cache = source.cache_;
            if ((!cache || cache->ReserveCheckpoint()) && cursor->position % checkpoint_interval == 0) {
                try {
                    checkpoints.push_back(cursor->Copy());
                    if (cache) ++cache->checkpoints_;
                } catch (const std::bad_alloc&) {
                    // A snapshot is optional. Keep the live cursor usable.
                }
            }
        }
        return true;
    }

    size_t CoarsenCheckpoints() {
        checkpoint_interval *= 2;
        return std::erase_if(checkpoints, [&](const auto& saved) {
            return saved->position % checkpoint_interval != 0;
        });
    }

    uint64_t checkpoint_interval;
    std::unique_ptr<ApkEntryCache::Buffers> buffers;
    std::unique_ptr<Cursor> cursor;
    std::vector<std::unique_ptr<Cursor>> checkpoints;
    std::optional<std::list<ApkEntryReader*>::iterator> lru;
};

void ApkEntryCache::UseInflater(ApkEntryReader& reader) {
    auto& lru = reader.deflate_->lru;
    if (lru) {
        inflaters_.splice(inflaters_.begin(), inflaters_, *lru);
    } else {
        inflaters_.push_front(&reader);
        lru = inflaters_.begin();
        // All archive readers share one staging buffer. Each live cursor still
        // owns its zlib dictionary.
        if (inflaters_.size() > (large_ ? 160 : 12) ||
            (large_ && inflaters_.size() > 64 && !HasInflateHeadroom()))
            inflaters_.back()->ReleaseInflateState();
    }
}

void ApkEntryCache::RemoveInflater(ApkEntryReader& reader) noexcept {
    const auto& state = *reader.deflate_;
    if (!state.lru) return;
    checkpoints_ -= state.checkpoints.size();
    inflaters_.erase(*state.lru);
}

bool ApkEntryCache::ReserveCheckpoint() {
    // Each zlib snapshot uses about 40 KiB. Thin older checkpoint sets under
    // pressure so their next seek can still start well inside the stream.
    const size_t limit = large_ ? 1792 : 128;
    if (checkpoints_ < limit && (checkpoints_ < 1024 || HasInflateHeadroom())) return true;
    for (auto it = inflaters_.rbegin(); it != inflaters_.rend(); ++it) {
        auto& state = *(*it)->deflate_;
        if (state.checkpoints.size() < 2) continue;
        const auto removed = state.CoarsenCheckpoints();
        checkpoints_ -= removed;
        if (removed) return true;
    }
    return false;
}

void ApkEntryCache::TrimInflaters() noexcept {
    std::lock_guard lock(mutex_);
    while (!inflaters_.empty()) inflaters_.back()->ReleaseInflateState();
    buffers_.reset();
    // Keep the windows the loader actually used when releasing boot state.
    if (large_) {
        for (auto& window : inflated_)
            if (window.speculative) window = {};
    }
}

ApkEntryReader::ApkEntryReader(int fd, const ApkZipEntry& entry,
                               std::span<const uint8_t> apk, ApkEntryCache* cache, std::string_view name)
    : fd_(fd), entry_(entry), apk_(apk), cache_(cache), cache_id_(cache ? [&] {
          std::lock_guard lock(cache->mutex_);
          return ++cache->next_entry_;
      }() : 0),
#ifdef __EMSCRIPTEN__
      worker_readable_(fd >= 0 && apk.empty() && HasNativeApkBacking(fd)),
#else
      worker_readable_(false),
#endif
      name_(name) {}

ApkEntryReader::~ApkEntryReader() { ReleaseInflateState(); }

void ApkEntryReader::ReleaseInflateState() noexcept {
    if (deflate_ && cache_) cache_->RemoveInflater(*this);
    deflate_.reset();
}

bool ApkEntryReader::ReadCompressed(void* output, size_t count, uint64_t offset) const {
    if (entry_.offset < 0 || offset > entry_.compressed_length ||
        count > entry_.compressed_length - offset || offset > UINT64_MAX - uint64_t(entry_.offset))
        return false;
    const BootProfile::Scope phase(BootProfile::ApkEntryRead);
    const bool cache_input = cache_ && entry_.method == ApkZipEntry::Deflated && apk_.empty();
    if (cache_input) {
        const auto cached = cache_->Get(ApkEntryCache::Contents::Compressed, cache_id_, offset);
        if (cached.size() == count) {
            std::memcpy(output, cached.data(), count);
            return true;
        }
    }
    if (auto* profile = BootProfile::active) {
        ++profile->entry_read_calls;
        profile->entry_read_bytes += count;
    }
    const auto position = static_cast<uint64_t>(entry_.offset) + offset;
    if (!apk_.empty()) {
        if (position > apk_.size() || count > apk_.size() - position) return false;
        std::memcpy(output, apk_.data() + position, count);
        return true;
    }
    const auto max_file_offset = uint64_t(std::numeric_limits<off_t>::max());
    if (position > max_file_offset || count > max_file_offset - position) return false;
    size_t done = 0;
#ifdef __EMSCRIPTEN__
    if (worker_readable_) {
        while (done < count) {
            const auto got = ReadNativeApkBacking(static_cast<uint8_t*>(output) + done, count - done,
                                                 static_cast<double>(position + done));
            if (got < 0) break; // Foreground uses its existing mounted source and metrics.
            if (!got) return false;
            done += static_cast<size_t>(got);
        }
    }
#endif
    while (done < count) {
        const auto got = pread(fd_, static_cast<uint8_t*>(output) + done, count - done,
                               static_cast<off_t>(position + done));
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) return false;
        done += got;
    }
    if (cache_input) cache_->Put(ApkEntryCache::Contents::Compressed, cache_id_, offset,
        {static_cast<const uint8_t*>(output), count});
    return true;
}

int64_t ApkEntryReader::Read(void* output, size_t count, uint64_t offset) {
    if (offset > Size() || count > Size() - offset) return WA_ERR_FAULT;
    if (!count) return 0;
    if (entry_.method == ApkZipEntry::Stored) {
        return ReadCompressed(output, count, offset) ? static_cast<int64_t>(count) : WA_ERR_FAULT;
    }
    if (entry_.method != ApkZipEntry::Deflated) return WA_ERR_NOTSUP;
#ifdef __EMSCRIPTEN__
    if (worker_readable_ && wa_kern_is_ui_thread()) {
        if (opfs_entry_ < 0) {
            opfs_entry_ = name_.ends_with(".so")
                ? OpenApkInflateCache(name_.c_str(), entry_.crc32, static_cast<double>(Size()),
                                      static_cast<double>(entry_.offset), static_cast<double>(entry_.compressed_length))
                : 0;
        }
        if (opfs_entry_ > 0) {
            const BootProfile::Scope phase(BootProfile::ApkEntryRead);
            if (ReadApkInflateCache(opfs_entry_, output, count, static_cast<double>(offset))) return count;
            opfs_entry_ = 0;
        }
    }
#endif
    std::unique_lock<wa::FutexMutex> cache_lock;
    if (cache_) cache_lock = std::unique_lock(cache_->mutex_);
    try {
        if (cache_ && deflate_) cache_->UseInflater(*this);
        for (size_t done = 0; done < count;) {
            const auto base = offset - offset % Deflate::kChunkSize;
            auto chunk = cache_ ? cache_->Get(ApkEntryCache::Contents::Inflated, cache_id_, base) :
                std::span<const uint8_t>{};
            if (chunk.empty()) {
                if (!deflate_) {
                    deflate_ = std::make_unique<Deflate>(Size(), cache_ ? cache_->CheckpointsPerEntry() : 128);
                    if (cache_) cache_->UseInflater(*this);
                }
                auto& buffers = cache_ ? cache_->buffers_ : deflate_->buffers;
                if (!buffers) buffers = std::make_unique_for_overwrite<ApkEntryCache::Buffers>();
                if (!deflate_->Seek(*this, *buffers, offset)) {
                    ReleaseInflateState();
                    return WA_ERR_FAULT;
                }
                chunk = std::span(buffers->chunk).first(buffers->chunk_size);
                if (cache_) cache_->Put(ApkEntryCache::Contents::Inflated, cache_id_, base, chunk);
            }
            const size_t start = offset - base;
            const size_t size = std::min(count - done, chunk.size() - start);
            std::memcpy(static_cast<uint8_t*>(output) + done, chunk.data() + start, size);
            offset += size;
            done += size;
        }
        return count;
    } catch (const std::bad_alloc&) {
        ReleaseInflateState();
        return WA_ERR_NOMEM;
    }
}

dbt::ElfFile ApkEntryReader::Elf() {
    return {Size(), [](void* file, uint32_t, void* output, size_t count, uint64_t offset) {
        return static_cast<ApkEntryReader*>(file)->Read(output, count, offset);
    }, this, 0, entry_.method == ApkZipEntry::Deflated};
}

} // namespace wa::system
