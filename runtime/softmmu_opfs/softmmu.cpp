#include "softmmu_internal.h"
#include "boot_profile.h"
#include "kernel_internal.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <map>
#include <mutex>
#include <new>
#include <optional>
#include <shared_mutex>
#include <type_traits>
#include <vector>

namespace {

constexpr uint32_t kTableBits = 10;
constexpr uint32_t kTableSize = 1u << kTableBits;
constexpr uint32_t kPageMask = WA_PAGE_SIZE - 1;
constexpr uint32_t kProtectionMask = WA_PROT_READ | WA_PROT_WRITE | WA_PROT_EXEC;
using Bytes = wa::softmmu::PageBytes;
const Bytes kZeroPage{};
using MmuMutex = wa::SharedMutex;

} // namespace

namespace wa::softmmu {

struct FilePage {
    // Cloned lazy mappings share a single successful read, even across threads.
    wa::FutexMutex mutex;
    std::shared_ptr<Bytes> data;
    wa_page_read_fn reader = nullptr;
    void* user = nullptr;
    uint64_t offset = 0;
    uint32_t id = 0;
    uint16_t first_byte = 0;
    uint16_t valid_bytes = 0;
    bool read_ahead = false;
};

struct Entry {
    std::shared_ptr<Bytes> data;
    std::shared_ptr<FilePage> file;
    wa_page_state_t state = WA_PAGE_UNMAPPED;
    uint8_t prot = WA_PROT_NONE;
    uint8_t maximum_prot = WA_PROT_NONE;
    bool cow = false;
#ifdef __EMSCRIPTEN__
    bool jit_code = false;
#endif

    const Bytes& ReadBytes() const { return data ? *data : kZeroPage; }
    bool IsShared() const {
        return state == WA_PAGE_UNMAPPED_FILE || state == WA_PAGE_SHARED_RO ||
               state == WA_PAGE_SHARED_COW;
    }
};

} // namespace wa::softmmu

namespace {

using wa::softmmu::Entry;
using wa::softmmu::FilePage;
using PageTable = std::array<Entry, kTableSize>;

struct SparseAnonymousPages {
    struct Range {
        uint64_t end;
        uint32_t prot;
    };
    std::map<uint64_t, Range> mappings;
    std::map<uint64_t, std::shared_ptr<Bytes>> resident;

    auto FirstIntersection(uint64_t start) const {
        auto next = mappings.upper_bound(start);
        if (next != mappings.begin() && std::prev(next)->second.end > start) --next;
        return next;
    }

    uint64_t FindGap(uint64_t start, uint64_t size) const {
        for (auto it = FirstIntersection(start); it != mappings.end(); ++it) {
            if (it->first >= start && it->first - start >= size) return start;
            start = it->second.end;
        }
        return size <= wa::softmmu::kArm64AddressLimit - start ? start : 0;
    }

    uint64_t FirstFault(uint64_t start, uint64_t end, uint32_t permission) const {
        for (auto it = FirstIntersection(start); start < end; ++it) {
            if (it == mappings.end() || it->first > start || (permission & ~it->second.prot))
                return start;
            start = it->second.end;
        }
        return 0;
    }

    int32_t Change(uint64_t start, uint64_t end, std::optional<uint32_t> protection) {
        const auto first = FirstIntersection(start);
        const auto last = mappings.lower_bound(end);
        // Prepare partial edge ranges before changing the live map.
        std::map<uint64_t, Range> replacement;
        try {
            if (first != last && first->first < start)
                replacement.emplace(first->first, Range{start, first->second.prot});
            if (protection) replacement.emplace(start, Range{end, *protection});
            if (first != last && std::prev(last)->second.end > end)
                replacement.emplace(end, std::prev(last)->second);
        } catch (const std::bad_alloc&) {
            return WA_ERR_NOMEM;
        }
        mappings.erase(first, last);
        mappings.merge(replacement);
        return WA_OK;
    }

    void Discard(uint64_t start, uint64_t end) {
        resident.erase(resident.lower_bound(start), resident.lower_bound(end));
    }

    std::shared_ptr<Bytes> Backing(uint64_t address) const {
        const auto it = resident.find(address & ~uint64_t{kPageMask});
        return it != resident.end() ? it->second : nullptr;
    }

    template <typename Byte>
    wa::softmmu::Access Transfer(uint64_t address, std::span<Byte> bytes, uint32_t permission,
                                 wa_softmmu_stats_t* writer_stats) {
        const auto end = address + bytes.size();
        if (const auto fault = FirstFault(address, end, permission)) return {WA_ERR_FAULT, fault};
        constexpr bool write = std::is_const_v<Byte>;
        if constexpr (write) {
            std::map<uint64_t, std::shared_ptr<Bytes>> new_pages;
            for (auto page = address & ~uint64_t{kPageMask}; page < end; page += WA_PAGE_SIZE) {
                if (resident.contains(page)) continue;
                if (!writer_stats) return {WA_ERR_AGAIN, address};
                new_pages.emplace(page, std::make_shared<Bytes>());
            }
            if (!new_pages.empty()) {
                writer_stats->private_pages_allocated += new_pages.size();
                resident.merge(new_pages);
            }
        }
        for (auto cursor = address; cursor < end;) {
            const auto offset = cursor & kPageMask;
            const auto count = std::min<uint64_t>(end - cursor, WA_PAGE_SIZE - offset);
            auto backing = Backing(cursor);
            if constexpr (write)
                std::memcpy(backing->data() + offset, bytes.data() + (cursor - address), count);
            else
                std::memcpy(bytes.data() + (cursor - address),
                            (backing ? *backing : kZeroPage).data() + offset, count);
            cursor += count;
        }
        if constexpr (write) {
            for (auto it = FirstIntersection(address); it != mappings.end() && it->first < end; ++it)
                if (it->second.prot & WA_PROT_EXEC) return {WA_OK, 0, true};
        }
        return {};
    }
};

struct PageRange {
    uint32_t first;
    uint32_t end;
};

bool ValidRange(uint64_t address, size_t bytes) {
    return address <= wa::softmmu::kAddressLimit && bytes <= wa::softmmu::kAddressLimit - address;
}

bool ValidSparseRange(uint64_t address, uint64_t bytes) {
    return address >= wa::softmmu::kAddressLimit && address <= wa::softmmu::kArm64AddressLimit &&
           bytes <= wa::softmmu::kArm64AddressLimit - address;
}

PageRange Pages(uint64_t address, size_t bytes) {
    return {static_cast<uint32_t>(address >> WA_PAGE_SHIFT),
            static_cast<uint32_t>((address + bytes + kPageMask) >> WA_PAGE_SHIFT)};
}

} // namespace

struct wa_softmmu {
    wa_softmmu(wa_page_read_fn reader, void* user) : reader(reader), user(user) {}

    Entry* Find(uint32_t page) const {
        const auto& table = directory[page >> kTableBits];
        return table ? &(*table)[page & (kTableSize - 1)] : nullptr;
    }

    void EnsureTable(uint32_t index) {
        auto& table = directory[index];
        if (!table)
            table = std::make_unique<PageTable>();
    }

    void Invalidate(PageRange range) noexcept {
#ifdef __EMSCRIPTEN__
        for (auto* tlb = iotlbs; tlb; tlb = tlb->next)
            tlb->Invalidate(range.first, range.end);
#endif
    }

    void InvalidateCode(const Entry& entry) noexcept {
#ifdef __EMSCRIPTEN__
        if (entry.jit_code) code_generation.fetch_add(1, std::memory_order_acq_rel);
#endif
    }

    mutable MmuMutex mutex;
    std::atomic<uint64_t> code_generation{0};
#ifdef __EMSCRIPTEN__
    wa::softmmu::Iotlb* iotlbs = nullptr;
#endif
    std::array<std::unique_ptr<PageTable>, kTableSize> directory;
    SparseAnonymousPages sparse;
    wa_page_read_fn reader;
    void* user;
    wa_softmmu_stats_t stats{};
};

namespace {

template <typename MakeEntry>
int32_t Map(wa_softmmu_t* mmu, uint64_t address, size_t bytes, uint32_t prot,
            MakeEntry make_entry, uint64_t* conflict = nullptr) {
    if (!mmu || !bytes || !ValidRange(address, bytes) || (prot & ~kProtectionMask))
        return WA_ERR_INVALID;

    std::lock_guard lock(mmu->mutex);
    const auto range = Pages(address, bytes);
    for (auto index = range.first; index < range.end; ++index) {
        const auto* entry = mmu->Find(index);
        if (entry && entry->state != WA_PAGE_UNMAPPED) {
            if (conflict) *conflict = uint64_t{index} << WA_PAGE_SHIFT;
            return WA_ERR_EXIST;
        }
    }

    uint32_t shared = 0;
    auto index = range.first;
    try {
        for (; index < range.end; ++index) {
            mmu->EnsureTable(index >> kTableBits);
            auto& entry = *mmu->Find(index);
            entry = make_entry(uint64_t{index} << WA_PAGE_SHIFT);
            entry.prot = static_cast<uint8_t>(prot);
            entry.maximum_prot = entry.prot;
            shared += entry.IsShared();
        }
    } catch (const std::bad_alloc&) {
        for (auto inserted = range.first; inserted < index; ++inserted)
            *mmu->Find(inserted) = {};
        return WA_ERR_NOMEM;
    }
    mmu->stats.shared_pages_mapped += shared;
    mmu->Invalidate(range);
    return WA_OK;
}

int32_t CheckPermission(const Entry* entry, uint32_t permission, wa_softmmu_stats_t* writer_stats) {
    if (entry && entry->state == WA_PAGE_GUARD) {
        if (!writer_stats) return WA_ERR_AGAIN;
        ++writer_stats->guard_faults;
    }
    if (!entry || entry->state == WA_PAGE_UNMAPPED || entry->state == WA_PAGE_GUARD ||
        (entry->prot & permission) != permission ||
        ((permission & WA_PROT_WRITE) && entry->IsShared() && !entry->cow))
        return WA_ERR_FAULT;
    return WA_OK;
}

bool NeedsPrivatePage(const Entry& entry) {
    return entry.state == WA_PAGE_SHARED_COW || !entry.data;
}

void InstallPrivatePage(wa_softmmu_t& mmu, Entry& entry, std::shared_ptr<Bytes> page) {
    if (entry.state == WA_PAGE_SHARED_COW) {
        ++mmu.stats.cow_faults;
        --mmu.stats.shared_pages_mapped;
    }
    entry.state = WA_PAGE_PRIVATE_RW;
    entry.data = std::move(page);
    ++mmu.stats.private_pages_allocated;
}

void PublishFilePage(Entry& entry) {
    entry.file.reset();
    entry.state = entry.cow ? WA_PAGE_SHARED_COW : WA_PAGE_SHARED_RO;
}

bool ReadAhead(wa_softmmu_t& mmu, const Entry& fault, uint32_t page) try {
    constexpr uint32_t chunk_pages = 64 * 1024 / WA_PAGE_SIZE;
    constexpr uint64_t chunk_bytes = chunk_pages * WA_PAGE_SIZE;
    const auto& file = *fault.file;
    if (!file.reader || file.valid_bytes != WA_PAGE_SIZE) return false;

    const auto chunk = page & ~(chunk_pages - 1);
    const auto matches = [&](uint32_t index) {
        const auto* next = mmu.Find(index);
        if (!next || next->state != WA_PAGE_UNMAPPED_FILE || !next->file ||
            next->prot != fault.prot || next->cow != fault.cow)
            return false;
        const auto& other = *next->file;
        return other.read_ahead && other.reader == file.reader && other.user == file.user &&
               other.id == file.id && other.valid_bytes == WA_PAGE_SIZE &&
               other.offset / chunk_bytes == file.offset / chunk_bytes &&
               other.offset + uint64_t{page} * WA_PAGE_SIZE ==
                   file.offset + uint64_t{index} * WA_PAGE_SIZE;
    };
    auto first = page, end = page + 1;
    while (first > chunk && matches(first - 1)) --first;
    while (end < chunk + chunk_pages && matches(end)) ++end;
    if (end == first + 1) return false;

    {
        // Clones share each FilePage. Lock pages in the same order in every
        // MMU, and skip pages another clone has already read.
        std::array<std::unique_lock<wa::FutexMutex>, chunk_pages> locks;
        for (auto i = first; i < end; ++i)
            locks[i - chunk] = std::unique_lock(mmu.Find(i)->file->mutex);
        if (file.data) return false;
        for (auto i = page; i > first; --i) {
            if (mmu.Find(i - 1)->file->data) {
                first = i;
                break;
            }
        }
        for (auto i = page + 1; i < end; ++i) {
            if (mmu.Find(i)->file->data) {
                end = i;
                break;
            }
        }
        const auto count = end - first;
        if (count == 1) return false;
        static_assert(sizeof(Bytes) == WA_PAGE_SIZE);
        std::shared_ptr<Bytes[]> data(new Bytes[count]);
        const auto length = count * WA_PAGE_SIZE;
        if (file.reader(file.user, file.id, data.get(), length, mmu.Find(first)->file->offset) != length)
            return false;
        for (auto i = first; i < end; ++i) {
            auto& entry = *mmu.Find(i);
            entry.data = entry.file->data = std::shared_ptr<Bytes>(data, &data[i - first]);
        }
    }
    for (auto i = first; i < end; ++i) PublishFilePage(*mmu.Find(i));
    // The backing read services a single demand fault.
    ++mmu.stats.demand_file_faults;
    return true;
} catch (const std::bad_alloc&) {
    // Speculative pages may not fit even though the faulting page does.
    return false;
}

int32_t Materialize(wa_softmmu_t& mmu, Entry& entry, uint32_t page) {
    if (entry.state == WA_PAGE_UNMAPPED_FILE) {
        const wa::BootProfile::Scope phase(wa::BootProfile::PageFault);
        if (entry.file) {
            if (entry.file->read_ahead && ReadAhead(mmu, entry, page)) return WA_OK;
            auto& file = *entry.file;
            {
                std::lock_guard lock(file.mutex);
                if (!file.data) {
                    if (!file.reader)
                        return WA_ERR_FAULT;
                    auto data = std::make_shared<Bytes>();
                    const auto n = file.reader(file.user, file.id, data->data() + file.first_byte,
                                               file.valid_bytes, file.offset);
                    if (n != file.valid_bytes)
                        return WA_ERR_FAULT;
                    file.data = std::move(data);
                    ++mmu.stats.demand_file_faults;
                }
                entry.data = file.data;
            }
        }
        PublishFilePage(entry);
    }

    return WA_OK;
}

int32_t Prepare(wa_softmmu_t& mmu, Entry* entry, uint32_t page, uint32_t permission,
                bool writer) {
    const auto status = CheckPermission(entry, permission, writer ? &mmu.stats : nullptr);
    if (status != WA_OK || entry->state != WA_PAGE_UNMAPPED_FILE) return status;
    return writer ? Materialize(mmu, *entry, page) : WA_ERR_AGAIN;
}

} // namespace

wa_softmmu_t* wa_softmmu_create(wa_page_read_fn page_reader, void* reader_user) {
    return new (std::nothrow) wa_softmmu(page_reader, reader_user);
}

void wa_softmmu_destroy(wa_softmmu_t* mmu) {
    delete mmu;
}

int32_t wa_softmmu_map_file_lazy(wa_softmmu_t* mmu, uint64_t guest_vaddr, size_t byte_len,
                                 uint32_t prot, uint32_t file_id, uint64_t file_offset,
                                 size_t file_valid_bytes, int32_t cow_writable) {
    return wa::softmmu::MapFileLazy(mmu, guest_vaddr, byte_len, prot, file_id, file_offset,
                                  file_valid_bytes, cow_writable != 0, false);
}

int32_t wa::softmmu::MapFileLazy(wa_softmmu_t* mmu, uint64_t guest_vaddr, size_t byte_len,
                                uint32_t prot, uint32_t file_id, uint64_t file_offset,
                                size_t file_valid_bytes, bool cow_writable, bool read_ahead) {
    if (file_valid_bytes > byte_len || file_valid_bytes > UINT64_MAX - file_offset)
        return WA_ERR_INVALID;

    return Map(mmu, guest_vaddr, byte_len, prot, [&](uint64_t page_address) {
        Entry entry;
        entry.state = WA_PAGE_UNMAPPED_FILE;
        entry.cow = cow_writable && (prot & WA_PROT_WRITE);
        const auto data_start = std::max(page_address, guest_vaddr);
        const auto data_end = std::min(page_address + WA_PAGE_SIZE, guest_vaddr + file_valid_bytes);
        if (data_start < data_end) {
            entry.file = std::make_shared<FilePage>();
            entry.file->reader = mmu->reader;
            entry.file->user = mmu->user;
            entry.file->id = file_id;
            entry.file->offset = file_offset + (data_start - guest_vaddr);
            entry.file->first_byte = static_cast<uint16_t>(data_start - page_address);
            entry.file->valid_bytes = static_cast<uint16_t>(data_end - data_start);
            entry.file->read_ahead = read_ahead;
        }
        return entry;
    });
}

int32_t wa_softmmu_map_anon(wa_softmmu_t* mmu, uint64_t guest_vaddr, size_t byte_len,
                            uint32_t prot) {
    return wa::softmmu::MapAnon(mmu, guest_vaddr, byte_len, prot);
}

int32_t wa_softmmu_map_guard(wa_softmmu_t* mmu, uint64_t guest_vaddr, size_t byte_len) {
    return Map(mmu, guest_vaddr, byte_len, WA_PROT_NONE, [](uint64_t) {
        Entry entry;
        entry.state = WA_PAGE_GUARD;
        return entry;
    });
}

int32_t wa_softmmu_clone_shared_mappings(wa_softmmu_t* dst, const wa_softmmu_t* src) {
    if (!dst || !src || dst == src)
        return WA_ERR_INVALID;

    std::scoped_lock lock(dst->mutex, src->mutex);
    // Resolve all conflicts and allocate directory tables before installing any entries.
    try {
        for (uint32_t i = 0; i < kTableSize; ++i) {
            if (!src->directory[i])
                continue;
            const auto& source = *src->directory[i];
            for (uint32_t j = 0; j < kTableSize; ++j) {
                if (!source[j].IsShared())
                    continue;
                dst->EnsureTable(i);
                if ((*dst->directory[i])[j].state != WA_PAGE_UNMAPPED)
                    return WA_ERR_EXIST;
            }
        }
    } catch (const std::bad_alloc&) {
        return WA_ERR_NOMEM;
    }

    for (uint32_t i = 0; i < kTableSize; ++i) {
        if (!src->directory[i] || !dst->directory[i])
            continue;
        const auto& source = *src->directory[i];
        auto& target = *dst->directory[i];
        for (uint32_t j = 0; j < kTableSize; ++j) {
            if (source[j].IsShared()) {
                target[j] = source[j];
#ifdef __EMSCRIPTEN__
                target[j].jit_code = false;
#endif
                ++dst->stats.shared_pages_mapped;
            }
        }
    }
    return WA_OK;
}

int32_t wa_softmmu_read(wa_softmmu_t* mmu, uint64_t guest_vaddr, void* dst, size_t len) {
    if (!dst && len)
        return WA_ERR_INVALID;
    return wa::softmmu::Read(mmu, guest_vaddr, {static_cast<uint8_t*>(dst), len}).status;
}

int32_t wa_softmmu_write(wa_softmmu_t* mmu, uint64_t guest_vaddr, const void* src, size_t len) {
    if (!src && len)
        return WA_ERR_INVALID;
    return wa::softmmu::Write(mmu, guest_vaddr, {static_cast<const uint8_t*>(src), len}).status;
}

void wa_softmmu_get_stats(const wa_softmmu_t* mmu, wa_softmmu_stats_t* out_stats) {
    if (!mmu || !out_stats)
        return;
    std::shared_lock lock(mmu->mutex);
    *out_stats = mmu->stats;
}

namespace wa::softmmu {

int32_t MapAnon(wa_softmmu_t* mmu, uint64_t address, size_t length, uint32_t prot,
                uint64_t* conflict) {
    return Map(mmu, address, length, prot, [=](uint64_t) {
        Entry entry;
        entry.state = prot & WA_PROT_WRITE ? WA_PAGE_PRIVATE_RW : WA_PAGE_SHARED_RO;
        return entry;
    }, conflict);
}

void CopySharedPage(wa_softmmu_t* mmu, PageBytes& out, const PageBytes& in) {
    std::lock_guard lock(mmu->mutex);
    out = in;
}

int32_t SetPageBytes(wa_softmmu_t* mmu, uint64_t address, std::shared_ptr<PageBytes> bytes) {
    if (!mmu || !bytes || address >= kAddressLimit || (address & kPageMask))
        return WA_ERR_INVALID;
    std::lock_guard lock(mmu->mutex);
    auto* entry = mmu->Find(static_cast<uint32_t>(address >> WA_PAGE_SHIFT));
    if (!entry || entry->state != WA_PAGE_PRIVATE_RW || entry->cow)
        return WA_ERR_FAULT;
    if (!entry->data)
        ++mmu->stats.private_pages_allocated;
    mmu->InvalidateCode(*entry);
    mmu->Invalidate(Pages(address, WA_PAGE_SIZE));
    entry->data = std::move(bytes);
    return WA_OK;
}

Access Read(wa_softmmu_t* mmu, uint64_t address, std::span<uint8_t> bytes,
            uint32_t permission) noexcept {
    if (!mmu) return {WA_ERR_INVALID, address};
    return CpuAccess(mmu).Read(address, bytes, permission);
}

Access Write(wa_softmmu_t* mmu, uint64_t address, std::span<const uint8_t> bytes) noexcept {
    if (!mmu) return {WA_ERR_INVALID, address};
    return CpuAccess(mmu).Write(address, bytes);
}

CpuAccess::CpuAccess(wa_softmmu_t* mmu) : mmu_(mmu) { mmu_->mutex.lock_shared(); }
CpuAccess::~CpuAccess() { mmu_->mutex.unlock_shared(); }

Entry* CpuAccess::Translate(uint32_t page) {
    const auto index = (page ^ (page >> 8)) & (translations_.size() - 1);
    auto& cached = translations_[index];
    auto& valid = valid_translations_[index / 64];
    const auto bit = uint64_t{1} << (index % 64);
    if (!(valid & bit) || cached.page != page) {
        cached = {page, mmu_->Find(page)};
        valid |= bit;
    }
    return cached.entry;
}

template <typename Fault>
Access CpuAccess::WithWriter(Fault&& fault) {
    writable_page_ = nullptr;
    writable_page_readable_ = false;
    valid_translations_.fill(0);
    ++mapping_epoch_;
    mmu_->mutex.unlock_shared();
    struct RestoreReader {
        MmuMutex& mutex;
        ~RestoreReader() { mutex.lock_shared(); }
    } restore{mmu_->mutex};
    std::unique_lock lock(mmu_->mutex);
    return fault();
}

template <typename Byte>
Access CpuAccess::Transfer(uint64_t address, std::span<Byte> bytes, uint32_t permission) noexcept {
    constexpr bool write = std::is_const_v<Byte>;
    if (!bytes.data() && !bytes.empty()) return {WA_ERR_INVALID, address};
    auto fault_address = address;
    try {
        if (address >= kAddressLimit) {
            if (!ValidSparseRange(address, bytes.size())) return {WA_ERR_FAULT, address};
            if (bytes.empty()) return {};
            const auto result = mmu_->sparse.Transfer(address, bytes, permission, nullptr);
            if (result.status != WA_ERR_AGAIN) return result;
            return WithWriter([&] {
                return mmu_->sparse.Transfer(address, bytes, permission, &mmu_->stats);
            });
        }
        if (!ValidRange(address, bytes.size())) return {WA_ERR_FAULT, kAddressLimit};
        if (bytes.empty()) return {};

        const auto range = Pages(address, bytes.size());
        const auto at = [&](uint32_t page) {
            return std::max(address, uint64_t{page} << WA_PAGE_SHIFT);
        };
        const auto copy = [&](Entry& entry, uint64_t start, size_t length) {
            const auto offset = start & kPageMask;
            auto* buffer = bytes.data() + (start - address);
            if constexpr (write) {
                mmu_->InvalidateCode(entry);
                std::memcpy(entry.data->data() + offset, buffer, length);
            } else {
                std::memcpy(buffer, entry.ReadBytes().data() + offset, length);
            }
        };
        const auto transfer = [&](bool writer) -> Access {
            if (range.end == range.first + 1) {
                auto* entry = writer ? mmu_->Find(range.first) : Translate(range.first);
                const auto status = Prepare(*mmu_, entry, range.first, permission, writer);
                if (status != WA_OK) return {status, address};
                if constexpr (write) {
                    if (NeedsPrivatePage(*entry)) {
                        if (!writer) return {WA_ERR_AGAIN, address};
                        InstallPrivatePage(*mmu_, *entry, std::make_shared<Bytes>(entry->ReadBytes()));
                        mmu_->Invalidate(range);
                    }
                }
                copy(*entry, address, bytes.size());
                return {WA_OK, 0, write && (entry->prot & WA_PROT_EXEC)};
            }

            // Qualify the entire access before faulting or touching bytes.
            auto* stats = writer ? &mmu_->stats : nullptr;
            for (auto page = range.first; page < range.end; ++page) {
                const auto status = CheckPermission(mmu_->Find(page), permission, stats);
                if (status != WA_OK) return {status, at(page)};
            }
            for (auto page = range.first; page < range.end; ++page) {
                auto& entry = *mmu_->Find(page);
                if (entry.state == WA_PAGE_UNMAPPED_FILE) {
                    if (!writer) return {WA_ERR_AGAIN, at(page)};
                    fault_address = at(page);
                    const auto status = Materialize(*mmu_, entry, page);
                    if (status != WA_OK) return {status, fault_address};
                }
                if constexpr (write) {
                    if (!writer && NeedsPrivatePage(entry)) return {WA_ERR_AGAIN, at(page)};
                }
            }
            if constexpr (write) {
                if (writer) {
                    // A failed allocation must leave the guest bytes unchanged.
                    std::vector<std::pair<Entry*, std::shared_ptr<Bytes>>> private_pages;
                    for (auto page = range.first; page < range.end; ++page) {
                        auto* entry = mmu_->Find(page);
                        if (!NeedsPrivatePage(*entry)) continue;
                        fault_address = at(page);
                        private_pages.emplace_back(entry, std::make_shared<Bytes>(entry->ReadBytes()));
                    }
                    for (auto& [entry, data] : private_pages)
                        InstallPrivatePage(*mmu_, *entry, std::move(data));
                    if (!private_pages.empty()) mmu_->Invalidate(range);
                }
            }
            Access result;
            for (auto page = range.first; page < range.end; ++page) {
                auto& entry = *mmu_->Find(page);
                const auto start = at(page);
                const auto end = std::min(address + bytes.size(), uint64_t{page + 1} << WA_PAGE_SHIFT);
                copy(entry, start, static_cast<size_t>(end - start));
                result.code_changed |= write && (entry.prot & WA_PROT_EXEC);
            }
            return result;
        };
        const auto result = transfer(false);
        return result.status == WA_ERR_AGAIN ? WithWriter([&] { return transfer(true); }) : result;
    } catch (const std::bad_alloc&) {
        return {WA_ERR_NOMEM, fault_address};
    } catch (...) {
        return {WA_ERR_INTERNAL, fault_address};
    }
}

uint64_t CpuAccess::CodeGeneration() const noexcept {
    return mmu_->code_generation.load(std::memory_order_acquire);
}

#ifdef __EMSCRIPTEN__
Iotlb::Iotlb(wa_softmmu_t* mmu) : mmu_(mmu) {
    misses_.fill(UINT32_MAX);
    const auto miss = reinterpret_cast<uintptr_t>(misses_.data());
    read_directory_.fill(miss);
    write_directory_.fill(miss);
    std::lock_guard lock(mmu_->mutex);
    next = mmu_->iotlbs;
    mmu_->iotlbs = this;
}

Iotlb::~Iotlb() {
    std::lock_guard lock(mmu_->mutex);
    auto** current = &mmu_->iotlbs;
    while (*current != this) current = &(*current)->next;
    *current = next;
}

uint8_t* Iotlb::Resident(uint64_t address, uint64_t size, bool write) const noexcept {
    if (address >= kAddressLimit || size > WA_PAGE_SIZE - (address & kPageMask)) return nullptr;
    const auto page = static_cast<uint32_t>(address) >> WA_PAGE_SHIFT;
    const auto& directory = write ? write_directory_ : read_directory_;
    const auto* slab = reinterpret_cast<const uint32_t*>(directory[page >> kSlabBits]);
    const auto offset = slab[page & (kSlabEntries - 1)];
    if (offset & 1u) return nullptr;
    return reinterpret_cast<uint8_t*>(static_cast<uint32_t>(address) + offset);
}

void Iotlb::Invalidate(uint32_t first, uint32_t end) noexcept {
    while (first < end) {
        const auto index = first >> kSlabBits;
        const auto stop = std::min<uint32_t>(end, (index + 1) << kSlabBits);
        if (auto* slab = slabs_[index].get()) {
            const auto offset = first & (kSlabEntries - 1);
            std::fill_n(slab->read.data() + offset, stop - first, UINT32_MAX);
            std::fill_n(slab->write.data() + offset, stop - first, UINT32_MAX);
        }
        first = stop;
    }
}

void Iotlb::Set(uint32_t page, uint32_t offset, uint32_t permissions) noexcept {
    if (!permissions) return;
    const auto index = page >> kSlabBits;
    auto& slab = slabs_[index];
    if (!slab) {
        slab.reset(new (std::nothrow) Slab);
        if (!slab) return;
        slab->read.fill(UINT32_MAX);
        slab->write.fill(UINT32_MAX);
        read_directory_[index] = reinterpret_cast<uintptr_t>(slab->read.data());
        write_directory_[index] = reinterpret_cast<uintptr_t>(slab->write.data());
    }
    const auto position = page & (kSlabEntries - 1);
    if (permissions & WA_PROT_READ) slab->read[position] = offset;
    if (permissions & WA_PROT_WRITE) slab->write[position] = offset;
}

void CpuAccess::FillIotlb(Iotlb& tlb, uint64_t address, size_t size, uint32_t permissions,
                          bool resident_only) noexcept {
    if (!size || address >= kAddressLimit || !ValidRange(address, size)) return;
    const auto range = Pages(address, size);
    for (auto page = range.first; page < range.end; ++page) {
        auto* entry = Translate(page);
        if (!entry || entry->state == WA_PAGE_UNMAPPED || entry->state == WA_PAGE_GUARD) continue;
        const auto wanted = entry->prot & permissions;
        const bool needs_write = (wanted & WA_PROT_WRITE) && (!entry->IsShared() || entry->cow);
        if (!resident_only && wanted &&
            (entry->state == WA_PAGE_UNMAPPED_FILE || (needs_write && NeedsPrivatePage(*entry)))) {
            try {
                WithWriter([&]() -> Access {
                    auto* current = mmu_->Find(page);
                    if (!current || current->state == WA_PAGE_UNMAPPED || current->state == WA_PAGE_GUARD)
                        return {};
                    const auto allowed = current->prot & permissions;
                    if (!allowed || Materialize(*mmu_, *current, page) != WA_OK) return {};
                    if ((allowed & WA_PROT_WRITE) && (!current->IsShared() || current->cow) &&
                        NeedsPrivatePage(*current)) {
                        InstallPrivatePage(*mmu_, *current, std::make_shared<Bytes>(current->ReadBytes()));
                        mmu_->Invalidate({page, page + 1});
                    }
                    return {};
                });
            } catch (...) {
                continue; // A failed fill leaves the page on the slow access path.
            }
            entry = Translate(page);
        }
        if (!entry || !entry->data) continue;
        const auto offset = reinterpret_cast<uintptr_t>(entry->data->data()) - (page << WA_PAGE_SHIFT);
        if (offset & 1u) continue;
        auto allowed = entry->prot & permissions;
        if (entry->state != WA_PAGE_PRIVATE_RW || entry->jit_code) allowed &= ~WA_PROT_WRITE;
        tlb.Set(page, offset, allowed);
    }
}

void InvalidateIotlb(wa_softmmu_t* mmu, uint64_t address, size_t length) noexcept {
    std::lock_guard lock(mmu->mutex);
    const auto range = Pages(address, length);
    mmu->Invalidate(range);
    for (auto page = range.first; page < range.end; ++page) {
        if (const auto* entry = mmu->Find(page)) mmu->InvalidateCode(*entry);
    }
}
#endif

Access CpuAccess::Read(uint64_t address, std::span<uint8_t> bytes, uint32_t permission) noexcept {
    const auto offset = address - writable_base_;
    if (permission == WA_PROT_READ && writable_page_readable_ && offset < WA_PAGE_SIZE &&
        !bytes.empty() && bytes.size() <= WA_PAGE_SIZE - offset) {
        std::memcpy(bytes.data(), writable_page_->data() + offset, bytes.size());
        return {};
    }
    return Transfer(address, bytes, permission);
}

Access CpuAccess::Write(uint64_t address, std::span<const uint8_t> bytes) noexcept {
    const auto offset = address - writable_base_;
    if (writable_page_ && offset < WA_PAGE_SIZE && !bytes.empty() &&
        bytes.size() <= WA_PAGE_SIZE - offset) {
        std::memcpy(writable_page_->data() + offset, bytes.data(), bytes.size());
        return {};
    }
    const auto access = Transfer(address, bytes, WA_PROT_WRITE);
    if (access.status == WA_OK && !access.code_changed && address < kAddressLimit &&
        !bytes.empty() && bytes.size() <= WA_PAGE_SIZE - (address & kPageMask)) {
        const auto* entry = Translate(static_cast<uint32_t>(address >> WA_PAGE_SHIFT));
        // A writer may have changed this mapping while the shared lock was retaken.
        if (!entry || !entry->data || entry->state != WA_PAGE_PRIVATE_RW || !(entry->prot & WA_PROT_WRITE) ||
            (entry->prot & WA_PROT_EXEC)) return access;
#ifdef __EMSCRIPTEN__
        if (entry->jit_code) return access;
#endif
        writable_page_ = entry->data.get();
        writable_base_ = address & ~uint64_t{kPageMask};
        writable_page_readable_ = entry->prot & WA_PROT_READ;
    }
    return access;
}

Access CpuAccess::AtomicBytes(uint64_t address, size_t size, bool write, void* context,
                              void (*operation)(void*, uint8_t*)) noexcept try {
    if (address & (size - 1)) return {WA_ERR_FAULT, address};
    const auto permission = write ? WA_PROT_READ | WA_PROT_WRITE : WA_PROT_READ;
    if (address >= kAddressLimit) {
        if (!ValidSparseRange(address, size)) return {WA_ERR_FAULT, address};
        const auto access = [&](bool writer) -> Access {
            auto& sparse = mmu_->sparse;
            if (sparse.FirstFault(address, address + size, permission)) return {WA_ERR_FAULT, address};
            auto page = sparse.Backing(address);
            if (!page && write) {
                if (!writer) return {WA_ERR_AGAIN, address};
                page = std::make_shared<Bytes>();
                sparse.resident.emplace(address & ~uint64_t{kPageMask}, page);
                ++mmu_->stats.private_pages_allocated;
            }
            const auto& bytes = page ? *page : kZeroPage;
            operation(context, const_cast<uint8_t*>(bytes.data()) + (address & kPageMask));
            return {};
        };
        const auto result = access(false);
        return result.status == WA_ERR_AGAIN ? WithWriter([&] { return access(true); }) : result;
    }
    const auto index = static_cast<uint32_t>(address >> WA_PAGE_SHIFT);
    const auto exchange = [&](Entry* entry, bool writer) -> Access {
        if (const auto status = Prepare(*mmu_, entry, index, permission, writer); status != WA_OK)
            return {status, address};
        if (write && (NeedsPrivatePage(*entry) || (entry->prot & WA_PROT_EXEC)
#ifdef __EMSCRIPTEN__
                       || entry->jit_code
#endif
                       )) {
            if (!writer) return {WA_ERR_AGAIN, address};
            if (NeedsPrivatePage(*entry)) {
                InstallPrivatePage(*mmu_, *entry, std::make_shared<Bytes>(entry->ReadBytes()));
                mmu_->Invalidate({index, index + 1});
            }
            mmu_->InvalidateCode(*entry);
        }
        auto* bytes = const_cast<uint8_t*>(entry->ReadBytes().data()) + (address & kPageMask);
        operation(context, bytes);
        return {WA_OK, 0, write && (entry->prot & WA_PROT_EXEC)};
    };
    const auto result = exchange(Translate(index), false);
    return result.status == WA_ERR_AGAIN ? WithWriter([&] {
        return exchange(mmu_->Find(index), true);
    }) : result;
} catch (const std::bad_alloc&) {
    return {WA_ERR_NOMEM, address};
}

Access CpuAccess::FutexWord(uint64_t address, const uint32_t*& word) noexcept {
    word = nullptr;
    if (address % alignof(uint32_t)) return {WA_ERR_INVALID, address};
    const auto pin = [&](const Bytes& bytes) {
        word = reinterpret_cast<const uint32_t*>(bytes.data() + (address & kPageMask));
    };
    if (address >= kAddressLimit) {
        if (!ValidSparseRange(address, sizeof(uint32_t)) ||
            mmu_->sparse.FirstFault(address, address + sizeof(uint32_t), WA_PROT_READ))
            return {WA_ERR_FAULT, address};
        const auto backing = mmu_->sparse.Backing(address);
        pin(backing ? *backing : kZeroPage);
        return {};
    }
    try {
        const auto index = static_cast<uint32_t>(address >> WA_PAGE_SHIFT);
        for (;;) {
            auto* entry = Translate(index);
            const auto status = Prepare(*mmu_, entry, index, WA_PROT_READ, false);
            if (status == WA_OK) {
                pin(entry->ReadBytes());
                return {};
            }
            if (status != WA_ERR_AGAIN) return {status, address};
            const auto fault = WithWriter([&]() -> Access {
                return {Prepare(*mmu_, mmu_->Find(index), index, WA_PROT_READ, true), address};
            });
            if (fault.status != WA_OK) return fault;
        }
    } catch (const std::bad_alloc&) {
        return {WA_ERR_NOMEM, address};
    } catch (...) {
        return {WA_ERR_INTERNAL, address};
    }
}

Access CpuAccess::ExecutablePage(uint64_t address, const PageBytes*& page) noexcept {
    page = nullptr;
    try {
        if (address >= kAddressLimit) {
            if (address >= kArm64AddressLimit ||
                mmu_->sparse.FirstFault(address, address + 1, WA_PROT_EXEC))
                return {WA_ERR_FAULT, address};
            const auto data = mmu_->sparse.Backing(address);
            page = data ? data.get() : &kZeroPage;
            return {};
        }

        const auto index = static_cast<uint32_t>(address >> WA_PAGE_SHIFT);
        for (;;) {
            auto* entry = Translate(index);
            const auto status = Prepare(*mmu_, entry, index, WA_PROT_EXEC, false);
            if (status == WA_OK) {
                page = &entry->ReadBytes();
                return {};
            }
            if (status != WA_ERR_AGAIN) return {status, address};
            const auto fault = WithWriter([&]() -> Access {
                return {Prepare(*mmu_, mmu_->Find(index), index, WA_PROT_EXEC, true), address};
            });
            if (fault.status != WA_OK) return fault;
            // Return a pointer from the current shared lock's view of the mapping.
        }
    } catch (const std::bad_alloc&) {
        return {WA_ERR_NOMEM, address};
    } catch (...) {
        return {WA_ERR_INTERNAL, address};
    }
}

bool PageResidency(const wa_softmmu_t* mmu, uint64_t address, std::span<uint8_t> pages) {
    if (!mmu || (address & kPageMask)) return false;
    std::shared_lock lock(mmu->mutex);
    if (address >= kAddressLimit) {
        if (address >= kArm64AddressLimit || pages.size() > (kArm64AddressLimit - address) / WA_PAGE_SIZE)
            return false;
        if (mmu->sparse.FirstFault(address, address + uint64_t{pages.size()} * WA_PAGE_SIZE, 0))
            return false;
        for (auto& state : pages) {
            state = mmu->sparse.resident.contains(address);
            address += WA_PAGE_SIZE;
        }
        return true;
    }
    if (pages.size() > (kAddressLimit - address) / WA_PAGE_SIZE) return false;
    auto page_number = static_cast<uint32_t>(address >> WA_PAGE_SHIFT);
    for (auto& resident : pages) {
        const auto* entry = mmu->Find(page_number++);
        if (!entry || entry->state == WA_PAGE_UNMAPPED) return false;
        resident = entry->data != nullptr;
    }
    return true;
}

int32_t Protect(wa_softmmu_t* mmu, uint64_t address, size_t bytes, uint32_t prot) {
    if (!mmu || (address & kPageMask) || !ValidRange(address, bytes) || (prot & ~kProtectionMask))
        return WA_ERR_INVALID;
    if (!bytes) return WA_OK;
    std::lock_guard lock(mmu->mutex);
    const auto range = Pages(address, bytes);
    for (auto page = range.first; page < range.end; ++page) {
        const auto* entry = mmu->Find(page);
        if (!entry || entry->state == WA_PAGE_UNMAPPED || entry->state == WA_PAGE_GUARD) return WA_ERR_NOMEM;
        if (prot & ~entry->maximum_prot) return WA_ERR_NOTSUP;
    }
    mmu->Invalidate(range);
    for (auto page = range.first; page < range.end; ++page) {
        auto& entry = *mmu->Find(page);
        if (entry.prot != prot) mmu->InvalidateCode(entry);
        entry.prot = prot;
    }
    return WA_OK;
}

int32_t MapSparse(wa_softmmu_t* mmu, uint64_t& address, uint64_t bytes, uint32_t prot,
                  Placement placement) {
    if (!mmu || !bytes || (bytes & kPageMask) || (prot & ~kProtectionMask) ||
        bytes > kArm64AddressLimit - kAddressLimit) return WA_ERR_INVALID;
    std::lock_guard lock(mmu->mutex);
    auto& sparse = mmu->sparse;
    if (placement == Placement::Hint) {
        address &= ~uint64_t{kPageMask};
        address = ValidSparseRange(address, bytes) ? sparse.FindGap(address, bytes) : 0;
        if (!address) address = sparse.FindGap(kAddressLimit, bytes);
        if (!address) return WA_ERR_NOMEM;
    } else if ((address & kPageMask) || !ValidSparseRange(address, bytes)) {
        return WA_ERR_INVALID;
    } else if (placement == Placement::FixedNoReplace) {
        const auto first = sparse.FirstIntersection(address);
        if (first != sparse.mappings.end() && first->first < address + bytes) return WA_ERR_EXIST;
    }
    if (const auto status = sparse.Change(address, address + bytes, prot); status != WA_OK) return status;
    sparse.Discard(address, address + bytes);
    return WA_OK;
}

int32_t ProtectSparse(wa_softmmu_t* mmu, uint64_t address, uint64_t bytes, uint32_t prot) {
    if (!mmu || !bytes || ((address | bytes) & kPageMask) || (prot & ~kProtectionMask) ||
        !ValidSparseRange(address, bytes)) return WA_ERR_INVALID;
    std::lock_guard lock(mmu->mutex);
    auto& sparse = mmu->sparse;
    if (sparse.FirstFault(address, address + bytes, 0)) return WA_ERR_NOMEM;
    return sparse.Change(address, address + bytes, prot);
}

int32_t UnmapSparse(wa_softmmu_t* mmu, uint64_t address, uint64_t bytes) {
    if (!mmu || !bytes || ((address | bytes) & kPageMask) || !ValidSparseRange(address, bytes))
        return WA_ERR_INVALID;
    std::lock_guard lock(mmu->mutex);
    if (const auto status = mmu->sparse.Change(address, address + bytes, std::nullopt); status != WA_OK) return status;
    mmu->sparse.Discard(address, address + bytes);
    return WA_OK;
}

int32_t AdviseSparse(wa_softmmu_t* mmu, uint64_t address, uint64_t bytes, bool discard) {
    if (!mmu || ((address | bytes) & kPageMask) || !ValidSparseRange(address, bytes)) return WA_ERR_INVALID;
    std::lock_guard lock(mmu->mutex);
    if (mmu->sparse.FirstFault(address, address + bytes, 0)) return WA_ERR_NOMEM;
    if (discard) mmu->sparse.Discard(address, address + bytes);
    return WA_OK;
}

Access GetUnitWindow(wa_softmmu_t* mmu, uint64_t address, PageWindow& window,
                     UnitWindow mode, bool guest_writable) noexcept {
    window = {};
    if (!mmu || address >= kArm64AddressLimit)
        return {WA_ERR_FAULT, address};
    try {
        if (address >= kAddressLimit) {
            std::shared_lock lock(mmu->mutex);
            if (mode != UnitWindow::Standalone) return {WA_ERR_NOTSUP, address};
            if (mmu->sparse.FirstFault(address, address + 1, WA_PROT_EXEC)) return {WA_ERR_FAULT, address};
            auto backing = mmu->sparse.Backing(address);
            window = {backing, std::span{backing ? *backing : kZeroPage}.subspan(address & kPageMask)};
            return {};
        }
        const auto page = static_cast<uint32_t>(address >> WA_PAGE_SHIFT);
        const auto lookup = [&](bool writer) -> Access {
            auto* entry = mmu->Find(page);
            const auto status = CheckPermission(entry, WA_PROT_EXEC, writer ? &mmu->stats : nullptr);
            if (status != WA_OK) return {status, address};
            // Writable code uses the interpreter. Adjacent JIT pages are only
            // available if an earlier demand fault has already read them.
            if (mode != UnitWindow::Standalone &&
                (((entry->prot & WA_PROT_WRITE) && guest_writable) ||
                 (mode == UnitWindow::JitAdjacent && !entry->data)))
                return {WA_ERR_NOTSUP, address};
            if (entry->state == WA_PAGE_UNMAPPED_FILE) {
                if (!writer) return {WA_ERR_AGAIN, address};
                const auto fault = Materialize(*mmu, *entry, page);
                if (fault != WA_OK) return {fault, address};
            }
#ifdef __EMSCRIPTEN__
            if (mode != UnitWindow::Standalone && !entry->jit_code) {
                if (!writer) return {WA_ERR_AGAIN, address};
                mmu->Invalidate({page, page + 1});
                entry->jit_code = true;
            }
#endif
            window = {entry->data, std::span{entry->ReadBytes()}.subspan(address & kPageMask)};
            return {};
        };
        {
            std::shared_lock lock(mmu->mutex);
            const auto result = lookup(false);
            if (result.status != WA_ERR_AGAIN) return result;
        }
        std::unique_lock lock(mmu->mutex);
        return lookup(true);
    } catch (const std::bad_alloc&) {
        return {WA_ERR_NOMEM, address};
    } catch (...) {
        return {WA_ERR_INTERNAL, address};
    }
}

void PublishFileTemplates(wa_softmmu_t* mmu, uint64_t address, size_t length) noexcept {
    std::lock_guard lock(mmu->mutex);
    const auto range = Pages(address, length);
    for (auto page = range.first; page < range.end; ++page) {
        auto* entry = mmu->Find(page);
        if (entry && entry->state == WA_PAGE_PRIVATE_RW && entry->cow) {
            entry->state = WA_PAGE_SHARED_COW;
            mmu->Invalidate({page, page + 1});
            ++mmu->stats.shared_pages_mapped;
        }
    }
}

void Unmap(wa_softmmu_t* mmu, uint64_t address, size_t length) noexcept {
    std::lock_guard lock(mmu->mutex);
    const auto range = Pages(address, length);
    mmu->Invalidate(range);
    for (auto page = range.first; page < range.end; ++page) {
        if (auto* entry = mmu->Find(page)) {
            mmu->InvalidateCode(*entry);
            mmu->stats.shared_pages_mapped -= entry->IsShared();
            *entry = {};
        }
    }
}

} // namespace wa::softmmu
