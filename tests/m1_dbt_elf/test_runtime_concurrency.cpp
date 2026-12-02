#include "bionic_internal.h"
#include "softmmu_internal.h"

#include <array>
#include <barrier>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <thread>

#define CHECK(expression)                                                                         \
    do {                                                                                          \
        if (!(expression)) {                                                                      \
            std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expression);                   \
            std::abort();                                                                         \
        }                                                                                         \
    } while (false)

namespace {

using namespace wa::softmmu;
constexpr size_t kWorkers = 8, kRounds = 200;
constexpr uint32_t kReadWrite = WA_PROT_READ | WA_PROT_WRITE;
constexpr uint64_t kResident = 0x10000, kCow = 0x20000, kCode = 0x30000, kRemap = 0x40000;

int64_t ReadPage(void*, uint32_t id, void* dst, size_t size, uint64_t) {
    std::memset(dst, id, size);
    return size;
}

} // namespace

int main() {
    const std::unique_ptr<wa_softmmu_t, decltype(&wa_softmmu_destroy)> mmu(
        wa_softmmu_create(ReadPage, nullptr), wa_softmmu_destroy);
    CHECK(mmu);
    wa_dbt dbt(WA_ARCH_ARM64, mmu.get());
    CHECK(dbt.sync_domain);
    CHECK(MapAnon(mmu.get(), kResident, WA_PAGE_SIZE, kReadWrite) == WA_OK);
    const uint8_t zero = 0;
    CHECK(wa_softmmu_write(mmu.get(), kResident, &zero, 1) == WA_OK);
    CHECK(MapFileLazy(mmu.get(), kCow, WA_PAGE_SIZE, kReadWrite, 0x71, 0, WA_PAGE_SIZE, true, false) == WA_OK);
    CHECK(MapFileLazy(mmu.get(), kCode, WA_PAGE_SIZE, WA_PROT_READ | WA_PROT_EXEC,
                      0x77, 0, WA_PAGE_SIZE, false, false) == WA_OK);
    const auto shared_key = wa::dbt::SyncKey(dbt, kResident);
    CHECK(wa_kern_mutex_trylock(shared_key, 1, WA_KERN_MUTEX_NORMAL) == WA_OK);
    const auto fds = dbt.bionic->fds.get();
    const auto event = wa_kern_fd_table_eventfd(fds, 0, WA_O_NONBLOCK);
    CHECK(event >= 0);

    std::barrier readers(static_cast<ptrdiff_t>(kWorkers));
    std::array<std::thread, kWorkers> threads;
    for (size_t worker = 0; worker < threads.size(); ++worker) {
        threads[worker] = std::thread([&, worker] {
            const uint8_t marker = worker + 1;
            const auto remap = kRemap + worker * WA_PAGE_SIZE;
            {
                CpuAccess cpu(mmu.get());
                // All eight batches must be able to hold a reader lock together.
                readers.arrive_and_wait();
                CHECK(cpu.Write(kResident + worker, {&marker, 1}).status == WA_OK);
                CHECK(cpu.Write(kCow + worker, {&marker, 1}).status == WA_OK);
                uint8_t value = 0;
                CHECK(cpu.Read(kCow + worker, {&value, 1}, WA_PROT_READ).status == WA_OK);
                CHECK(value == marker);
                const PageBytes* executable = nullptr;
                CHECK(cpu.ExecutablePage(kCode, executable).status == WA_OK);
                CHECK(executable && executable->front() == 0x77);
            }

            for (size_t round = 0; round < kRounds; ++round) {
                CHECK(MapAnon(mmu.get(), remap, WA_PAGE_SIZE, kReadWrite | WA_PROT_EXEC) == WA_OK);
                {
                    CpuAccess cpu(mmu.get());
                    uint8_t value = 0;
                    CHECK(cpu.Read(kResident + worker, {&value, 1}, WA_PROT_READ).status == WA_OK);
                    CHECK(value == marker);
                    CHECK(cpu.Write(remap, {&marker, 1}).status == WA_OK);
                }
                CHECK(Protect(mmu.get(), remap, WA_PAGE_SIZE, WA_PROT_READ | WA_PROT_EXEC) == WA_OK);
                PageWindow window;
                CHECK(GetUnitWindow(mmu.get(), remap, window).status == WA_OK);
                Unmap(mmu.get(), remap, WA_PAGE_SIZE);
                CHECK(window.bytes.front() == marker);

                const auto size = 8 + (round % 64) * 16;
                const auto address = dbt.heap.Allocate(dbt, size, 16, true);
                CHECK(address && dbt.heap.UsableSize(address) >= size);
                uint8_t value = marker;
                CHECK(wa_softmmu_read(mmu.get(), address, &value, 1) == WA_OK && value == 0);
                CHECK(wa_softmmu_write(mmu.get(), address, &marker, 1) == WA_OK);
                const auto bigger = size + WA_PAGE_SIZE;
                uint64_t replacement = 0;
                CHECK(dbt.heap.Reallocate(dbt, address, bigger, replacement) == WA_OK && replacement);
                CHECK(dbt.heap.UsableSize(replacement) >= bigger);
                CHECK(wa_softmmu_read(mmu.get(), replacement, &value, 1) == WA_OK && value == marker);
                CHECK(dbt.heap.Free(dbt, replacement, true));

                const auto copy = wa_kern_fd_table_fcntl(fds, event, WA_F_DUPFD_CLOEXEC, 100);
                CHECK(copy >= 100 && wa_kern_fd_table_fcntl(fds, copy, WA_F_GETFD, 0) == WA_FD_CLOEXEC);
                const auto descriptor = wa::fd::get(fds, copy);
                CHECK(wa::fd::set_status_flags(descriptor, WA_O_NONBLOCK) == WA_OK);
                const uint64_t one = 1;
                CHECK(wa_kern_fd_table_write(fds, copy, &one, sizeof(one)) == sizeof(one));
                CHECK(wa::fd::close(fds, copy, descriptor) == WA_OK);
            }

            uint64_t key;
            {
                wa_dbt other(WA_ARCH_ARM64, mmu.get());
                key = wa::dbt::SyncKey(other, kResident);
                CHECK(key != shared_key);
                CHECK(wa_kern_mutex_trylock(key, marker, WA_KERN_MUTEX_NORMAL) == WA_OK);
                CHECK(wa_kern_mutex_owner(key) == marker);
            }
            CHECK(wa_kern_mutex_owner(key) == 0);
            CHECK(wa_kern_mutex_owner(shared_key) == 1);
        });
    }
    for (auto& thread : threads) thread.join();
    uint64_t total = 0;
    CHECK(wa_kern_fd_table_read(fds, event, &total, sizeof(total)) == sizeof(total) && total == kWorkers * kRounds);
    CHECK(wa_kern_fd_table_close(fds, event) == WA_OK);
    wa_softmmu_stats_t stats{};
    wa_softmmu_get_stats(mmu.get(), &stats);
    CHECK(stats.cow_faults == 1 && stats.demand_file_faults == 2 && stats.shared_pages_mapped == 1);
    CHECK(dbt.heap.GetPageStats().heap_allocated == 0);
    CHECK(wa_kern_mutex_unlock(shared_key, 1) == WA_OK);
    std::puts("PASS eight concurrent SoftMMU, guest heap, and descriptor table workers");
}
