#pragma once

#include "wasmandroid/softmmu_linker.h"

#include <array>
#include <memory>
#include <span>

namespace wa::softmmu {

inline constexpr uint64_t kAddressLimit = uint64_t{1} << 32;
inline constexpr uint64_t kArm64AddressLimit = uint64_t{1} << 48;
inline constexpr uint64_t AddressLimit(wa_guest_arch_t arch) {
    return arch == WA_ARCH_ARM64 ? kArm64AddressLimit : kAddressLimit;
}
struct alignas(uint64_t) PageBytes : std::array<uint8_t, WA_PAGE_SIZE> {};
struct Entry;

struct Access {
    int32_t status = WA_OK;
    uint64_t fault_address = 0;
    bool code_changed = false;
};

Access Read(wa_softmmu_t* mmu, uint64_t address, std::span<uint8_t> bytes,
            uint32_t permission = WA_PROT_READ) noexcept;
Access Write(wa_softmmu_t* mmu, uint64_t address, std::span<const uint8_t> bytes) noexcept;

#ifdef __EMSCRIPTEN__
// Two directories index lazily allocated slabs by the 20-bit guest page
// number. Leaf entries hold wrapping host-minus-guest offsets. Odd entries miss.
struct Iotlb {
    static constexpr unsigned kSlabBits = 10;
    static constexpr size_t kSlabEntries = 1u << kSlabBits;
    static constexpr size_t kSlabs = kAddressLimit / WA_PAGE_SIZE / kSlabEntries;
    explicit Iotlb(wa_softmmu_t* mmu);
    ~Iotlb();
    Iotlb(const Iotlb&) = delete;
    Iotlb& operator=(const Iotlb&) = delete;

    const uint32_t* ReadDirectory() const { return read_directory_.data(); }
    const uint32_t* WriteDirectory() const { return write_directory_.data(); }
    // Valid while the owning CPU holds the shared MMU lock. A miss has no side effects.
    uint8_t* Resident(uint64_t address, uint64_t size, bool write) const noexcept;

  private:
    friend struct ::wa_softmmu;
    friend class CpuAccess;
    // Invalidation takes place under the MMU's writer lock. Only this TLB's
    // CPU can populate it under the reader lock.
    void Invalidate(uint32_t first, uint32_t end) noexcept;
    void Set(uint32_t page, uint32_t offset, uint32_t permissions) noexcept;
    Iotlb* next = nullptr;

    wa_softmmu_t* mmu_;
    using Offsets = std::array<uint32_t, kSlabEntries>;
    struct Slab { Offsets read, write; };
    Offsets misses_;
    std::array<uint32_t, kSlabs> read_directory_, write_directory_;
    std::array<std::unique_ptr<Slab>, kSlabs> slabs_;
};
#endif

// Pin mappings while the CPU uses resident pages. A fault can temporarily
// drop the shared lock. Release the batch before a structural host call.
class CpuAccess {
  public:
    explicit CpuAccess(wa_softmmu_t* mmu);
    ~CpuAccess();
    CpuAccess(const CpuAccess&) = delete;
    CpuAccess& operator=(const CpuAccess&) = delete;

    Access Read(uint64_t address, std::span<uint8_t> bytes, uint32_t permission) noexcept;
    Access Write(uint64_t address, std::span<const uint8_t> bytes) noexcept;
    Access AtomicBytes(uint64_t address, size_t size, bool write, void* context,
                       void (*operation)(void*, uint8_t*)) noexcept;
    Access FutexWord(uint64_t address, const uint32_t*& word) noexcept;
    // A successful lookup pins the page until MappingEpoch changes or the batch ends.
    Access ExecutablePage(uint64_t address, const PageBytes*& page) noexcept;
    uint64_t MappingEpoch() const noexcept { return mapping_epoch_; }
    uint64_t CodeGeneration() const noexcept;
#ifdef __EMSCRIPTEN__
    void FillIotlb(Iotlb& tlb, uint64_t address, size_t size, uint32_t permissions,
                   bool resident_only = false) noexcept;
#endif

  private:
    template <typename Fault> Access WithWriter(Fault&& fault);
    template <typename Byte> Access Transfer(uint64_t address, std::span<Byte> bytes,
                                             uint32_t permission) noexcept;
    Entry* Translate(uint32_t page);

    wa_softmmu_t* mmu_;
    struct Translation {
        uint32_t page;
        Entry* entry;
    };
    std::array<Translation, 256> translations_;
    std::array<uint64_t, 4> valid_translations_{};
    uint64_t mapping_epoch_ = 0;
    PageBytes* writable_page_ = nullptr;
    uint64_t writable_base_ = 0;
    bool writable_page_readable_ = false;
};
bool PageResidency(const wa_softmmu_t* mmu, uint64_t address, std::span<uint8_t> pages);
int32_t Protect(wa_softmmu_t* mmu, uint64_t address, size_t bytes, uint32_t prot);

// ARM64 anonymous mappings above the 32-bit address space reserve intervals.
// Only written pages allocate backing storage.
enum class Placement { Hint, Fixed, FixedNoReplace };
int32_t MapSparse(wa_softmmu_t* mmu, uint64_t& address, uint64_t bytes, uint32_t prot,
                  Placement placement);
int32_t ProtectSparse(wa_softmmu_t* mmu, uint64_t address, uint64_t bytes, uint32_t prot);
int32_t UnmapSparse(wa_softmmu_t* mmu, uint64_t address, uint64_t bytes);
int32_t AdviseSparse(wa_softmmu_t* mmu, uint64_t address, uint64_t bytes, bool discard);

struct PageWindow {
    std::shared_ptr<const void> backing;
    std::span<const uint8_t> bytes;
};

// Pin executable bytes from the requested address to the end of its page.
// Callers serialize decoding with writes to writable executable mappings.
enum class UnitWindow { Standalone, JitEntry, JitAdjacent };
Access GetUnitWindow(wa_softmmu_t* mmu, uint64_t address, PageWindow& window,
                     UnitWindow mode = UnitWindow::Standalone, bool guest_writable = true) noexcept;

#ifdef __EMSCRIPTEN__
void InvalidateIotlb(wa_softmmu_t* mmu, uint64_t address, size_t length) noexcept;
#endif

// Convert the image's relocated and initialized data into a COW template.
void PublishFileTemplates(wa_softmmu_t* mmu, uint64_t address, size_t length) noexcept;
int32_t MapAnon(wa_softmmu_t* mmu, uint64_t address, size_t length, uint32_t prot,
                uint64_t* conflict = nullptr);
int32_t MapFileLazy(wa_softmmu_t* mmu, uint64_t address, size_t length, uint32_t prot,
                    uint32_t file_id, uint64_t offset, size_t valid, bool cow, bool read_ahead);
void Unmap(wa_softmmu_t* mmu, uint64_t address, size_t length) noexcept;

// Attach storage to an anonymous writable page. Aliases are confined to this MMU.
void CopySharedPage(wa_softmmu_t* mmu, PageBytes& out, const PageBytes& in);
int32_t SetPageBytes(wa_softmmu_t* mmu, uint64_t address, std::shared_ptr<PageBytes> bytes);

} // namespace wa::softmmu
