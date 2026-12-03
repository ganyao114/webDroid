#include "bionic_internal.h"
#include "softmmu_internal.h"

#include <algorithm>
#include <array>
#include <barrier>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <thread>
#include <unistd.h>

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

void TestAccessInvalidationAndLogWrites() {
    using namespace wa::fd;
    constexpr std::string_view path = "/tmp/access-probe";
    constexpr std::string_view unaffected = "/tmp/access-probe-other";
    PathAccessCache cache;
    cache.remember(unaffected, F_OK, cache.lookup(unaffected, F_OK).generation, 0, 1);
    const auto table = create_posix_table();
    char filename[] = "wa-worker-log-XXXXXX";
    const auto backing = mkstemp(filename);
    CHECK(backing >= 0 && unlink(filename) == 0 && fcntl(backing, F_SETFL, O_APPEND) == 0);
    const auto log = adopt_posix(table.get(), backing, WA_O_RDWR | WA_O_APPEND);
    CHECK(log >= 0);
    const auto event = wa_kern_fd_table_eventfd(table.get(), 0, WA_O_NONBLOCK);
    CHECK(event >= 0);

    std::barrier turn(static_cast<ptrdiff_t>(kWorkers + 1));
    std::array<std::thread, kWorkers> writers;
    for (size_t worker = 0; worker < writers.size(); ++worker) {
        writers[worker] = std::thread([&, worker] {
            for (size_t round = 0; round < kRounds; ++round) {
                const auto previous = cache.lookup(path, F_OK);
                turn.arrive_and_wait();
                // Probe while the owner can invalidate and publish a new result.
                for (int probe = 0; probe < 8; ++probe) (void)cache.lookup(path, F_OK);
                const uint64_t message = round * kWorkers + worker;
                const uint64_t signal = 1;
                CHECK(wa_kern_fd_table_write(table.get(), log, &message, sizeof(message)) == sizeof(message));
                CHECK(wa_kern_fd_table_write(table.get(), event, &signal, sizeof(signal)) == sizeof(signal));
                turn.arrive_and_wait();
                const int error = round & 1 ? ENOENT : 0;
                cache.remember(path, F_OK, previous.generation, error ? 0 : ENOENT);
                CHECK(cache.lookup(path, F_OK).error == error);
                CHECK(cache.lookup(unaffected, F_OK, 1).error == 0);
                CHECK(!cache.lookup(unaffected, F_OK, 2).error);
                turn.arrive_and_wait();
            }
        });
    }
    for (size_t round = 0; round < kRounds; ++round) {
        turn.arrive_and_wait();
        cache.invalidate(path);
        const auto probe = cache.lookup(path, F_OK);
        CHECK(!probe.error);
        cache.remember(path, F_OK, probe.generation, round & 1 ? ENOENT : 0);
        turn.arrive_and_wait();
        turn.arrive_and_wait();
    }
    for (auto& thread : writers) thread.join();

    uint64_t signals = 0;
    CHECK(wa_kern_fd_table_read(table.get(), event, &signals, sizeof(signals)) == sizeof(signals));
    CHECK(signals == kWorkers * kRounds);
    std::array<uint64_t, kWorkers * kRounds> messages;
    CHECK(wa_kern_fd_table_pread(table.get(), log, messages.data(), sizeof(messages), 0) == sizeof(messages));
    std::ranges::sort(messages);
    for (size_t index = 0; index < messages.size(); ++index) CHECK(messages[index] == index);
}

void TestMemfsWriteback() {
    using wa::fd::MemfsFile;
    struct stat info{};
    info.st_mode = S_IFREG | 0600;
    info.st_blksize = 4096;
    MemfsFile append(info), sequential(info);
    constexpr auto capacity = kWorkers * kRounds * sizeof(uint64_t);
    CHECK(append.reserve(capacity, true).size() == capacity);
    CHECK(sequential.reserve(capacity, true).size() == capacity);
    MemfsFile::Cursor shared{.flags = O_RDWR}, read_only{.flags = O_RDONLY};
    const auto drain = [](MemfsFile& file, auto& destination) {
        std::lock_guard lock(file.mutex);
        const auto pending = file.pending();
        if (!pending.bytes.empty()) {
            std::memcpy(reinterpret_cast<uint8_t*>(destination.data()) + pending.offset,
                        pending.bytes.data(), pending.bytes.size());
            file.published();
        }
    };

    std::barrier turn(static_cast<ptrdiff_t>(kWorkers + 1));
    std::array<std::atomic<int64_t>, kWorkers> offsets{};
    std::array<std::thread, kWorkers> writers;
    for (size_t worker = 0; worker < writers.size(); ++worker) {
        writers[worker] = std::thread([&, worker] {
            MemfsFile::Cursor writer{.flags = O_WRONLY | O_APPEND}, reader{.flags = O_RDONLY};
            for (size_t round = 0; round < kRounds; ++round) {
                const auto previous = append.seek(writer, 0, SEEK_CUR);
                CHECK(append.seek(reader, 0, SEEK_END) == 0);
                turn.arrive_and_wait();
                uint64_t message = round * kWorkers + worker;
                CHECK(append.transfer(writer, &message, sizeof(message), true, -1) == sizeof(message));
                CHECK(sequential.transfer(shared, &message, sizeof(message), true, -1) == sizeof(message));
                const auto end = append.seek(writer, 0, SEEK_CUR);
                CHECK(end >= sizeof(message) && end <= kWorkers * sizeof(message));
                CHECK(append.seek(reader, 0, SEEK_END) >= end);
                struct stat observed{};
                CHECK(append.stat(reader, observed) == 0 && observed.st_size >= end);
                offsets[worker].store(end - sizeof(message), std::memory_order_release);
                turn.arrive_and_wait();
                const auto peer = (worker + 1) % kWorkers;
                uint64_t readback = UINT64_MAX;
                const auto offset = offsets[peer].load(std::memory_order_acquire);
                CHECK(append.transfer(reader, &readback, sizeof(readback), false, offset) == sizeof(readback));
                CHECK(readback == round * kWorkers + peer);
                turn.arrive_and_wait();
                turn.arrive_and_wait();
                // Truncation updates size without changing this open's cursor.
                CHECK(append.seek(writer, 0, SEEK_CUR) == end);
                if (!round) CHECK(previous == 0);
            }
        });
    }
    std::array<uint64_t, kWorkers> batch;
    std::array<uint64_t, kWorkers * kRounds> history;
    for (size_t round = 0; round < kRounds; ++round) {
        turn.arrive_and_wait();
        drain(append, batch);
        drain(sequential, history);
        turn.arrive_and_wait();
        drain(append, batch);
        std::ranges::sort(batch);
        for (size_t worker = 0; worker < kWorkers; ++worker) CHECK(batch[worker] == round * kWorkers + worker);
        turn.arrive_and_wait();
        {
            std::lock_guard lock(append.mutex);
            append.refresh(0, info.st_mode, 1, 2, 3);
        }
        turn.arrive_and_wait();
    }
    for (auto& writer : writers) writer.join();
    drain(sequential, history);
    std::ranges::sort(history);
    for (size_t i = 0; i < history.size(); ++i) CHECK(history[i] == i);
    CHECK(sequential.seek(shared, 0, SEEK_CUR) == capacity);
    CHECK(sequential.seek(read_only, 0, SEEK_END) == capacity);
    uint8_t byte = 7;
    CHECK(!sequential.transfer(shared, &byte, 1, true, -1));
    CHECK(sequential.seek(shared, 0, SEEK_CUR) == capacity && !sequential.dirty());
    CHECK(sequential.transfer(read_only, &byte, 1, true, -1) == WA_ERR_BADF);
    shared.closed = true;
    CHECK(sequential.transfer(shared, &byte, 1, true, -1) == WA_ERR_BADF);

    constexpr int64_t start = 3 * 1024 * 1024;
    append.refresh(start + 1, info.st_mode, 1, 2, 3);
    append.reserve(1, false, start).front() = 29;
    CHECK(append.seek(read_only, -1, SEEK_END) == start);
    CHECK(!append.transfer(read_only, &byte, 1, false, start - 1));
    CHECK(append.transfer(read_only, &byte, 1, false, -1) == 1 && byte == 29);
    CHECK(append.seek(read_only, 0, SEEK_CUR) == start + 1);
}

} // namespace

int main() {
    TestMemfsWriteback();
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
    TestAccessInvalidationAndLogWrites();
    std::puts("PASS concurrent access cache invalidation and log writes");
}
