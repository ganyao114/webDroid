#include "kernel_internal.h"
#include "wasmandroid/jit_registry.h"
#include "wasmandroid/libkern_fd.h"

#include <algorithm>
#include <array>
#include <cstring>

#define M0_EXPORT(name) extern "C" __attribute__((export_name(#name)))

namespace {

constexpr uint32_t kThreads = 4;
constexpr int32_t kTimeoutMs = 5000;
constexpr uint64_t kEventTag = 0x0102030405060708;
constexpr uint64_t kPipeTag = 0x090a0b0c0d0e0f10;
constexpr uint64_t kEventValue = 37;
constexpr char kPipePayload[] = "M0 pipe";
constexpr char kPath[] = "/m0-opfs-state.bin";
constexpr std::array<uint8_t, 10> kFilePayload = {'W', 'A', 0, 0x82, 'O', 'P', 'F', 'S', 1, 0xff};
constexpr int64_t kFileOffset = 7;
constexpr int64_t kFileSize = 24;
constexpr uint32_t kBinderRequest = 0x4d30;
constexpr uint32_t kBinderReply = 0x4d31;

constinit uint32_t arrived, contended, done, lock_word, condition_wakes, lock_waits;
constinit uint32_t increments, marker;
constinit uint32_t epoll_armed, epoll_delay;
constinit int32_t epfd = -1, eventfd = -1, pipefd[2] = {-1, -1};

void signal_increment(uint32_t& word) {
    wa::atomic(word).fetch_add(1, std::memory_order_release);
    wa_futex_wake(&word, UINT32_MAX);
}

bool wait_for(uint32_t& word, uint32_t n) {
    const wa::Deadline deadline(kTimeoutMs);
    uint32_t observed;
    while ((observed = wa::atomic(word).load(std::memory_order_acquire)) < n) {
        const int64_t remaining = deadline.remaining();
        if (!remaining) return false;
        if (wa_futex_wait(&word, observed, remaining) == WA_OK) {
            wa::atomic(condition_wakes).fetch_add(1, std::memory_order_relaxed);
        }
    }
    return true;
}

bool lock_counter() {
    const wa::Deadline deadline(kTimeoutMs);
    while (wa::atomic(lock_word).exchange(1, std::memory_order_acquire)) {
        const int64_t remaining = deadline.remaining();
        if (!remaining) return false;
        wa::atomic(lock_waits).fetch_add(1, std::memory_order_relaxed);
        wa_futex_wait(&lock_word, 1, remaining);
    }
    return true;
}

void unlock_counter() {
    wa::atomic(lock_word).store(0, std::memory_order_release);
    wa_futex_wake(&lock_word, 1);
}

int32_t verify_file(int32_t fd) {
    wa_stat_t st{};
    if (wa_vfs_fstat(fd, &st) != WA_OK || st.size != kFileSize || st.mtime_ns <= 0 ||
        (st.mode & 0170000) != 0100000) {
        return -101;
    }
    std::array<uint8_t, kFileSize> expected{};
    std::memcpy(expected.data() + kFileOffset, kFilePayload.data(), kFilePayload.size());
    std::array<uint8_t, kFileSize + 1> readback{};
    if (wa_vfs_pread(fd, readback.data(), readback.size(), 0) != kFileSize ||
        std::memcmp(readback.data(), expected.data(), kFileSize)) {
        return -102;
    }
    return kFileSize;
}

}  // namespace

M0_EXPORT(m0_contend) int32_t m0_contend(uint32_t role, uint32_t iterations) {
    if (role >= kThreads || !iterations) return -1;
    if (role == 0) wa::atomic(lock_word).store(1, std::memory_order_relaxed);
    signal_increment(arrived);
    if (!wait_for(arrived, kThreads)) return -2;
    if (role == 0) {
        if (!wait_for(contended, kThreads - 1)) {
            unlock_counter();
            return -3;
        }
    } else {
        if (!wa::atomic(lock_word).load(std::memory_order_relaxed)) return -4;
        signal_increment(contended);
        if (!lock_counter()) return -5;
    }
    for (uint32_t i = 0; i < iterations; ++i) {
        if (i != 0 && !lock_counter()) return -6;
        // This deliberate load/store pair needs the futex lock for correctness.
        auto count = wa::atomic(increments);
        count.store(count.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
        unlock_counter();
    }
    signal_increment(done);
    if (!wait_for(done, kThreads)) return -7;
    return iterations;
}

M0_EXPORT(m0_counter) uint32_t m0_counter() {
    return wa::atomic(increments).load(std::memory_order_acquire);
}

M0_EXPORT(m0_condition_wakes) uint32_t m0_condition_wakes() {
    return wa::atomic(condition_wakes).load(std::memory_order_relaxed);
}

M0_EXPORT(m0_lock_waits) uint32_t m0_lock_waits() {
    return wa::atomic(lock_waits).load(std::memory_order_relaxed);
}

M0_EXPORT(m0_epoll_setup) int32_t m0_epoll_setup() {
    epfd = wa_epoll_create(0);
    eventfd = wa_eventfd(0, 0);
    if (epfd < 0 || eventfd < 0 || wa_pipe(pipefd) < 0) return -1;
    const wa_epoll_event_t event_watch{WA_EPOLLIN, 0, kEventTag};
    const wa_epoll_event_t pipe_watch{WA_EPOLLIN, 0, kPipeTag};
    if (wa_epoll_ctl(epfd, WA_EPOLL_CTL_ADD, eventfd, &event_watch) != WA_OK ||
        wa_epoll_ctl(epfd, WA_EPOLL_CTL_ADD, pipefd[0], &pipe_watch) != WA_OK) return -2;
    return WA_OK;
}

M0_EXPORT(m0_epoll_receive) int32_t m0_epoll_receive() {
    std::array<wa_epoll_event_t, 2> events{};
    if (wa_epoll_wait(epfd, events.data(), events.size(), 12) != 0) return -3;
    signal_increment(epoll_armed);
    int32_t seen = 0;
    while (seen != 3) {
        const int32_t count = wa_epoll_wait(epfd, events.data(), events.size(), kTimeoutMs);
        if (count <= 0) return -4;
        for (int32_t i = 0; i < count; ++i) {
            if (events[i].events != WA_EPOLLIN || events[i]._pad != 0) return -5;
            if (events[i].data == kEventTag && !(seen & 1)) {
                uint64_t value = 0;
                if (wa_vfs_read(eventfd, &value, sizeof(value)) != sizeof(value) ||
                    value != kEventValue) return -6;
                seen |= 1;
            } else if (events[i].data == kPipeTag && !(seen & 2)) {
                char bytes[sizeof(kPipePayload)]{};
                if (wa_vfs_read(pipefd[0], bytes, sizeof(bytes)) != sizeof(bytes) ||
                    std::memcmp(bytes, kPipePayload, sizeof(bytes))) return -7;
                seen |= 2;
            } else {
                return -8;
            }
        }
    }
    return seen;
}

M0_EXPORT(m0_epoll_send) int32_t m0_epoll_send() {
    if (!wait_for(epoll_armed, 1)) return -1;
    // Give the receiver a quiet interval in epoll before triggering readiness.
    if (wa_futex_wait(&epoll_delay, 0, 25'000'000) != WA_ERR_TIMEDOUT) return -2;
    if (wa_vfs_write(eventfd, &kEventValue, sizeof(kEventValue)) != sizeof(kEventValue) ||
        wa_vfs_write(pipefd[1], kPipePayload, sizeof(kPipePayload)) != sizeof(kPipePayload)) return -3;
    return sizeof(kEventValue) + sizeof(kPipePayload);
}

M0_EXPORT(m0_epoll_close) int32_t m0_epoll_close() {
    int32_t result = WA_OK;
    for (const int32_t fd : {epfd, eventfd, pipefd[0], pipefd[1]}) {
        if (wa_vfs_close(fd) != WA_OK) result = WA_ERR_BADF;
    }
    return result;
}

namespace {

constexpr uint64_t kMutex = 0x2'0000'0030, kCond = kMutex + 8, kRwlock = kMutex + 16;
constexpr uint64_t kSem = kMutex + 24, kBarrier = kMutex + 32, kFutex = kMutex + 40;
constexpr int64_t kWaitNs = 2'000'000'000;
constexpr uint32_t kRounds = 96;
constinit uint32_t sync_arrivals, sync_total, sync_writes, sync_leaders, sync_awake, sync_word;

constexpr size_t kEventFds = 132, kPipes = 17, kEpolls = 9;
constexpr size_t kFds = kEventFds + 2 * kPipes + kEpolls;
constinit std::array<std::array<int32_t, kFds>, kThreads> scale_fds{};
constinit int32_t scale_epoll = -1;

constinit int32_t timer_fd = -1, external_fd = -1;
constinit uint32_t polling, timer_seen;
constinit uint64_t external_value;

constexpr uint32_t kJitUnits = 6144;
constinit void* jit_region = nullptr;
constinit int32_t jit_slots[kJitUnits];

uint64_t unit_key(uint32_t id) {
    return id ? UINT64_MAX - uint64_t{id - 1} * 16 : 0;
}

}  // namespace

M0_EXPORT(m0_ui_guard) int32_t m0_ui_guard() {
    uint32_t word = 0;
    if (!wa_kern_is_ui_thread() || wa_futex_wait(&word, 0, -1) != WA_ERR_AGAIN ||
        wa_futex_wait(&word, 0, 0) != WA_ERR_TIMEDOUT) return -1;
    const auto epoll = wa_epoll_create(0);
    wa_epoll_event_t event{};
    if (epoll < 0 || wa_epoll_wait(epoll, &event, 1, -1) != WA_ERR_AGAIN ||
        wa_epoll_wait(epoll, &event, 1, 0) != 0 || wa_vfs_close(epoll) != WA_OK) return -2;

    wa_kern_wait_t wait{};
    if (wa_kern_futex_wait_word(kFutex, &word, 0, -1, &wait) != WA_ERR_AGAIN || !wait._state ||
        wa_kern_futex_requeue(kFutex, kFutex + 4, 0, 1) != 1 ||
        wa_kern_futex_wake(kFutex, 1) != 0 || wa_kern_futex_wake(kFutex + 4, 1) != 1 ||
        wa_kern_wait_resume(&wait) != WA_OK) return -3;
    return WA_OK;
}

M0_EXPORT(m0_sync_setup) int32_t m0_sync_setup() {
    if (wa_kern_sem_init(kSem, 2) != WA_OK) return -1;
    return wa_kern_barrier_init(kBarrier, kThreads);
}

M0_EXPORT(m0_sync_stress) int32_t m0_sync_stress(uint32_t role) {
    const uint64_t owner = role + 1;
    if (wa_kern_is_ui_thread() || role >= kThreads) return -1;
    if (role == 0 && !wait_for(sync_arrivals, kThreads - 1)) return -2;
    if (wa_kern_mutex_lock(kMutex, owner, WA_KERN_MUTEX_NORMAL, kWaitNs, nullptr) != WA_OK) return -3;
    if (role == 0) {
        if (wa_kern_cond_signal(kCond) != 1 || wa_kern_cond_broadcast(kCond) != kThreads - 2) return -4;
    } else {
        signal_increment(sync_arrivals);
        if (wa_kern_cond_wait(kCond, kMutex, owner, kWaitNs, nullptr) != WA_OK) return -5;
    }
    if (wa_kern_mutex_unlock(kMutex, owner) != WA_OK) return -6;

    for (uint32_t i = 0; i < kRounds; ++i) {
        if (wa_kern_mutex_lock(kMutex, owner, WA_KERN_MUTEX_NORMAL, kWaitNs, nullptr) != WA_OK) return -7;
        ++sync_total;
        if (wa_kern_mutex_unlock(kMutex, owner) != WA_OK) return -8;
        if (wa_kern_sem_wait(kSem, kWaitNs, nullptr) != WA_OK) return -9;
        if (role < 2) {
            if (wa_kern_rwlock_wrlock(kRwlock, owner, kWaitNs, nullptr) != WA_OK) return -10;
            ++sync_writes;
            if (wa_kern_rwlock_unlock(kRwlock, owner) != WA_OK) return -11;
        } else {
            if (wa_kern_rwlock_rdlock(kRwlock, kWaitNs, nullptr) != WA_OK || sync_writes > 2 * (i + 1) ||
                wa_kern_rwlock_unlock(kRwlock, 0) != WA_OK) return -12;
        }
        if (wa_kern_sem_post(kSem) != WA_OK) return -13;
        const auto status = wa_kern_barrier_wait(kBarrier, nullptr);
        if (status == WA_KERN_BARRIER_SERIAL_THREAD) {
            wa::atomic(sync_leaders).fetch_add(1, std::memory_order_relaxed);
        } else if (status != WA_OK) {
            return -14;
        }
    }
    if (role == 0) {
        const auto deadline = wa::deadline_ns(kWaitNs);
        uint32_t count = 0;
        while (count < kThreads - 1 && wa::remaining_ns(deadline)) {
            count += wa_kern_futex_wake(kFutex, 1);
            if (count < kThreads - 1) wa_futex_wait(&sync_word, 0, 100'000);
        }
        if (count != kThreads - 1) return -15;
    } else {
        if (wa_kern_futex_wait_word(kFutex, &sync_word, 0, kWaitNs, nullptr) != WA_OK) return -16;
        wa::atomic(sync_awake).fetch_add(1, std::memory_order_relaxed);
    }
    return kRounds;
}

M0_EXPORT(m0_sync_finish) int32_t m0_sync_finish() {
    if (sync_total != kThreads * kRounds || sync_writes != 2 * kRounds || sync_leaders != kRounds ||
        sync_awake != kThreads - 1) return -1;
    if (wa_kern_mutex_trylock(kMutex, 1, WA_KERN_MUTEX_NORMAL) != WA_OK) return -2;
    const int64_t start = wa::clock_ns(1);
    if (wa_kern_cond_wait(kCond, kMutex, 1, 3'000'000, nullptr) != WA_ERR_TIMEDOUT ||
        wa::clock_ns(1) - start < 3'000'000 || wa_kern_mutex_unlock(kMutex, 1) != WA_OK) return -3;
    if (wa_kern_barrier_destroy(kBarrier) != WA_OK || wa_kern_sem_destroy(kSem) != WA_OK ||
        wa_kern_rwlock_destroy(kRwlock) != WA_OK || wa_kern_cond_destroy(kCond) != WA_OK ||
        wa_kern_mutex_destroy(kMutex) != WA_OK) return -4;
    return sync_total;
}

M0_EXPORT(m0_fd_scale_setup) int32_t m0_fd_scale_setup() {
    scale_epoll = wa_epoll_create(0);
    return scale_epoll < 0 ? scale_epoll : WA_OK;
}

M0_EXPORT(m0_fd_scale_open) int32_t m0_fd_scale_open(uint32_t role) {
    if (role >= kThreads) return -1;
    auto& fds = scale_fds[role];
    for (size_t i = 0; i < kEventFds; ++i) {
        fds[i] = wa_eventfd(1, WA_O_NONBLOCK);
        const wa_epoll_event_t event{WA_EPOLLIN, 0, role * kEventFds + i};
        if (fds[i] < 0 || wa_epoll_ctl(scale_epoll, WA_EPOLL_CTL_ADD, fds[i], &event) != WA_OK) return -2;
    }
    for (size_t i = 0; i < kPipes; ++i) {
        if (wa_pipe(fds.data() + kEventFds + 2 * i) != WA_OK) return -3;
    }
    for (size_t i = kFds - kEpolls; i < kFds; ++i) {
        fds[i] = wa_epoll_create(WA_O_CLOEXEC);
        if (fds[i] < 0) return -4;
    }
    return kFds;
}

M0_EXPORT(m0_fd_scale_finish) int32_t m0_fd_scale_finish() {
    std::array<wa_epoll_event_t, kThreads * kEventFds> events;
    if (wa_epoll_wait(scale_epoll, events.data(), events.size(), 0) != events.size()) return -1;
    std::sort(events.begin(), events.end(), [](const auto& a, const auto& b) { return a.data < b.data; });
    for (size_t i = 0; i < events.size(); ++i) {
        if (events[i].data != i || events[i].events != WA_EPOLLIN) return -2;
    }
    for (const auto& fds : scale_fds) {
        for (const auto fd : fds) if (wa_vfs_close(fd) != WA_OK) return -3;
    }
    return events.size();
}

M0_EXPORT(m0_poll_sources_setup) int32_t m0_poll_sources_setup() {
    timer_fd = wa_timerfd_create(WA_TFD_CLOCK_MONOTONIC, WA_O_NONBLOCK);
    const wa_kern_external_ops_t ops{
        .read = [](void* context, void* buffer, size_t count) -> int64_t {
            if (count < sizeof(uint64_t)) return WA_ERR_INVALID;
            const auto value = wa::atomic(*static_cast<uint64_t*>(context)).exchange(0);
            if (!value) return WA_ERR_AGAIN;
            std::memcpy(buffer, &value, sizeof(value));
            return sizeof(value);
        },
    };
    external_fd = wa_kern_fd_register_external(&ops, &external_value, WA_O_NONBLOCK);
    const wa_epoll_event_t timer{WA_EPOLLIN, 0, 1}, external{WA_EPOLLIN, 0, 2};
    if (timer_fd < 0 || external_fd < 0 ||
        wa_epoll_ctl(scale_epoll, WA_EPOLL_CTL_ADD, timer_fd, &timer) != WA_OK ||
        wa_epoll_ctl(scale_epoll, WA_EPOLL_CTL_ADD, external_fd, &external) != WA_OK) return -1;
    return WA_OK;
}

M0_EXPORT(m0_poll_sources_wait) int32_t m0_poll_sources_wait() {
    signal_increment(polling);
    wa_epoll_event_t event{};
    uint64_t value = 0;
    if (wa_epoll_wait(scale_epoll, &event, 1, 1000) != 1 || event.data != 1 || event.events != WA_EPOLLIN ||
        wa_vfs_read(timer_fd, &value, sizeof(value)) != sizeof(value) || value != 1) return -1;
    signal_increment(timer_seen);
    if (wa_epoll_wait(scale_epoll, &event, 1, 1000) != 1 || event.data != 2 || event.events != WA_EPOLLIN ||
        wa_vfs_read(external_fd, &value, sizeof(value)) != sizeof(value) || value != 71) return -2;
    return WA_OK;
}

M0_EXPORT(m0_poll_sources_signal) int32_t m0_poll_sources_signal() {
    if (!wait_for(polling, 1)) return -1;
    const wa_timerfd_time_t scheduled{0, 12'000'000};
    if (wa_timerfd_settime(timer_fd, 0, &scheduled, nullptr) != WA_OK || !wait_for(timer_seen, 1)) return -2;
    wa::atomic(external_value).store(71);
    return wa_kern_fd_notify(external_fd, WA_EPOLLIN);
}

M0_EXPORT(m0_poll_sources_close) int32_t m0_poll_sources_close() {
    for (const auto fd : {timer_fd, external_fd, scale_epoll}) {
        if (wa_vfs_close(fd) != WA_OK) return -1;
    }
    return WA_OK;
}

M0_EXPORT(m0_jit_scale_setup) int32_t m0_jit_scale_setup() {
    jit_region = wa_jit_registry_create(8192);
    return jit_region ? WA_OK : WA_ERR_NOMEM;
}

M0_EXPORT(m0_jit_scale_worker) int32_t m0_jit_scale_worker(uint32_t role) {
    if (role >= kThreads || wa_jit_registry_reserve(jit_region, 0, 0) != 0) return -1;
    for (uint32_t id = role; id < kJitUnits; id += kThreads) {
        const auto slot = wa_jit_registry_reserve(jit_region, unit_key(id), id);
        if (slot < 0 || wa_jit_registry_reserve(jit_region, unit_key(id), id + 1) != WA_ERR_EXIST ||
            wa_jit_registry_publish(jit_region, slot, id / 32, id) != WA_OK) return -2;
        jit_slots[id] = slot;
        wa_jit_slot_entry_t entry{};
        if (wa_jit_registry_lookup(jit_region, unit_key(id), &entry) != slot || entry.code_hash != id ||
            entry.export_idx != id || entry.state != WA_JIT_SLOT_READY) return -3;
    }
    return kJitUnits / kThreads;
}

M0_EXPORT(m0_jit_scale_finish) int32_t m0_jit_scale_finish() {
    wa_jit_registry_header_t stats{};
    if (wa_jit_registry_stats(jit_region, &stats) != WA_OK || stats.next_slot != kJitUnits ||
        stats.published_chunks != kJitUnits / 32) return -1;
    const wa_jit_chunk_binding_t bindings[] = {{0, 0}, {static_cast<uint32_t>(jit_slots[1]), 1}};
    if (wa_jit_registry_publish_chunk(jit_region, 0, bindings, 2) != WA_OK ||
        wa_jit_registry_publish_chunk(jit_region, 1, bindings, 2) != WA_ERR_EXIST) return -2;
    std::sort(std::begin(jit_slots), std::end(jit_slots));
    for (uint32_t i = 0; i < kJitUnits; ++i) if (jit_slots[i] != i) return -3;
    wa_jit_registry_destroy(jit_region);
    jit_region = nullptr;
    return kJitUnits;
}

M0_EXPORT(m0_opfs_write) int32_t m0_opfs_write() {
    const int32_t fd = wa_vfs_open(kPath, WA_O_CREAT | WA_O_RDWR | WA_O_TRUNC, 0600);
    if (fd < 0) return fd;
    int32_t result;
    std::array<uint8_t, kFilePayload.size()> readback{};
    if (wa_vfs_pwrite(fd, kFilePayload.data(), kFilePayload.size(), kFileOffset) !=
            kFilePayload.size() ||
        wa_vfs_pwrite(fd, kFilePayload.data(), kFilePayload.size(), 64) != kFilePayload.size()) {
        result = -103;
    } else if (wa_vfs_pread(fd, readback.data(), readback.size(), kFileOffset) != readback.size() ||
               readback != kFilePayload) {
        result = -104;
    } else if (wa_vfs_ftruncate(fd, kFileSize) != WA_OK || wa_vfs_fsync(fd) != WA_OK) {
        result = -105;
    } else {
        result = verify_file(fd);
    }
    const int32_t close = wa_vfs_close(fd);
    return result < 0 ? result : (close == WA_OK ? result : close);
}

M0_EXPORT(m0_opfs_read) int32_t m0_opfs_read() {
    const int32_t fd = wa_vfs_open(kPath, WA_O_RDONLY, 0);
    if (fd < 0) return fd;
    const int32_t result = verify_file(fd);
    const int32_t close = wa_vfs_close(fd);
    return result < 0 ? result : (close == WA_OK ? result : close);
}

M0_EXPORT(m0_flock_open) int32_t m0_flock_open() {
    return wa_vfs_open(kPath, WA_O_RDWR, 0);
}

M0_EXPORT(m0_set_marker) void m0_set_marker(uint32_t value) {
    wa::atomic(marker).store(value, std::memory_order_release);
}

M0_EXPORT(m0_get_marker) uint32_t m0_get_marker() {
    return wa::atomic(marker).load(std::memory_order_acquire);
}

M0_EXPORT(m0_binder_ping) int32_t m0_binder_ping(wa_pid_t peer) {
    constexpr uint32_t txn = 0;
    std::array<uint8_t, 32> payload{}, reply{};
    for (size_t i = 0; i < payload.size(); ++i) {
        payload[i] = static_cast<uint8_t>(txn * 17 + i * 29 + (i >> 1));
    }
    const auto pid = wa_syscall(172, 0, 0, 0, 0, 0, 0);
    if (wa_binder_send(peer, txn, kBinderRequest, 1, payload.data(), payload.size()) != WA_OK) {
        return -1;
    }
    wa_binder_msg_t header{};
    if (wa_binder_recv(&header, reply.data(), reply.size(), kTimeoutMs) != WA_OK) return -2;
    if (header.src_pid != peer || header.dst_pid != pid || header.txn_id != txn ||
        header.code != kBinderReply || header.flags != 2 ||
        header.payload_len != reply.size() || reply != payload) return -3;
    return 1;
}

extern "C" int32_t wa_tier0(uint32_t slot, int32_t value) {
    if (slot == 0) return static_cast<uint32_t>(value) + 7;
    if (slot == 1) return static_cast<uint32_t>(value) * 3;
    return WA_ERR_NOSYS;
}
