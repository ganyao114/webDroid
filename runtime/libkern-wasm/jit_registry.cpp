#include "kernel_internal.h"
#include "wasmandroid/jit_registry.h"

#include <algorithm>
#include <cstdlib>
#include <limits>
#include <unordered_map>

namespace {

constexpr uint32_t kInitializing = ~WA_JIT_REGISTRY_MAGIC;
constexpr uint32_t kIndexed = uint32_t{1} << 31;
constexpr uint32_t kCompactPublishLock = uint32_t{1} << 30;
constexpr uint32_t kCompact = uint32_t{1} << 29;
constexpr uint64_t kMaxCapacity = uint64_t{INT32_MAX} + 1;

template <typename Word>
struct Bucket {
    using Index = Word;
    static constexpr auto kHighBit = Word{1} << (std::numeric_limits<Word>::digits - 1);
    static constexpr auto kIndexMask = (kHighBit >> 3) - 1;

    uint64_t key;
    uint64_t hash;
    uint64_t publication;
    Word reservation;
    Word link;
};

using Compact = Bucket<uint32_t>;
using Indexed = Bucket<uint64_t>;

static_assert(sizeof(wa_jit_registry_header_t) == 32);
static_assert(sizeof(wa_jit_slot_entry_t) == 32);
static_assert(sizeof(Compact) == sizeof(wa_jit_slot_entry_t));
static_assert(sizeof(Indexed) == 40);

template <typename B>
struct Table {
    using Index = typename B::Index;
    static constexpr auto kKey = B::kHighBit;
    static constexpr auto kKeyZero = kKey >> 1;
    static constexpr auto kHash = kKey >> 2;
    static constexpr auto kHashZero = kKey >> 3;
    static constexpr auto kReady = kKey >> 3;
    static constexpr auto kPublication = kKey >> 1;
    static constexpr auto kPublicationZero = sizeof(Index) == 4 ? Index{0} : kKey >> 2;

    wa_jit_registry_header_t& header;
    B* buckets;
    size_t size;

    B* at_slot(size_t slot) const {
        const auto link = wa::atomic(buckets[slot].link).load(std::memory_order_acquire);
        const auto index = link & B::kIndexMask;
        return index ? &buckets[index - 1] : nullptr;
    }

    Index linked_slot(Index index) const {
        auto link = wa::atomic(buckets[index].link);
        auto observed = link.load(std::memory_order_acquire);
        return observed & B::kIndexMask;
    }

    size_t home(uint64_t key) const { return wa::hash_address(key) % size; }

    size_t advance(size_t index) const { return index + 1 == size ? 0 : index + 1; }
};

Compact* compact_slots(wa_jit_registry_header_t& header) {
    return reinterpret_cast<Compact*>(&header + 1);
}

bool indexed(wa_jit_registry_header_t& header) {
    return wa::atomic(compact_slots(header)->link).load(std::memory_order_relaxed) & kIndexed;
}

constexpr size_t kIndexedPrefix = sizeof(wa_jit_registry_header_t) + sizeof(Compact);
constexpr size_t kIndexedBucketBytes = sizeof(Indexed) + sizeof(uint64_t);

size_t indexed_bucket_count(uint32_t capacity) {
    const uint64_t buckets = uint64_t{capacity} * 2;
    return buckets <= SIZE_MAX ? static_cast<size_t>(buckets) : 0;
}

wa_jit_registry_header_t* registry(const void* mem) {
    if (!mem || reinterpret_cast<uintptr_t>(mem) % alignof(Indexed)) {
        return nullptr;
    }
    auto* header = const_cast<wa_jit_registry_header_t*>(
        static_cast<const wa_jit_registry_header_t*>(mem));
    if (wa::atomic(header->magic).load(std::memory_order_acquire) != WA_JIT_REGISTRY_MAGIC ||
        header->version != WA_ABI_VERSION || !header->capacity || header->capacity > kMaxCapacity) {
        return nullptr;
    }
    return header;
}

template <typename Operation>
int32_t with_table(wa_jit_registry_header_t& header, Operation operation) {
    auto* slots = compact_slots(header);
    if (indexed(header)) {
        return operation(Table<Indexed>{header, reinterpret_cast<Indexed*>(slots + 1),
                                        indexed_bucket_count(header.capacity)});
    }
    return operation(Table<Compact>{header, slots, header.capacity});
}

int32_t initialize(void* mem, size_t bytes, bool want_index) {
    if (!mem || reinterpret_cast<uintptr_t>(mem) % alignof(Indexed) ||
        bytes < sizeof(wa_jit_registry_header_t) + sizeof(Compact)) {
        return WA_ERR_INVALID;
    }
    const size_t compact_capacity = (bytes - sizeof(wa_jit_registry_header_t)) / sizeof(Compact);
    const bool use_index = want_index || compact_capacity > Compact::kIndexMask;
    size_t capacity = compact_capacity;
    if (use_index) {
        if (bytes < kIndexedPrefix + 2 * kIndexedBucketBytes) {
            return WA_ERR_INVALID;
        }
        capacity = std::min<uint64_t>((bytes - kIndexedPrefix) / (2 * kIndexedBucketBytes),
                                      kMaxCapacity);
    }
    auto* header = static_cast<wa_jit_registry_header_t*>(mem);
    auto magic = wa::atomic(header->magic);
    uint32_t observed = 0;
    if (magic.compare_exchange_strong(observed, kInitializing, std::memory_order_acq_rel)) {
        header->version = WA_ABI_VERSION;
        header->capacity = static_cast<uint32_t>(capacity);
        header->next_slot = 0;
        header->next_chunk_id = 1;
        header->published_chunks = 0;
        header->idb_cache_hits = header->idb_cache_misses = 0;
        auto* slots = compact_slots(*header);
        if (use_index) {
            *slots = {};
            slots->link = kIndexed;
            auto* units = reinterpret_cast<Indexed*>(slots + 1);
            const size_t count = indexed_bucket_count(header->capacity);
            std::fill_n(units, count, Indexed{});
            std::fill_n(reinterpret_cast<uint64_t*>(units + count), count, uint64_t{0});
        } else {
            std::fill_n(slots, capacity, Compact{});
            slots->link = kCompact;
        }
        magic.store(WA_JIT_REGISTRY_MAGIC, std::memory_order_release);
        wa_futex_wake(&header->magic, UINT32_MAX);
        return WA_OK;
    }
    while (observed == kInitializing) {
        if (wa_kern_is_ui_thread()) {
            return WA_ERR_AGAIN;
        }
        wa_futex_wait(&header->magic, kInitializing, -1);
        observed = magic.load(std::memory_order_acquire);
    }
    return observed == WA_JIT_REGISTRY_MAGIC && header->version == WA_ABI_VERSION &&
                   header->capacity == capacity && indexed(*header) == use_index
               ? WA_OK
               : WA_ERR_INVALID;
}

// A nonzero value can be installed directly with one CAS. The tag arbitrates
// against zero, which is also a valid input. Any contender can complete the
// tag CAS, including when the thread that stored the nonzero value is paused.
template <typename Index>
Index choose(uint64_t& word, Index& state, Index chosen, Index zero, uint64_t proposed) {
    auto tag = wa::atomic(state);
    auto observed = tag.load(std::memory_order_acquire);
    if (!(observed & chosen) && proposed) {
        uint64_t empty = 0;
        wa::atomic(word).compare_exchange_strong(empty, proposed, std::memory_order_acq_rel);
    }
    while (!(observed & chosen)) {
        const auto desired = observed | chosen | (proposed ? 0 : zero);
        if (tag.compare_exchange_weak(observed, desired, std::memory_order_acq_rel)) {
            return desired;
        }
    }
    return observed;
}

template <typename Index>
uint64_t value(uint64_t& word, Index state, Index zero) {
    return state & zero ? 0 : wa::atomic(word).load(std::memory_order_relaxed);
}

// A bucket first proposes a dense slot, then claims its reverse link. If
// another bucket won that slot, the losing proposal can safely be replaced:
// reverse links are immutable. Any reserver can advance a claimed next_slot.
template <typename B>
int32_t assign_slot(Table<B> table, size_t bucket) {
    using I = typename B::Index;
    auto reservation = wa::atomic(table.buckets[bucket].reservation);
    auto next = wa::atomic(table.header.next_slot);
    const auto encoded = static_cast<I>(bucket + 1);
    for (;;) {
        auto observed = reservation.load(std::memory_order_acquire);
        if (const auto proposed = observed & B::kIndexMask) {
            auto slot = static_cast<uint32_t>(proposed - 1);
            auto link = wa::atomic(table.buckets[slot].link);
            auto target = link.load(std::memory_order_acquire);
            while (!(target & B::kIndexMask)) {
                if (link.compare_exchange_weak(target, target | encoded, std::memory_order_acq_rel)) {
                    target |= encoded;
                    break;
                }
            }
            if ((target & B::kIndexMask) == encoded) {
                next.compare_exchange_strong(slot, slot + 1, std::memory_order_acq_rel);
                return static_cast<int32_t>(proposed - 1);
            }
            reservation.compare_exchange_weak(observed, observed & ~B::kIndexMask,
                                              std::memory_order_acq_rel);
        } else {
            auto slot = next.load(std::memory_order_acquire);
            if (slot == table.header.capacity) {
                if (!(reservation.load(std::memory_order_acquire) & B::kIndexMask)) {
                    return WA_ERR_NOMEM;
                }
                continue;
            }
            if (table.linked_slot(slot)) {
                next.compare_exchange_strong(slot, slot + 1, std::memory_order_acq_rel);
                continue;
            }
            reservation.compare_exchange_weak(observed, observed | (static_cast<I>(slot) + 1),
                                              std::memory_order_acq_rel);
        }
    }
}

template <typename B>
int32_t reserve(Table<B> table, uint64_t key, uint64_t code_hash) {
    auto index = table.home(key);
    for (size_t i = 0; i < table.size; ++i, index = table.advance(index)) {
        auto& bucket = table.buckets[index];
        auto tag = wa::atomic(bucket.reservation).load(std::memory_order_acquire);
        if (!(tag & table.kKey)) {
            if (wa::atomic(table.header.next_slot).load(std::memory_order_acquire) ==
                table.header.capacity) {
                tag = wa::atomic(bucket.reservation).load(std::memory_order_acquire);
                if (!(tag & table.kKey)) {
                    return WA_ERR_NOMEM;
                }
            } else {
                tag = choose(bucket.key, bucket.reservation, table.kKey, table.kKeyZero, key);
            }
        }
        if (value(bucket.key, tag, table.kKeyZero) == key) {
            tag = choose(bucket.hash, bucket.reservation, table.kHash, table.kHashZero, code_hash);
            const auto slot = assign_slot(table, index);
            if (slot < 0) {
                return slot;
            }
            return value(bucket.hash, tag, table.kHashZero) == code_hash ? slot : WA_ERR_EXIST;
        }
    }
    return WA_ERR_NOMEM;
}

template <typename B>
int32_t lookup(Table<B> table, uint64_t key, wa_jit_slot_entry_t& out) {
    auto index = table.home(key);
    for (size_t i = 0; i < table.size; ++i, index = table.advance(index)) {
        auto& bucket = table.buckets[index];
        const auto tag = wa::atomic(bucket.reservation).load(std::memory_order_acquire);
        if (!(tag & table.kKey)) {
            break;
        }
        if (value(bucket.key, tag, table.kKeyZero) != key) {
            continue;
        }
        const auto slot = tag & B::kIndexMask;
        if (slot && table.at_slot(slot - 1) == &bucket) {
            const auto link = wa::atomic(bucket.link).load(std::memory_order_acquire);
            const bool ready = link & table.kReady;
            const uint64_t payload =
                ready ? value(bucket.publication, link, table.kPublicationZero) : 0;
            out = {key, value(bucket.hash, tag, table.kHashZero), static_cast<uint32_t>(payload >> 32),
                   static_cast<uint32_t>(payload), static_cast<uint32_t>(slot - 1),
                   ready ? WA_JIT_SLOT_READY : WA_JIT_SLOT_QUEUED};
            return out.table_slot;
        }
        break;
    }
    return WA_ERR_NOENT;
}

// A chunk witness starts with ordinal 0 (high word 1). Any publisher can
// finish the current accounting task. The task and the count share one CAS
// word, so a paused publisher cannot hold up another publisher of its chunk.
void account_chunk(Table<Indexed> table, uint64_t* chunks, uint32_t index) {
    auto accounting = wa::atomic(compact_slots(table.header)->key);
    auto witness = wa::atomic(chunks[index]);
    for (;;) {
        const auto ordinal = static_cast<uint32_t>(witness.load(std::memory_order_acquire) >> 32) - 1;
        auto current = accounting.load(std::memory_order_acquire);
        const auto count = static_cast<uint32_t>(current >> 32);
        if (ordinal && ordinal <= count) {
            auto published = wa::atomic(table.header.published_chunks);
            auto previous = published.load(std::memory_order_relaxed);
            while (previous < ordinal &&
                   !published.compare_exchange_weak(previous, ordinal, std::memory_order_release)) {}
            return;
        }

        const auto task = static_cast<uint32_t>(current);
        if (!task) {
            accounting.compare_exchange_weak(current, current | (uint64_t{index} + 1),
                                             std::memory_order_acq_rel);
            continue;
        }
        auto selected = wa::atomic(chunks[task - 1]);
        auto state = selected.load(std::memory_order_acquire);
        if (state >> 32 == 1) {
            const uint64_t numbered = (uint64_t{count + 2} << 32) | static_cast<uint32_t>(state);
            if (!selected.compare_exchange_strong(state, numbered, std::memory_order_acq_rel)) {
                continue;
            }
            state = numbered;
        }
        const auto selected_ordinal = static_cast<uint32_t>(state >> 32) - 1;
        const auto updated = uint64_t{std::max(count, selected_ordinal)} << 32;
        accounting.compare_exchange_weak(current, updated, std::memory_order_acq_rel);
    }
}

void count_chunk(Table<Indexed> table, uint32_t chunk_id) {
    auto* chunks = reinterpret_cast<uint64_t*>(table.buckets + table.size);
    const uint64_t key = (uint64_t{1} << 32) | chunk_id;
    const size_t count = std::min<uint64_t>(table.size, UINT32_MAX);
    for (size_t i = wa::hash_address(chunk_id) % count;; i = (i + 1 == count ? 0 : i + 1)) {
        uint64_t seen = 0;
        if (wa::atomic(chunks[i]).compare_exchange_strong(seen, key, std::memory_order_acq_rel) ||
            static_cast<uint32_t>(seen) == chunk_id) {
            account_chunk(table, chunks, static_cast<uint32_t>(i));
            return;
        }
    }
}

class CompactPublishGuard {
public:
    explicit CompactPublishGuard(uint32_t& word) : word_(word) {
        auto state = wa::atomic(word_);
        auto observed = state.load(std::memory_order_relaxed);
        for (;;) {
            if (observed & kCompactPublishLock) {
                if (wa_kern_is_ui_thread()) {
                    return;
                }
                wa_futex_wait(&word_, observed, -1);
                observed = state.load(std::memory_order_relaxed);
            } else if (state.compare_exchange_weak(observed, observed | kCompactPublishLock,
                                                   std::memory_order_acquire)) {
                locked_ = true;
                return;
            }
        }
    }

    ~CompactPublishGuard() {
        if (locked_) {
            wa::atomic(word_).fetch_and(~kCompactPublishLock, std::memory_order_release);
            wa_futex_wake(&word_, UINT32_MAX);
        }
    }

    explicit operator bool() const { return locked_; }

private:
    uint32_t& word_;
    bool locked_ = false;
};

int32_t publish(Table<Compact> table, Compact& bucket, uint32_t chunk_id, uint32_t export_idx) {
    CompactPublishGuard guard(table.buckets[0].link);
    if (!guard) {
        return WA_ERR_AGAIN;
    }
    const uint64_t payload = (uint64_t{chunk_id} << 32) | export_idx;
    if (wa::atomic(bucket.link).load(std::memory_order_acquire) & table.kReady) {
        return bucket.publication == payload ? WA_OK : WA_ERR_EXIST;
    }

    const auto count = wa::atomic(table.header.next_slot).load(std::memory_order_acquire);
    bool first = true;
    for (uint32_t i = 0; i < count; ++i) {
        auto& entry = *table.at_slot(i);
        if ((wa::atomic(entry.link).load(std::memory_order_acquire) & table.kReady) &&
            wa::atomic(entry.publication).load(std::memory_order_relaxed) >> 32 == chunk_id) {
            first = false;
            break;
        }
    }

    wa::atomic(bucket.publication).store(payload, std::memory_order_relaxed);
    if (first) {
        wa::atomic(table.header.published_chunks).fetch_add(1, std::memory_order_release);
    }
    wa::atomic(bucket.link).fetch_or(table.kReady, std::memory_order_release);
    return WA_OK;
}

int32_t publish(Table<Indexed> table, Indexed& bucket, uint32_t chunk_id, uint32_t export_idx) {
    const uint64_t payload = (uint64_t{chunk_id} << 32) | export_idx;
    const auto tag = choose(bucket.publication, bucket.link, table.kPublication,
                            table.kPublicationZero, payload);
    const auto selected = value(bucket.publication, tag, table.kPublicationZero);
    if (!(tag & table.kReady)) {
        count_chunk(table, static_cast<uint32_t>(selected >> 32));
        wa::atomic(bucket.link).fetch_or(table.kReady, std::memory_order_release);
    }
    return selected == payload ? WA_OK : WA_ERR_EXIST;
}

template <typename B>
int32_t publish_at(Table<B> table, uint32_t slot, uint32_t chunk_id, uint32_t export_idx) {
    if (slot >= table.header.capacity) {
        return WA_ERR_NOENT;
    }
    auto* bucket = table.at_slot(slot);
    return bucket ? publish(table, *bucket, chunk_id, export_idx) : WA_ERR_NOENT;
}

}  // namespace

extern "C" int32_t wa_jit_registry_init(void* mem, size_t bytes) {
    return initialize(mem, bytes, false);
}

extern "C" size_t wa_jit_registry_indexed_bytes(uint32_t capacity) {
    const size_t buckets = indexed_bucket_count(capacity);
    if (!capacity || capacity > kMaxCapacity || !buckets ||
        buckets > (SIZE_MAX - kIndexedPrefix) / kIndexedBucketBytes) {
        return 0;
    }
    return kIndexedPrefix + buckets * kIndexedBucketBytes;
}

extern "C" int32_t wa_jit_registry_init_indexed(void* mem, size_t bytes) {
    return initialize(mem, bytes, true);
}

extern "C" void* wa_jit_registry_create(uint32_t capacity) {
    const auto bytes = wa_jit_registry_indexed_bytes(capacity);
    if (bytes) {
        void* mem = std::calloc(1, bytes);
        if (mem && wa_jit_registry_init_indexed(mem, bytes) == WA_OK) {
            return mem;
        }
        std::free(mem);
    }
    return nullptr;
}

extern "C" void wa_jit_registry_destroy(void* mem) {
    std::free(mem);
}

extern "C" int32_t wa_jit_registry_lookup(const void* mem, uint64_t key,
                                         wa_jit_slot_entry_t* out_entry) {
    auto* header = registry(mem);
    return header && out_entry ? with_table(*header, [&](auto table) {
        return lookup(table, key, *out_entry);
    }) : WA_ERR_INVALID;
}

extern "C" int32_t wa_jit_registry_reserve(void* mem, uint64_t key, uint64_t code_hash) {
    auto* header = registry(mem);
    return header ? with_table(*header, [&](auto table) {
        return reserve(table, key, code_hash);
    }) : WA_ERR_INVALID;
}

extern "C" int32_t wa_jit_registry_publish(void* mem, uint32_t slot, uint32_t chunk_id,
                                          uint32_t export_idx) {
    auto* header = registry(mem);
    return header ? with_table(*header, [&](auto table) {
        return publish_at(table, slot, chunk_id, export_idx);
    }) : WA_ERR_INVALID;
}

extern "C" int32_t wa_jit_registry_publish_chunk(void* mem, uint32_t chunk_id,
                                                const wa_jit_chunk_binding_t* bindings,
                                                size_t count) try {
    auto* header = registry(mem);
    if (!header || (!bindings && count)) {
        return WA_ERR_INVALID;
    }
    return with_table(*header, [&](auto table) -> int32_t {
        std::unordered_map<uint32_t, uint32_t> exports;
        for (size_t i = 0; i < count; ++i) {
            const auto [slot, index] = bindings[i];
            if (slot >= header->capacity) {
                return WA_ERR_NOENT;
            }
            auto* bucket = table.at_slot(slot);
            if (!bucket) {
                return WA_ERR_NOENT;
            }
            const auto [found, inserted] = exports.try_emplace(slot, index);
            if (!inserted && found->second != index) {
                return WA_ERR_EXIST;
            }
            const auto link = wa::atomic(bucket->link).load(std::memory_order_acquire);
            const uint64_t payload = (uint64_t{chunk_id} << 32) | index;
            if (link & table.kReady &&
                value(bucket->publication, link, table.kPublicationZero) != payload) {
                return WA_ERR_EXIST;
            }
        }
        for (size_t i = 0; i < count; ++i) {
            const auto [slot, index] = bindings[i];
            if (const auto status = publish_at(table, slot, chunk_id, index); status != WA_OK) {
                return status;
            }
        }
        return WA_OK;
    });
} catch (const std::bad_alloc&) {
    return WA_ERR_NOMEM;
}

extern "C" int32_t wa_jit_registry_stats(const void* mem, wa_jit_registry_header_t* out) {
    auto* header = registry(mem);
    if (!header || !out || out == header) {
        return WA_ERR_INVALID;
    }
    *out = {WA_JIT_REGISTRY_MAGIC, header->version, header->capacity,
            wa::atomic(header->next_slot).load(std::memory_order_acquire),
            wa::atomic(header->next_chunk_id).load(std::memory_order_relaxed),
            wa::atomic(header->published_chunks).load(std::memory_order_acquire),
            wa::atomic(header->idb_cache_hits).load(std::memory_order_relaxed),
            wa::atomic(header->idb_cache_misses).load(std::memory_order_relaxed)};
    return WA_OK;
}
