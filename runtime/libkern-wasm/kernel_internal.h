#pragma once

#include "wasmandroid/libkern.h"
#include "wasmandroid/libkern_sync.h"

#include <atomic>
#include <mutex>

#if defined(__EMSCRIPTEN__)
#define WA_IMPORT(name) __attribute__((import_module("wa"), import_name(#name)))
#endif

namespace wa {

template <typename T>
std::atomic_ref<T> atomic(T& word) {
    static_assert(std::atomic_ref<T>::is_always_lock_free);
    static_assert(alignof(T) >= std::atomic_ref<T>::required_alignment);
    return std::atomic_ref<T>(word);
}

class FutexMutex {
public:
    bool try_lock() {
        uint32_t unlocked = 0;
        return atomic(state_).compare_exchange_strong(unlocked, 1, std::memory_order_acquire);
    }

    void lock() {
        if (try_lock()) {
            return;
        }
        auto state = atomic(state_);
        while (state.exchange(2, std::memory_order_acquire) != 0) {
            wa_futex_wait(&state_, 2, -1);
        }
    }

    void unlock() {
        if (atomic(state_).exchange(0, std::memory_order_release) == 2) {
            wa_futex_wake(&state_, 1);
        }
    }

private:
    uint32_t state_ = 0;
};

// A writer reserves the lock before draining the existing readers. Only
// contended paths enter the futex, whose UI-thread guard avoids atomic waits.
class SharedMutex {
public:
    bool try_lock() {
        uint32_t unlocked = 0;
        return atomic(state_).compare_exchange_strong(unlocked, kWriter, std::memory_order_acquire);
    }

    void lock_shared() {
        auto state = atomic(state_);
        auto observed = state.load(std::memory_order_relaxed);
        for (;;) {
            if (!(observed & kWriter)) {
                if (state.compare_exchange_weak(observed, observed + 1, std::memory_order_acquire,
                                                std::memory_order_relaxed)) return;
            } else {
                wait(observed);
                observed = state.load(std::memory_order_relaxed);
            }
        }
    }

    void unlock_shared() {
        if (atomic(state_).fetch_sub(1, std::memory_order_release) == (kWriter | kWaiters | 1u))
            wa_futex_wake(&state_, INT32_MAX);
    }

    void lock() {
        auto state = atomic(state_);
        auto observed = state.load(std::memory_order_relaxed);
        for (;;) {
            if (!(observed & kWriter)) {
                if (state.compare_exchange_weak(observed, observed | kWriter, std::memory_order_acquire,
                                                std::memory_order_relaxed)) break;
            } else {
                wait(observed);
                observed = state.load(std::memory_order_relaxed);
            }
        }
        while (observed & kReaders) {
            wait(observed | kWriter);
            observed = state.load(std::memory_order_acquire);
        }
    }

    void unlock() {
        if (atomic(state_).exchange(0, std::memory_order_release) & kWaiters)
            wa_futex_wake(&state_, INT32_MAX);
    }

private:
    void wait(uint32_t observed) {
        if (wa_kern_is_ui_thread()) return;
        if (!(observed & kWaiters) &&
            !atomic(state_).compare_exchange_strong(observed, observed | kWaiters,
                                                     std::memory_order_relaxed)) return;
        wa_futex_wait(&state_, observed | kWaiters, -1);
    }

    static constexpr uint32_t kWriter = 1u << 31;
    static constexpr uint32_t kWaiters = 1u << 30;
    static constexpr uint32_t kReaders = kWaiters - 1;
    uint32_t state_ = 0;
};

inline bool lock_for_role(std::unique_lock<FutexMutex>& lock) {
    if (wa_kern_is_ui_thread()) {
        return lock.try_lock();
    }
    lock.lock();
    return true;
}

constexpr size_t kStripeCount = 64;

inline uint64_t hash_address(uint64_t key) {
    key = (key ^ (key >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
    key = (key ^ (key >> 27)) * UINT64_C(0x94d049bb133111eb);
    return key ^ (key >> 31);
}

constexpr int64_t kNsPerSecond = 1'000'000'000;
constexpr uint32_t kNonblock = 0x800;
constexpr uint32_t kCloexec = 0x80000;

int64_t clock_ns(int32_t linux_clock);
void notify_ui(uint64_t address);

inline int64_t deadline_ns(int64_t timeout_ns) {
    if (timeout_ns < 0) {
        return -1;
    }
    const int64_t now = clock_ns(1);
    return timeout_ns > INT64_MAX - now ? INT64_MAX : now + timeout_ns;
}

inline int64_t remaining_ns(int64_t deadline) {
    if (deadline < 0) {
        return -1;
    }
    const int64_t now = clock_ns(1);
    return deadline > now ? deadline - now : 0;
}

class Deadline {
public:
    explicit Deadline(int32_t timeout_ms)
        : end_(deadline_ns(int64_t{timeout_ms} * 1'000'000)) {}

    int64_t remaining() const {
        return remaining_ns(end_);
    }

private:
    int64_t end_;
};

bool is_event_fd(int32_t fd);
int32_t event_set_nonblock(int32_t fd, bool enabled);
int32_t event_get_flags(int32_t fd, uint32_t& flags);
int64_t event_positioned(int32_t fd, void* buf, size_t count, int64_t offset, bool write);
int32_t vfs_openat(int32_t dirfd, const char* path, uint32_t flags, uint32_t mode);
int32_t pipe2(int32_t pipefd[2], uint32_t flags);
int64_t event_read(int32_t fd, void* buf, size_t count);
int64_t event_write(int32_t fd, const void* buf, size_t count);
int32_t event_close(int32_t fd);
int32_t epoll_control(int32_t epfd, int32_t op, int32_t fd, int32_t backing_fd,
                      const wa_epoll_event_t* event);

}  // namespace wa

namespace wa::posix {
int32_t close(int32_t fd);
}
