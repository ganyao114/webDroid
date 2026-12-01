#include "binder_transport.h"
#include "fd_table.h"
#include "platform.h"
#include "wasmandroid/jit_registry.h"
#include "wasmandroid/libkern_fd.h"
#include "wasmandroid/libkern_sync.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <barrier>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <future>
#include <latch>
#include <memory>
#include <thread>
#include <unistd.h>
#include <vector>

#define CHECK(expression)                                                                         \
    do {                                                                                          \
        if (!(expression)) {                                                                      \
            std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expression);                   \
            std::abort();                                                                         \
        }                                                                                         \
    } while (false)

using namespace std::chrono_literals;

namespace {

void test_futex() {
    alignas(4) uint32_t word = 0;
    CHECK(wa_futex_wait(&word, 1, -1) == WA_ERR_AGAIN);
    CHECK(wa_futex_wait(&word, 0, 0) == WA_ERR_TIMEDOUT);
    CHECK(wa_futex_wait(&word, 0, 2'000'000) == WA_ERR_TIMEDOUT);
    CHECK(wa_futex_wait(nullptr, 0, 0) == WA_ERR_INVALID);

    std::latch starting(3);
    std::atomic<uint32_t> finished{0};
    std::array<std::jthread, 3> waiters;
    for (size_t i = 0; i < waiters.size(); ++i) {
        waiters[i] = std::jthread([&, i] {
            starting.count_down();
            CHECK(wa_futex_wait(&word, 0, i == 0 ? -1 : 2'000'000'000) == WA_OK);
            ++finished;
        });
    }
    starting.wait();
    CHECK(wa_futex_wake(&word, 0) == 0);
    const auto deadline = std::chrono::steady_clock::now() + 1s;
    int32_t notified = 0;
    while (!notified && std::chrono::steady_clock::now() < deadline) {
        notified = wa_futex_wake(&word, 1);
        std::this_thread::yield();
    }
    CHECK(notified == 1);
    while (!finished.load() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
    }
    CHECK(finished.load() == 1);
    while (notified < 3 && std::chrono::steady_clock::now() < deadline) {
        notified += wa_futex_wake(&word, UINT32_MAX);
        std::this_thread::yield();
    }
    CHECK(notified == 3);
    for (auto& waiter : waiters) waiter.join();
    CHECK(finished == 3 && word == 0);
}

std::atomic<uint64_t> last_wake{0};
std::atomic<uint32_t> wake_count{0};

void record_wake(uint64_t key) {
    last_wake.store(key, std::memory_order_relaxed);
    wake_count.fetch_add(1, std::memory_order_relaxed);
}

void test_cooperative_sync() {
    constexpr uint64_t mutex = 0x1'0000'0000, cond = mutex + 8, futex = mutex + 16;
    uint32_t word = 0;
    wa_kern_set_ui_thread(1);
    CHECK(wa_kern_is_ui_thread());
    std::jthread worker([&] { CHECK(!wa_kern_is_ui_thread()); });
    CHECK(wa_futex_wait(&word, 0, -1) == WA_ERR_AGAIN);
    CHECK(wa_futex_wait(&word, 0, 1'000'000'000) == WA_ERR_AGAIN);
    CHECK(wa_futex_wait(&word, 0, 0) == WA_ERR_TIMEDOUT);

    wa_kern_set_wake_callback(record_wake);
    constexpr auto recursive = WA_KERN_MUTEX_RECURSIVE;
    CHECK(wa_kern_mutex_trylock(mutex, 1, recursive) == WA_OK);
    CHECK(wa_kern_mutex_trylock(mutex, 1, recursive) == WA_OK);
    CHECK(wa_kern_mutex_unlock(mutex, 2) == WA_ERR_INVALID);
    CHECK(wa_kern_cond_wait(cond, mutex, 1, -1, nullptr) == WA_ERR_AGAIN);
    CHECK(wa_kern_mutex_trylock(mutex, 2, recursive) == WA_ERR_AGAIN);
    wa_kern_wait_t wait{};
    CHECK(wa_kern_cond_wait(cond, mutex, 1, -1, &wait) == WA_ERR_AGAIN && wait._state);
    CHECK(wa_kern_mutex_destroy(mutex) == WA_ERR_BUSY);
    CHECK(wa_kern_mutex_trylock(mutex, 2, recursive) == WA_OK);
    CHECK(wa_kern_cond_signal(cond) == 1 && wa_kern_cond_broadcast(cond) == 0);
    CHECK(wa_kern_wait_resume(&wait) == WA_ERR_AGAIN && wake_count == 0);
    CHECK(wa_kern_mutex_unlock(mutex, 2) == WA_OK);
    CHECK(wake_count == 1 && last_wake == cond);
    CHECK(wa_kern_mutex_trylock(mutex, 3, recursive) == WA_ERR_AGAIN);
    CHECK(wa_kern_wait_cancel(&wait) == WA_ERR_BUSY);
    CHECK(wa_kern_wait_resume(&wait) == WA_OK && !wait._state);
    CHECK(wa_kern_mutex_unlock(mutex, 1) == WA_OK && wa_kern_mutex_destroy(mutex) == WA_ERR_BUSY);
    CHECK(wa_kern_mutex_unlock(mutex, 1) == WA_OK && wa_kern_mutex_destroy(mutex) == WA_OK);

    wa_kern_wait_t moved{}, canceled{};
    CHECK(wa_kern_futex_wait_word(futex, &word, 1, -1, &wait) == WA_ERR_AGAIN && !wait._state);
    CHECK(wa_kern_futex_wait_word(futex, &word, 0, -1, &wait) == WA_ERR_AGAIN && wait._state);
    CHECK(wa_kern_futex_wait_word(futex, &word, 0, -1, &moved) == WA_ERR_AGAIN && moved._state);
    CHECK(wa_kern_futex_wait_word(futex, &word, 0, -1, &canceled) == WA_ERR_AGAIN);
    CHECK(wa_kern_futex_requeue(futex, futex + 4, 1, 2) == 3);
    CHECK(wa_kern_wait_resume(&wait) == WA_OK && wa_kern_wait_resume(&moved) == WA_ERR_AGAIN);
    CHECK(wa_kern_wait_cancel(&canceled) == WA_OK && !canceled._state);
    CHECK(wa_kern_futex_wake(futex, 10) == 0 && wa_kern_futex_wake(futex + 4, 10) == 1);
    CHECK(wa_kern_wait_resume(&moved) == WA_OK && wake_count == 3 && last_wake == futex);
    CHECK(wa_kern_cond_destroy(cond) == WA_OK);
    wa_kern_set_wake_callback(nullptr);
    wa_kern_set_ui_thread(0);
}

void test_sync_stress() {
    constexpr uint64_t mutex = 0xabcde'0000, cond = mutex + 8, rwlock = mutex + 16;
    constexpr uint64_t sem = mutex + 24, barrier = mutex + 32, futex = mutex + 40;
    constexpr int64_t timeout = 2'000'000'000;
    constexpr uint32_t threads = 8, rounds = 128;
    CHECK(wa_kern_sem_init(sem, 3) == WA_OK && wa_kern_barrier_init(barrier, threads) == WA_OK);
    uint32_t futex_word = 0, total = 0, rw_value = 0, cond_total = 0;
    std::atomic<uint32_t> active{0}, leaders{0}, about_to_wait{0};
    std::latch cond_registered(threads);
    std::array<std::jthread, threads> workers;
    for (uint32_t i = 0; i < threads; ++i) {
        workers[i] = std::jthread([&, i] {
            const uint64_t owner = i + 1;
            CHECK(wa_kern_mutex_lock(mutex, owner, WA_KERN_MUTEX_NORMAL, timeout, nullptr) == WA_OK);
            cond_registered.count_down();
            CHECK(wa_kern_cond_wait(cond, mutex, owner, timeout, nullptr) == WA_OK);
            ++cond_total;
            CHECK(wa_kern_mutex_unlock(mutex, owner) == WA_OK);

            for (uint32_t round = 0; round < rounds; ++round) {
                CHECK(wa_kern_mutex_lock(mutex, owner, WA_KERN_MUTEX_NORMAL, timeout, nullptr) == WA_OK);
                ++total;
                CHECK(wa_kern_mutex_unlock(mutex, owner) == WA_OK);
                if (i < 2) {
                    CHECK(wa_kern_rwlock_wrlock(rwlock, owner, timeout, nullptr) == WA_OK);
                    ++rw_value;
                    CHECK(wa_kern_rwlock_unlock(rwlock, owner) == WA_OK);
                } else {
                    CHECK(wa_kern_rwlock_rdlock(rwlock, timeout, nullptr) == WA_OK);
                    CHECK(rw_value <= 2 * (round + 1));
                    CHECK(wa_kern_rwlock_unlock(rwlock, 0) == WA_OK);
                }
                CHECK(wa_kern_sem_wait(sem, timeout, nullptr) == WA_OK);
                CHECK(active.fetch_add(1) < 3);
                std::this_thread::yield();
                active.fetch_sub(1);
                CHECK(wa_kern_sem_post(sem) == WA_OK);
                const auto status = wa_kern_barrier_wait(barrier, nullptr);
                CHECK(status == WA_OK || status == WA_KERN_BARRIER_SERIAL_THREAD);
                leaders.fetch_add(status == WA_KERN_BARRIER_SERIAL_THREAD);
            }
            about_to_wait.fetch_add(1);
            CHECK(wa_kern_futex_wait_word(futex, &futex_word, 0, timeout, nullptr) == WA_OK);
        });
    }
    cond_registered.wait();
    CHECK(wa_kern_mutex_lock(mutex, 99, WA_KERN_MUTEX_NORMAL, timeout, nullptr) == WA_OK);
    CHECK(wa_kern_cond_signal(cond) == 1 && wa_kern_cond_broadcast(cond) == threads - 1);
    CHECK(wa_kern_cond_signal(cond) == 0 && wa_kern_mutex_unlock(mutex, 99) == WA_OK);

    const auto until = std::chrono::steady_clock::now() + 2s;
    while (about_to_wait != threads && std::chrono::steady_clock::now() < until) {
        std::this_thread::yield();
    }
    uint32_t woken = 0;
    while (woken < threads && std::chrono::steady_clock::now() < until) {
        woken += wa_kern_futex_wake(futex, 1);
        std::this_thread::yield();
    }
    CHECK(woken == threads);
    for (auto& worker : workers) worker.join();
    CHECK(total == threads * rounds && rw_value == 2 * rounds && cond_total == threads);
    CHECK(leaders == rounds && active == 0);
    uint32_t value = 0;
    CHECK(wa_kern_sem_getvalue(sem, &value) == WA_OK && value == 3);
    for (int i = 0; i < 3; ++i) CHECK(wa_kern_sem_trywait(sem) == WA_OK);
    CHECK(wa_kern_sem_trywait(sem) == WA_ERR_AGAIN);

    CHECK(wa_kern_mutex_trylock(mutex, 99, WA_KERN_MUTEX_NORMAL) == WA_OK);
    const auto started = std::chrono::steady_clock::now();
    CHECK(wa_kern_cond_wait(cond, mutex, 99, 6'000'000, nullptr) == WA_ERR_TIMEDOUT);
    const auto elapsed = std::chrono::steady_clock::now() - started;
    CHECK(elapsed >= 6ms && elapsed < 250ms);
    CHECK(wa_kern_mutex_unlock(mutex, 99) == WA_OK);
    CHECK(wa_kern_rwlock_tryrdlock(rwlock) == WA_OK);
    CHECK(wa_kern_rwlock_tryrdlock(rwlock) == WA_OK && wa_kern_rwlock_trywrlock(rwlock, 99) == WA_ERR_AGAIN);
    CHECK(wa_kern_rwlock_unlock(rwlock, 0) == WA_OK && wa_kern_rwlock_unlock(rwlock, 0) == WA_OK);
    CHECK(wa_kern_rwlock_trywrlock(rwlock, 99) == WA_OK && wa_kern_rwlock_unlock(rwlock, 99) == WA_OK);
    CHECK(wa_kern_mutex_destroy(mutex) == WA_OK && wa_kern_cond_destroy(cond) == WA_OK);
    CHECK(wa_kern_sem_destroy(sem) == WA_OK && wa_kern_barrier_destroy(barrier) == WA_OK);
    CHECK(wa_kern_rwlock_destroy(rwlock) == WA_OK);
}

void test_sync_namespaces() {
    constexpr uint64_t mask = 0xffff000000000000;
    constexpr uint64_t first = 0x42ull << 48, second = 0x43ull << 48;
    constexpr uint64_t mutex = first + 4, cond = first + 8, sem = first + 12;
    constexpr uint64_t rwlock = first + 16, barrier = first + 20, futex = first + 24;
    constexpr auto normal = WA_KERN_MUTEX_NORMAL, errorcheck = WA_KERN_MUTEX_ERRORCHECK;
    CHECK(wa_kern_mutex_owner(mutex) == 0);
    CHECK(wa_kern_mutex_trylock(mutex, 1, errorcheck) == WA_OK);
    CHECK(wa_kern_mutex_owner(mutex) == 1);
    CHECK(wa_kern_mutex_lock(mutex, 1, errorcheck, -1, nullptr) == WA_ERR_DEADLK);
    CHECK(wa_kern_mutex_unlock(mutex, 2) == WA_ERR_PERM);

    wa_kern_wait_t granted{}, pending{}, waiting_cond{}, waiting_sem{}, waiting_rw{};
    wa_kern_wait_t waiting_barrier{}, waiting_futex{};
    CHECK(wa_kern_mutex_lock(mutex, 2, errorcheck, -1, &granted) == WA_ERR_AGAIN);
    CHECK(wa_kern_mutex_lock(mutex, 3, errorcheck, -1, &pending) == WA_ERR_AGAIN);
    CHECK(wa_kern_mutex_unlock(mutex, 1) == WA_OK);
    CHECK(wa_kern_mutex_owner(mutex) == 2);
    CHECK(wa_kern_mutex_trylock(mutex, 4, errorcheck) == WA_ERR_AGAIN);
    CHECK(wa_kern_wait_resume(&granted) == WA_OK);

    CHECK(wa_kern_mutex_trylock(second + 4, 1, normal) == WA_OK);
    CHECK(wa_kern_cond_wait(cond, second + 4, 1, -1, &waiting_cond) == WA_ERR_AGAIN);
    CHECK(wa_kern_mutex_destroy(second + 4) == WA_ERR_BUSY);
    CHECK(wa_kern_mutex_trylock(second + 4, 4, normal) == WA_OK);
    CHECK(wa_kern_sem_init(sem, 0) == WA_OK);
    CHECK(wa_kern_sem_wait(sem, -1, &waiting_sem) == WA_ERR_AGAIN);
    CHECK(wa_kern_rwlock_tryrdlock_owned(rwlock, 1) == WA_OK);
    CHECK(wa_kern_rwlock_unlock(rwlock, 2) == WA_ERR_INVALID);
    CHECK(wa_kern_rwlock_wrlock(rwlock, 1, -1, nullptr) == WA_ERR_DEADLK);
    CHECK(wa_kern_rwlock_wrlock(rwlock, 2, -1, &waiting_rw) == WA_ERR_AGAIN);
    CHECK(wa_kern_barrier_init(barrier, 2) == WA_OK);
    CHECK(wa_kern_barrier_wait(barrier, &waiting_barrier) == WA_ERR_AGAIN);
    uint32_t word = 0;
    CHECK(wa_kern_futex_wait_word(futex, &word, 0, -1, &waiting_futex) == WA_ERR_AGAIN);

    CHECK(wa_kern_sync_destroy_namespace(mask, first) == WA_OK);
    CHECK(wa_kern_mutex_owner(mutex) == 0 && wa_kern_mutex_owner(second + 4) == 4);
    for (auto* wait : {&pending, &waiting_cond, &waiting_sem, &waiting_rw, &waiting_barrier, &waiting_futex}) {
        CHECK(wa_kern_wait_resume(wait) == WA_ERR_CANCELED && !wait->_state);
    }
    CHECK(wa_kern_sem_init(sem, 1) == WA_OK && wa_kern_sem_destroy(sem) == WA_OK);
    CHECK(wa_kern_barrier_init(barrier, 1) == WA_OK && wa_kern_barrier_destroy(barrier) == WA_OK);
    CHECK(wa_kern_mutex_trylock(mutex, 1, normal) == WA_OK);
    CHECK(wa_kern_mutex_unlock(mutex, 1) == WA_OK && wa_kern_mutex_destroy(mutex) == WA_OK);
    CHECK(wa_kern_mutex_unlock(second + 4, 4) == WA_OK);
    CHECK(wa_kern_mutex_destroy(second + 4) == WA_OK);
}

void test_futex_bitsets() {
    constexpr uint64_t from = 0x8000, to = from + 4;
    uint32_t word = 42;
    const auto load = [](void* context, uint64_t, uint32_t* value) -> int32_t {
        *value = std::atomic_ref(*static_cast<uint32_t*>(context)).load(std::memory_order_acquire);
        return WA_OK;
    };
    wa_kern_wait_t one{}, two{}, four{};
    CHECK(wa_kern_futex_wait_bitset(from, 42, 0, load, &word, -1, &one) == WA_ERR_INVALID);
    CHECK(wa_kern_futex_wait_bitset(from, 42, 1, load, &word, -1, &one) == WA_ERR_AGAIN);
    CHECK(wa_kern_futex_wait_bitset(from, 42, 2, load, &word, -1, &two) == WA_ERR_AGAIN);
    CHECK(wa_kern_futex_wait_bitset(from, 42, 4, load, &word, -1, &four) == WA_ERR_AGAIN);
    CHECK(wa_kern_futex_wake_bitset(from, 3, 2) == 1 && wa_kern_wait_resume(&two) == WA_OK);
    CHECK(wa_kern_futex_cmp_requeue(from, to, 1, 1, 41, load, &word) == WA_ERR_AGAIN);
    CHECK(wa_kern_wait_poll(&one, nullptr, 0) == WA_ERR_AGAIN);
    CHECK(wa_kern_futex_cmp_requeue(from, to, 1, 1, 42, load, &word) == 2);
    CHECK(wa_kern_wait_resume(&one) == WA_OK);
    CHECK(wa_kern_futex_wake(from, 1) == 0 && wa_kern_futex_wake_bitset(to, 1, 1) == 0);
    CHECK(wa_kern_futex_wake_bitset(to, 1, 4) == 1 && wa_kern_wait_resume(&four) == WA_OK);
}

void test_epoll() {
    const auto ep = wa_epoll_create(0);
    const auto eventfd = wa_eventfd(0, 0x800);
    int32_t pipefd[2];
    CHECK(ep >= 0 && eventfd >= 0 && wa_pipe(pipefd) == WA_OK);
    CHECK(wa_eventfd(UINT64_MAX, 0) == WA_ERR_INVALID);
    const wa_epoll_event_t event_watch{WA_EPOLLIN, 0, 101};
    const wa_epoll_event_t pipe_watch{WA_EPOLLIN, 0, 202};
    CHECK(wa_epoll_ctl(ep, WA_EPOLL_CTL_ADD, eventfd, &event_watch) == WA_OK);
    CHECK(wa_epoll_ctl(ep, WA_EPOLL_CTL_ADD, eventfd, &event_watch) == WA_ERR_EXIST);
    CHECK(wa_epoll_ctl(ep, WA_EPOLL_CTL_ADD, pipefd[0], &pipe_watch) == WA_OK);
    uint64_t counter = 0;
    CHECK(wa_vfs_read(eventfd, &counter, sizeof(counter)) == WA_ERR_AGAIN);
    wa_epoll_event_t output{};
    CHECK(wa_epoll_wait(ep, &output, 1, 2) == 0);

    constexpr char bytes[] = "pipe payload";
    std::latch listening(1);
    std::jthread reader([&] {
        listening.count_down();
        uint32_t seen = 0;
        while (seen != 3) {
            CHECK(wa_epoll_wait(ep, &output, 1, 1000) == 1);
            CHECK(output.events == WA_EPOLLIN && output._pad == 0);
            if (output.data == 101) {
                CHECK(!(seen & 1));
                CHECK(wa_vfs_read(eventfd, &counter, sizeof(counter)) == sizeof(counter));
                CHECK(counter == 42);
                seen |= 1;
            } else {
                CHECK(output.data == 202 && !(seen & 2));
                char readback[sizeof(bytes)]{};
                CHECK(wa_vfs_read(pipefd[0], readback, sizeof(readback)) == sizeof(readback));
                CHECK(std::memcmp(bytes, readback, sizeof(bytes)) == 0);
                seen |= 2;
            }
        }
    });
    listening.wait();
    const uint64_t signal = 42;
    CHECK(wa_vfs_write(eventfd, &signal, sizeof(signal)) == sizeof(signal));
    CHECK(wa_vfs_write(pipefd[1], bytes, sizeof(bytes)) == sizeof(bytes));
    reader.join();
    CHECK(wa_vfs_close(pipefd[1]) == WA_OK);
    CHECK(wa_epoll_wait(ep, &output, 1, 0) == 1 && output.events == WA_EPOLLHUP);
    CHECK(output.data == 202);
    char eof;
    CHECK(wa_vfs_read(pipefd[0], &eof, 1) == 0);
    CHECK(wa_epoll_ctl(ep, WA_EPOLL_CTL_DEL, pipefd[0], nullptr) == WA_OK);
    CHECK(wa_epoll_ctl(ep, WA_EPOLL_CTL_DEL, pipefd[0], nullptr) == WA_ERR_NOENT);
    CHECK(wa_epoll_wait(ep, &output, 1, 0) == 0);
    for (int32_t fd : {ep, eventfd, pipefd[0]}) CHECK(wa_vfs_close(fd) == WA_OK);

    CHECK(wa_pipe(pipefd) == WA_OK);
    std::array<uint8_t, 9000> large{}, received{};
    for (size_t i = 0; i < large.size(); ++i) large[i] = static_cast<uint8_t>(i);
    std::jthread writer([&] {
        CHECK(wa_vfs_write(pipefd[1], large.data(), large.size()) == large.size());
        CHECK(wa_vfs_close(pipefd[1]) == WA_OK);
    });
    for (size_t consumed = 0; consumed < received.size();) {
        const auto count = wa_vfs_read(pipefd[0], received.data() + consumed,
                                       received.size() - consumed);
        CHECK(count > 0);
        consumed += count;
    }
    writer.join();
    CHECK(received == large && wa_vfs_close(pipefd[0]) == WA_OK);

    CHECK(wa_pipe(pipefd) == WA_OK);
    CHECK(wa_vfs_write(pipefd[1], large.data(), 4000) == 4000);
    CHECK(wa_vfs_read(pipefd[0], received.data(), 3900) == 3900);
    CHECK(wa_vfs_write(pipefd[1], large.data(), 300) == 300);
    CHECK(wa_vfs_write(pipefd[1], large.data(), 8600) == 8600);
    CHECK(wa_vfs_read(pipefd[0], received.data(), received.size()) == received.size());
    CHECK(std::memcmp(received.data(), large.data() + 3900, 100) == 0);
    CHECK(std::memcmp(received.data() + 100, large.data(), 300) == 0);
    CHECK(std::memcmp(received.data() + 400, large.data(), 8600) == 0);
    CHECK(wa_vfs_close(pipefd[0]) == WA_OK && wa_vfs_close(pipefd[1]) == WA_OK);
}

void test_epoll_local_priority_fairness() {
    const auto table = std::unique_ptr<wa_kern_fd_table_t, decltype(&wa_kern_fd_table_destroy)>(
        wa_kern_fd_table_create(), wa_kern_fd_table_destroy);
    CHECK(table);
    const auto epoll = wa_kern_fd_table_epoll_create(table.get(), 0);
    const auto local = wa_kern_fd_table_eventfd(table.get(), 0, WA_O_NONBLOCK);
    CHECK(epoll >= 0 && local >= 0);
    const wa_epoll_event_t local_event{WA_EPOLLIN, 0, 0};
    CHECK(wa_kern_fd_table_epoll_ctl(table.get(), epoll, WA_EPOLL_CTL_ADD, local, &local_event) == WA_OK);

    constexpr uint32_t socket_count = 4;
    for (uint32_t i = 1; i <= socket_count; ++i) {
        const auto socket = wa::fd::register_external(table.get(), {}, nullptr, WA_O_RDONLY);
        CHECK(socket >= 0);
        const wa_epoll_event_t event{WA_EPOLLIN, 0, i};
        CHECK(wa_kern_fd_table_epoll_ctl(table.get(), epoll, WA_EPOLL_CTL_ADD, socket, &event) == WA_OK);
        CHECK(wa::fd::notify(wa::fd::get(table.get(), socket), WA_EPOLLIN, 0, false) == WA_OK);
    }

    const auto poller = wa::fd::get(table.get(), epoll);
    uint32_t seen = 0;
    constexpr uint64_t signal = 1;
    for (uint32_t turn = 0; turn < socket_count; ++turn) {
        CHECK(wa_kern_fd_table_write(table.get(), local, &signal, sizeof(signal)) == sizeof(signal));
        std::array<wa_epoll_event_t, 2> output{};
        int64_t next = -1;
        CHECK(wa::fd::epoll_scan(poller, output, next, /*prefer_local=*/true) == output.size());
        CHECK(output[0].data == 0 && output[1].data > 0 && output[1].data <= socket_count);
        seen |= 1u << (output[1].data - 1);
    }
    CHECK(seen == (1u << socket_count) - 1);
}

void test_fd_scale() {
    constexpr uint32_t threads = 8, per_thread = 72, pipe_count = 9, poller_count = 5;
    const auto epoll = wa_epoll_create(0);
    CHECK(epoll >= 0);
    std::array<std::vector<int32_t>, threads> opened;
    std::array<std::jthread, threads> workers;
    for (uint32_t i = 0; i < threads; ++i) {
        workers[i] = std::jthread([&, i] {
            auto& fds = opened[i];
            for (uint32_t n = 0; n < per_thread; ++n) {
                const auto fd = wa_eventfd(2, WA_EFD_SEMAPHORE | WA_O_NONBLOCK | WA_O_CLOEXEC);
                CHECK(fd >= 0);
                fds.push_back(fd);
                const wa_epoll_event_t watch{WA_EPOLLIN, 0, i * per_thread + n};
                CHECK(wa_epoll_ctl(epoll, WA_EPOLL_CTL_ADD, fd, &watch) == WA_OK);
            }
            for (uint32_t n = 0; n < pipe_count; ++n) {
                int32_t ends[2];
                CHECK(wa_pipe(ends) == WA_OK);
                fds.insert(fds.end(), std::begin(ends), std::end(ends));
            }
            for (uint32_t n = 0; n < poller_count; ++n) {
                const auto fd = wa_epoll_create(WA_O_CLOEXEC);
                CHECK(fd >= 0);
                fds.push_back(fd);
            }
        });
    }
    for (auto& worker : workers) worker.join();
    std::vector<int32_t> all;
    for (const auto& fds : opened) all.insert(all.end(), fds.begin(), fds.end());
    std::sort(all.begin(), all.end());
    CHECK(all.size() == threads * (per_thread + pipe_count * 2 + poller_count));
    CHECK(std::adjacent_find(all.begin(), all.end()) == all.end());

    std::array<wa_epoll_event_t, per_thread * threads> events;
    CHECK(wa_epoll_wait(epoll, events.data(), events.size(), 0) == events.size());
    std::sort(events.begin(), events.end(), [](const auto& a, const auto& b) { return a.data < b.data; });
    for (uint32_t n = 0; n < events.size(); ++n) {
        CHECK(events[n].data == n && events[n].events == WA_EPOLLIN);
        uint64_t count = 0;
        const auto fd = opened[n / per_thread][n % per_thread];
        CHECK(wa_vfs_read(fd, &count, sizeof(count)) == sizeof(count) && count == 1);
        CHECK(wa_vfs_read(fd, &count, sizeof(count)) == sizeof(count) && count == 1);
        CHECK(wa_vfs_read(fd, &count, sizeof(count)) == WA_ERR_AGAIN);
    }
    for (const auto fd : all) CHECK(wa_vfs_close(fd) == WA_OK);
    CHECK(wa_epoll_wait(epoll, events.data(), events.size(), 0) == 0);
    CHECK(wa_vfs_close(epoll) == WA_OK);
}

void test_instance_fd_tables() {
    using Table = std::unique_ptr<wa_kern_fd_table_t, decltype(&wa_kern_fd_table_destroy)>;
    constexpr size_t workers = 8;
    constexpr int32_t scale = 540;
    Table shared(wa_kern_fd_table_create(), wa_kern_fd_table_destroy);
    CHECK(shared);
    std::barrier phase(workers);
    std::array<int32_t, workers> externals{};
    std::atomic<unsigned> closed{0};
    const wa_kern_fd_backend_t backend{
        .ops = {.close = [](void* context) { ++*static_cast<std::atomic<unsigned>*>(context); }},
    };
    std::array<std::jthread, workers> pool;
    for (size_t i = 0; i < workers; ++i) {
        pool[i] = std::jthread([&, i] {
            Table table(wa_kern_fd_table_create(), wa_kern_fd_table_destroy);
            CHECK(table);
            const auto instance = table.get();
            CHECK(wa_kern_fd_table_fcntl(instance, 0, WA_F_GETFL, 0) == WA_O_RDONLY);
            CHECK(wa_kern_fd_table_fcntl(instance, 2, WA_F_GETFL, 0) == WA_O_WRONLY);
            const auto epoll = wa_kern_fd_table_epoll_create(instance, WA_O_CLOEXEC);
            CHECK(epoll == 3);
            const auto event = wa_kern_fd_table_eventfd(instance, 0, WA_O_CLOEXEC);
            CHECK(event == 4);
            for (int32_t fd = 5; fd < scale; ++fd)
                CHECK(wa_kern_fd_table_eventfd(instance, 0, 0) == fd);

            const auto alias = wa_kern_fd_table_dup(instance, event);
            CHECK(alias == scale);
            const auto high = wa_kern_fd_table_fcntl(instance, event, WA_F_DUPFD_CLOEXEC, INT32_MAX - 1);
            CHECK(high == INT32_MAX - 1);
            CHECK(wa_kern_fd_table_fcntl(instance, alias, WA_F_GETFD, 0) == 0);
            CHECK(wa_kern_fd_table_fcntl(instance, high, WA_F_GETFD, 0) == WA_FD_CLOEXEC);
            CHECK(wa_kern_fd_table_fcntl(instance, alias, WA_F_SETFL, WA_O_NONBLOCK) == WA_OK);
            CHECK(wa_kern_fd_table_fcntl(instance, event, WA_F_GETFL, 0) == (WA_O_RDWR | WA_O_NONBLOCK));
            CHECK(wa_kern_fd_table_dup2(instance, event, 6) == 6);
            CHECK(wa_kern_fd_table_dup3(instance, event, 7, WA_O_CLOEXEC) == 7);
            CHECK(wa_kern_fd_table_dup3(instance, event, event, 0) == WA_ERR_INVALID);
            CHECK(wa_kern_fd_table_dup2(instance, event, event) == event);
            CHECK(wa_kern_fd_table_fcntl(instance, 6, WA_F_GETFD, 0) == 0);
            CHECK(wa_kern_fd_table_fcntl(instance, 7, WA_F_GETFD, 0) == WA_FD_CLOEXEC);

            const wa_epoll_event_t edge{WA_EPOLLIN | WA_EPOLLET, 0, 1};
            CHECK(wa_kern_fd_table_epoll_ctl(instance, epoll, WA_EPOLL_CTL_ADD, event, &edge) == WA_OK);
            CHECK(wa_kern_fd_table_close(instance, event) == WA_OK);
            CHECK(wa_kern_fd_table_timerfd_create(instance, WA_TFD_CLOCK_BOOTTIME, WA_O_NONBLOCK) == event);
            const uint64_t one = 1;
            uint64_t value;
            CHECK(wa_kern_fd_table_write(instance, high, &one, sizeof(one)) == sizeof(one));
            wa_epoll_event_t out{};
            CHECK(wa_kern_fd_table_epoll_wait(instance, epoll, &out, 1, 0) == 1 && out.data == 1);
            CHECK(wa_kern_fd_table_epoll_wait(instance, epoll, &out, 1, 0) == 0);
            CHECK(wa_kern_fd_table_write(instance, alias, &one, sizeof(one)) == sizeof(one));
            CHECK(wa_kern_fd_table_epoll_wait(instance, epoll, &out, 1, 0) == 1 && out.events == WA_EPOLLIN);
            CHECK(wa_kern_fd_table_read(instance, high, &value, sizeof(value)) == sizeof(value) && value == 2);
            for (const auto fd : {6, 7, alias, high}) CHECK(wa_kern_fd_table_close(instance, fd) == WA_OK);

            const wa_epoll_event_t timer_watch{WA_EPOLLIN | WA_EPOLLONESHOT, 0, 2};
            CHECK(wa_kern_fd_table_epoll_ctl(instance, epoll, WA_EPOLL_CTL_ADD, event, &timer_watch) == WA_OK);
            const wa_timerfd_time_t timer{0, 500'000};
            CHECK(wa_kern_fd_table_timerfd_settime(instance, event, 0, &timer, nullptr) == WA_OK);
            CHECK(wa_kern_fd_table_epoll_wait(instance, epoll, &out, 1, 1'000'000'000) == 1 && out.data == 2);
            CHECK(wa_kern_fd_table_epoll_wait(instance, epoll, &out, 1, 0) == 0);
            CHECK(wa_kern_fd_table_epoll_ctl(instance, epoll, WA_EPOLL_CTL_MOD, event, &timer_watch) == WA_OK);
            CHECK(wa_kern_fd_table_epoll_wait(instance, epoll, &out, 1, 0) == 1 && out.data == 2);
            CHECK(wa_kern_fd_table_read(instance, event, &value, sizeof(value)) == sizeof(value) && value == 1);

            int32_t pipe[2];
            CHECK(wa_kern_fd_table_pipe2(instance, pipe, WA_O_CLOEXEC) == WA_OK && pipe[0] == 6 && pipe[1] == 7);
            CHECK(wa_kern_fd_table_write(instance, pipe[1], "p", 1) == 1);
            CHECK(wa_kern_fd_table_close(instance, pipe[1]) == WA_OK);
            wa_kern_pollfd_t ready{pipe[0], WA_EPOLLIN, 0};
            CHECK(wa_kern_fd_table_poll(instance, &ready, 1, 0) == 1 && ready.revents == (WA_EPOLLIN | WA_EPOLLHUP));
            char byte;
            CHECK(wa_kern_fd_table_read(instance, pipe[0], &byte, 1) == 1 && byte == 'p');
            CHECK(wa_kern_fd_table_read(instance, pipe[0], &byte, 1) == 0);

            const auto common = shared.get();
            const auto poller = wa_kern_fd_table_epoll_create(common, 0);
            CHECK(poller >= 3);
            externals[i] = wa_kern_fd_table_register_external(common, &backend, &closed, WA_O_RDWR);
            CHECK(externals[i] >= 3);
            phase.arrive_and_wait();
            const auto target = externals[(i + 1) % workers];
            const uint32_t events = WA_EPOLLPRI | WA_EPOLLRDHUP;
            const wa_epoll_event_t watch{events | WA_EPOLLET | WA_EPOLLONESHOT, 0, i};
            CHECK(wa_kern_fd_table_epoll_ctl(common, poller, WA_EPOLL_CTL_ADD, target, &watch) == WA_OK);
            phase.arrive_and_wait();
            CHECK(wa_kern_fd_table_notify(common, externals[i], events) == WA_OK);
            CHECK(wa_kern_fd_table_epoll_wait(common, poller, &out, 1, 1'000'000'000) == 1);
            CHECK(out.events == events && out.data == i);
            CHECK(wa_kern_fd_table_epoll_wait(common, poller, &out, 1, 0) == 0);
            phase.arrive_and_wait();
            CHECK(wa_kern_fd_table_epoll_ctl(common, poller, WA_EPOLL_CTL_MOD, target, &watch) == WA_OK);
            phase.arrive_and_wait();
            CHECK(wa_kern_fd_table_close(common, externals[i]) == WA_OK);
            // Adjacent workers retire the watched descriptions while this scan runs.
            const auto raced = wa_kern_fd_table_epoll_wait(common, poller, &out, 1, 0);
            CHECK(raced == 0 || (raced == 1 && out.data == i && out.events == events));
            phase.arrive_and_wait();
            CHECK(wa_kern_fd_table_epoll_wait(common, poller, &out, 1, 0) == 0);
            CHECK(wa_kern_fd_table_close(common, poller) == WA_OK);
        });
    }
    for (auto& worker : pool) worker.join();
    CHECK(closed == workers);
    CHECK(wa_kern_fd_table_eventfd(shared.get(), 0, 0) == 3);
}

void test_timer_and_external_fds() {
    const auto epoll = wa_epoll_create(0);
    const auto timer = wa_timerfd_create(WA_TFD_CLOCK_MONOTONIC, WA_O_NONBLOCK);
    CHECK(epoll >= 0 && timer >= 0);
    const wa_epoll_event_t timer_watch{WA_EPOLLIN, 0, 91};
    CHECK(wa_epoll_ctl(epoll, WA_EPOLL_CTL_ADD, timer, &timer_watch) == WA_OK);
    wa_epoll_event_t events{};
    wa_kern_set_ui_thread(1);
    CHECK(wa_epoll_wait(epoll, &events, 1, -1) == WA_ERR_AGAIN);
    CHECK(wa_epoll_wait(epoll, &events, 1, 0) == 0);
    wa_kern_set_ui_thread(0);

    std::latch listening(1);
    std::jthread timer_waiter([&] {
        listening.count_down();
        wa_epoll_event_t event;
        CHECK(wa_epoll_wait(epoll, &event, 1, 1000) == 1);
        CHECK(event.data == 91 && event.events == WA_EPOLLIN);
    });
    listening.wait();
    std::this_thread::sleep_for(4ms);
    const wa_timerfd_time_t one_shot{0, 15'000'000};
    wa_timerfd_time_t time{};
    const auto armed = std::chrono::steady_clock::now();
    CHECK(wa_timerfd_settime(timer, 0, &one_shot, &time) == WA_OK && time.value_ns == 0);
    timer_waiter.join();
    const auto elapsed = std::chrono::steady_clock::now() - armed;
    CHECK(elapsed >= 15ms && elapsed < 300ms);
    uint64_t value = 0;
    CHECK(wa_vfs_read(timer, &value, sizeof(value)) == sizeof(value) && value == 1);
    CHECK(wa_vfs_read(timer, &value, sizeof(value)) == WA_ERR_AGAIN);
    CHECK(wa_timerfd_gettime(timer, &time) == WA_OK && time.value_ns == 0);
    const wa_timerfd_time_t periodic{2'000'000, 2'000'000};
    CHECK(wa_timerfd_settime(timer, 0, &periodic, nullptr) == WA_OK);
    std::this_thread::sleep_for(9ms);
    CHECK(wa_vfs_read(timer, &value, sizeof(value)) == sizeof(value) && value >= 4);
    CHECK(wa_vfs_close(timer) == WA_OK);

    struct Backend {
        std::atomic<uint64_t> value{0};
        std::atomic<uint32_t> closed{0};
    } backend;
    const wa_kern_external_ops_t ops{
        .read = [](void* context, void* buffer, size_t count) -> int64_t {
            auto& state = *static_cast<Backend*>(context);
            if (count < sizeof(uint64_t)) return WA_ERR_INVALID;
            const auto data = state.value.exchange(0);
            if (!data) return WA_ERR_AGAIN;
            std::memcpy(buffer, &data, sizeof(data));
            return sizeof(data);
        },
        .write = [](void* context, const void* buffer, size_t count) -> int64_t {
            if (count != sizeof(uint64_t)) return WA_ERR_INVALID;
            uint64_t data;
            std::memcpy(&data, buffer, sizeof(data));
            static_cast<Backend*>(context)->value.store(data);
            return sizeof(data);
        },
        .pread = [](void*, void* buffer, size_t count, int64_t offset) -> int64_t {
            if (count) *static_cast<char*>(buffer) = static_cast<char>(offset);
            return count ? 1 : 0;
        },
        .pwrite = [](void*, const void* buffer, size_t count, int64_t offset) -> int64_t {
            return count == 1 && *static_cast<const char*>(buffer) == offset ? 1 : WA_ERR_INVALID;
        },
        .poll_mask = [](void*) -> uint32_t { return WA_EPOLLOUT; },
        .ioctl = [](void*, uint64_t request, uint64_t argument) -> int64_t { return request + argument; },
        .close = [](void* context) { ++static_cast<Backend*>(context)->closed; },
    };
    const auto external = wa_kern_fd_register_external(&ops, &backend, WA_O_NONBLOCK);
    CHECK(external >= 0);
    wa_epoll_event_t watch{WA_EPOLLOUT, 0, 103};
    CHECK(wa_epoll_ctl(epoll, WA_EPOLL_CTL_ADD, external, &watch) == WA_OK);
    CHECK(wa_epoll_wait(epoll, &events, 1, 0) == 1 && events.events == WA_EPOLLOUT);
    watch.events = WA_EPOLLIN;
    CHECK(wa_epoll_ctl(epoll, WA_EPOLL_CTL_MOD, external, &watch) == WA_OK);
    std::latch waiting(1);
    std::jthread external_waiter([&] {
        waiting.count_down();
        wa_epoll_event_t event;
        CHECK(wa_epoll_wait(epoll, &event, 1, 1000) == 1);
        CHECK(event.data == 103 && event.events == WA_EPOLLIN);
    });
    waiting.wait();
    std::this_thread::sleep_for(4ms);
    value = 98;
    const auto notified = std::chrono::steady_clock::now();
    CHECK(wa_vfs_write(external, &value, sizeof(value)) == sizeof(value));
    CHECK(wa_kern_fd_notify(external, WA_EPOLLIN | WA_EPOLLOUT) == WA_OK);
    external_waiter.join();
    CHECK(std::chrono::steady_clock::now() - notified < 300ms);
    value = 0;
    CHECK(wa_vfs_read(external, &value, sizeof(value)) == sizeof(value) && value == 98);
    CHECK(wa_kern_fd_notify(external, WA_EPOLLOUT) == WA_OK);
    CHECK(wa_epoll_wait(epoll, &events, 1, 0) == 0);
    char byte = 0;
    CHECK(wa_vfs_pread(external, &byte, 1, 42) == 1 && byte == 42);
    CHECK(wa_vfs_pwrite(external, &byte, 1, 42) == 1);
    CHECK(wa_kern_fd_ioctl(external, 2, 40) == 42);
    CHECK(wa_vfs_close(external) == WA_OK && backend.closed == 1);
    CHECK(wa_kern_fd_notify(external, WA_EPOLLIN) == WA_ERR_BADF);
    CHECK(wa_vfs_close(epoll) == WA_OK);

    struct PendingRead {
        std::latch attempted{1};
        std::atomic<bool> announced{false};
        std::atomic<bool> available{false};
    } pending;
    const wa_kern_external_ops_t pending_ops{
        .read = [](void* context, void* buffer, size_t) -> int64_t {
            auto& state = *static_cast<PendingRead*>(context);
            if (!state.available.load()) {
                if (!state.announced.exchange(true)) state.attempted.count_down();
                return WA_ERR_AGAIN;
            }
            *static_cast<char*>(buffer) = 'r';
            return 1;
        },
        .poll_mask = [](void*) -> uint32_t { return WA_EPOLLIN; },
    };
    const auto retry = wa_kern_fd_register_external(&pending_ops, &pending, 0);
    CHECK(retry >= 0);
    std::promise<void> finished;
    auto completed = finished.get_future();
    std::jthread blocked([&] {
        char read = 0;
        CHECK(wa_vfs_read(retry, &read, 1) == 1 && read == 'r');
        finished.set_value();
    });
    pending.attempted.wait();
    pending.available = true;
    CHECK(wa_kern_fd_notify(retry, WA_EPOLLIN) == WA_OK);
    CHECK(completed.wait_for(1s) == std::future_status::ready);
    blocked.join();
    CHECK(wa_vfs_close(retry) == WA_OK);

    struct InFlight {
        std::latch entered{1}, release{1};
        std::atomic<bool> closed{false};
    } flight;
    const wa_kern_external_ops_t slow_ops{
        .ioctl = [](void* context, uint64_t, uint64_t) -> int64_t {
            auto& state = *static_cast<InFlight*>(context);
            state.entered.count_down();
            state.release.wait();
            CHECK(!state.closed);
            return WA_OK;
        },
        .close = [](void* context) { static_cast<InFlight*>(context)->closed = true; },
    };
    const auto pinned = wa_kern_fd_register_external(&slow_ops, &flight, 0);
    CHECK(pinned >= 0);
    std::jthread in_flight([&] { CHECK(wa_kern_fd_ioctl(pinned, 0, 0) == WA_OK); });
    flight.entered.wait();
    CHECK(wa_vfs_close(pinned) == WA_OK && !flight.closed);
    flight.release.count_down();
    in_flight.join();
    CHECK(flight.closed);
}

void test_binder() {
    std::vector<std::byte> ring(512 * 1024);
    CHECK(wa_binder_init_ring(ring.data(), ring.size(), 11) == WA_OK);
    uint32_t magic;
    std::memcpy(&magic, ring.data(), sizeof(magic));
    CHECK(magic == WA_BINDER_RING_MAGIC);
    std::jthread server([&] {
        CHECK(wa_binder_init_ring(ring.data(), ring.size(), 22) == WA_OK);
        for (uint32_t i = 0; i < 50; ++i) {
            wa_binder_msg_t header{};
            uint32_t value;
            CHECK(wa_binder_recv(&header, &value, sizeof(value), 1000) == WA_OK);
            CHECK(header.src_pid == 11 && header.dst_pid == 22 && header.txn_id == i);
            CHECK(header.code == 7 && header.flags == 0 && header.payload_len == sizeof(value));
            CHECK(value == i * 17);
            CHECK(wa_binder_send(11, i, 8, 1, &value, sizeof(value)) == WA_OK);
        }
    });
    for (uint32_t i = 0; i < 50; ++i) {
        const uint32_t value = i * 17;
        CHECK(wa_binder_send(22, i, 7, 0, &value, sizeof(value)) == WA_OK);
        wa_binder_msg_t header{};
        uint32_t reply;
        CHECK(wa_binder_recv(&header, &reply, sizeof(reply), 1000) == WA_OK);
        CHECK(header.src_pid == 22 && header.dst_pid == 11 && header.txn_id == i);
        CHECK(header.code == 8 && header.flags == 1 && reply == value);
    }
    server.join();

    const auto offset = wa_binder_ring_reserve(ring.data(), 11, 22, 51, 7, 0, WA_BINDER_MAX_PAYLOAD);
    CHECK(offset >= 0);
    const auto* write = ring.data() + offset + sizeof(wa_binder_msg_t);
    ring[offset + sizeof(wa_binder_msg_t)] = std::byte{0xfa};
    CHECK(wa_binder_ring_commit(ring.data(), offset) == WA_OK);
    CHECK(wa_binder_ring_claim(ring.data(), 11, WA_BINDER_MAX_PAYLOAD, 0) == WA_ERR_AGAIN);
    CHECK(wa_binder_ring_claim(ring.data(), 22, 4, 0) == WA_ERR_OVERFLOW);
    CHECK(wa_binder_ring_claim(ring.data(), 22, WA_BINDER_MAX_PAYLOAD, 0) == offset);
    CHECK(wa_binder_ring_reply(ring.data(), offset, 8, 1) == WA_OK);
    CHECK(wa_binder_ring_claim(ring.data(), 11, WA_BINDER_MAX_PAYLOAD, 0) == offset);
    CHECK(*write == std::byte{0xfa});
    CHECK(wa_binder_ring_release(ring.data(), offset) == WA_OK);
    wa_binder_msg_t header{};
    CHECK(wa_binder_recv(&header, nullptr, 0, 2) == WA_ERR_TIMEDOUT);

    std::array<std::jthread, 3> producers;
    for (uint32_t j = 0; j < producers.size(); ++j) {
        producers[j] = std::jthread([&, j] {
            CHECK(wa_binder_init_ring(ring.data(), ring.size(), 50 + j) == WA_OK);
            for (uint32_t i = 0; i < 100; ++i) {
                int32_t status;
                do {
                    status = wa_binder_send(11, i, 0, 0, nullptr, 0);
                    if (status == WA_ERR_AGAIN) std::this_thread::yield();
                } while (status == WA_ERR_AGAIN);
                CHECK(status == WA_OK);
            }
        });
    }
    std::array<uint32_t, 3> next_txn{};
    for (uint32_t i = 0; i < 300; ++i) {
        CHECK(wa_binder_recv(&header, nullptr, 0, 1000) == WA_OK);
        CHECK(header.src_pid >= 50 && header.src_pid < 53 && header.dst_pid == 11);
        CHECK(header.txn_id == next_txn[header.src_pid - 50]++);
    }
}

uint64_t address(const void* pointer) {
    return reinterpret_cast<uintptr_t>(pointer);
}

void test_vfs_and_syscalls() {
    char path[] = "./wa-m0-vfs-XXXXXX";
    const int original = mkstemp(path);
    CHECK(original >= 0 && close(original) == 0 && unlink(path) == 0);
    CHECK(wa_vfs_open(path, WA_O_RDONLY, 0) == WA_ERR_NOENT);
    CHECK(wa_syscall_set_arch(WA_ARCH_ARM64) == WA_OK);
    const int32_t fd = wa_syscall(56, -100, address(path), WA_O_CREAT | WA_O_RDWR, 0600, 0, 0);
    CHECK(fd >= 0);
    constexpr char payload[] = "wasmandroid";
    CHECK(wa_syscall(68, fd, address(payload), sizeof(payload), 5, 0, 0) == sizeof(payload));
    CHECK(wa_vfs_flock(fd, 2 | 4) == WA_OK);
    const int other = wa_vfs_open(path, WA_O_RDWR, 0);
    CHECK(other >= 0 && wa_vfs_flock(other, 2 | 4) == WA_ERR_AGAIN);
    CHECK(wa_vfs_flock(fd, 8) == WA_OK && wa_vfs_flock(other, 2 | 4) == WA_OK);
    CHECK(wa_vfs_close(other) == WA_OK);
    CHECK(wa_vfs_ftruncate(fd, 24) == WA_OK && wa_vfs_fsync(fd) == WA_OK);
    wa_stat_t st{};
    CHECK(wa_vfs_fstat(fd, &st) == WA_OK && st.size == 24 && st.mtime_ns > 0);
    CHECK(wa_syscall(172, 0, 0, 0, 0, 0, 0) == getpid());
    CHECK(wa_syscall(178, 0, 0, 0, 0, 0, 0) > 0);
    const int ep = wa_syscall(20, 0, 0, 0, 0, 0, 0);
    CHECK(ep >= 0 && wa_syscall(57, ep, 0, 0, 0, 0, 0) == WA_OK);
    int64_t time64[2]{};
    CHECK(wa_syscall(113, 1, address(time64), 0, 0, 0, 0) == WA_OK);
    CHECK(time64[0] > 0 && time64[1] >= 0 && time64[1] < 1'000'000'000);

    CHECK(wa_syscall_set_arch(WA_ARCH_ARM32) == WA_OK);
    CHECK(wa_syscall(20, 0, 0, 0, 0, 0, 0) == getpid());
    CHECK(wa_syscall(224, 0, 0, 0, 0, 0, 0) > 0);
    char readback[sizeof(payload)]{};
    CHECK(wa_syscall(180, fd, address(readback), sizeof(readback), 0, 5, 0) == sizeof(readback));
    CHECK(std::memcmp(payload, readback, sizeof(payload)) == 0);
    CHECK(wa_syscall(181, fd, address(payload), 1, 0, 23, 0) == 1);
    CHECK(wa_syscall(6, fd, 0, 0, 0, 0, 0) == WA_OK);
    const int readfd = wa_syscall(322, -100, address(path), WA_O_RDONLY, 0, 0, 0);
    CHECK(readfd >= 0);
    char file[24]{};
    CHECK(wa_syscall(3, readfd, address(file), sizeof(file), 0, 0, 0) == sizeof(file));
    CHECK(std::memcmp(file + 5, payload, sizeof(payload)) == 0 && file[23] == payload[0]);
    CHECK(wa_syscall(6, readfd, 0, 0, 0, 0, 0) == WA_OK && unlink(path) == 0);
    int32_t time32[2]{};
    CHECK(wa_syscall(263, 0, address(time32), 0, 0, 0, 0) == WA_OK);
    CHECK(time32[0] > 0 && time32[1] >= 0 && time32[1] < 1'000'000'000);
    uint32_t futex = 1;
    CHECK(wa_syscall(240, address(&futex), 128, 0, 0, 0, 0) == WA_ERR_AGAIN);
    int32_t pipe[2];
    CHECK(wa_syscall(359, address(pipe), 0x800, 0, 0, 0, 0) == WA_OK);
    CHECK(wa_syscall(3, pipe[0], address(file), 1, 0, 0, 0) == WA_ERR_AGAIN);
    CHECK(wa_syscall(4, pipe[1], address(payload), sizeof(payload), 0, 0, 0) == sizeof(payload));
    CHECK(wa_vfs_close(pipe[0]) == WA_OK && wa_vfs_close(pipe[1]) == WA_OK);
    CHECK(wa_syscall(0xffff, 0, 0, 0, 0, 0, 0) == WA_ERR_NOSYS);
}

void test_jit_registry() {
    constexpr size_t capacity = 8;
    alignas(8) std::array<std::byte, sizeof(wa_jit_registry_header_t) +
                                        capacity * sizeof(wa_jit_slot_entry_t)> region{};
    wa_jit_slot_entry_t found{};
    std::latch starting(4);
    std::array<std::jthread, 4> workers;
    for (uint32_t i = 0; i < workers.size(); ++i) {
        workers[i] = std::jthread([&, i] {
            starting.arrive_and_wait();
            CHECK(wa_jit_registry_init(region.data(), region.size()) == WA_OK);
            CHECK(wa_jit_registry_reserve(region.data(), 0, 42) == 0);
            const auto slot = wa_jit_registry_reserve(region.data(), i + 10, 42);
            CHECK(slot > 0);
            CHECK(wa_jit_registry_publish(region.data(), slot, 7, i) == WA_OK);
        });
    }
    for (auto& worker : workers) worker.join();
    const auto& header = *reinterpret_cast<wa_jit_registry_header_t*>(region.data());
    CHECK(header.magic == WA_JIT_REGISTRY_MAGIC && header.version == WA_ABI_VERSION);
    CHECK(header.capacity == capacity && header.next_slot == 5 && header.published_chunks == 1);
    CHECK(wa_jit_registry_lookup(region.data(), 0, &found) == 0);
    CHECK(found.state == WA_JIT_SLOT_QUEUED && found.code_hash == 42 && found.table_slot == 0);
    CHECK(wa_jit_registry_publish(region.data(), 0, 8, 9) == WA_OK);
    CHECK(wa_jit_registry_publish(region.data(), 0, 8, 9) == WA_OK && header.published_chunks == 2);
    CHECK(wa_jit_registry_publish(region.data(), 0, 9, 9) == WA_ERR_EXIST);
    CHECK(wa_jit_registry_lookup(region.data(), 0, &found) == 0);
    CHECK(found.state == WA_JIT_SLOT_READY && found.chunk_id == 8 && found.export_idx == 9);
    CHECK(wa_jit_registry_lookup(region.data(), 42, &found) == WA_ERR_NOENT);
    CHECK(wa_jit_registry_reserve(region.data(), 0, 41) == WA_ERR_EXIST);
    CHECK(wa_jit_registry_reserve(region.data(), 21, 42) == 5);
    CHECK(wa_jit_registry_reserve(region.data(), 22, 42) == 6);
    CHECK(wa_jit_registry_reserve(region.data(), 23, 42) == 7);
    CHECK(wa_jit_registry_reserve(region.data(), 24, 42) == WA_ERR_NOMEM);
}

void test_jit_scale() {
    constexpr uint32_t count = 70'003, workers = 8;
    std::vector<uint64_t> compact((sizeof(wa_jit_registry_header_t) +
                                   count * sizeof(wa_jit_slot_entry_t)) / sizeof(uint64_t));
    CHECK(wa_jit_registry_init(compact.data(), compact.size() * sizeof(uint64_t)) == WA_OK);
    wa_jit_registry_header_t stats{};
    CHECK(wa_jit_registry_stats(compact.data(), &stats) == WA_OK && stats.capacity == count);

    void* registry = wa_jit_registry_create(count);
    CHECK(registry && wa_jit_registry_stats(registry, &stats) == WA_OK && stats.capacity == count);
    std::vector<int32_t> slots(count);
    auto key = [](uint32_t n) -> uint64_t { return n ? UINT64_MAX - uint64_t{n - 1} * 16 : 0; };
    std::array<std::jthread, workers> threads;
    std::latch start(workers);
    for (uint32_t t = 0; t < workers; ++t) {
        threads[t] = std::jthread([&, t] {
            start.arrive_and_wait();
            CHECK(wa_jit_registry_reserve(registry, 0, 0) == 0);
            CHECK(wa_jit_registry_publish(registry, 0, 0, 0) == WA_OK);
            for (uint32_t i = t; i < count; i += workers) {
                const auto slot = wa_jit_registry_reserve(registry, key(i), i);
                CHECK(slot >= 0);
                slots[i] = slot;
                CHECK(wa_jit_registry_reserve(registry, key(i), i + 1) == WA_ERR_EXIST);
                CHECK(wa_jit_registry_publish(registry, slot, i / 32, i) == WA_OK);
                wa_jit_slot_entry_t entry;
                CHECK(wa_jit_registry_lookup(registry, key(i), &entry) == slot);
                CHECK(entry.unit_key == key(i) && entry.code_hash == i && entry.export_idx == i);
                CHECK(entry.chunk_id == i / 32 && entry.state == WA_JIT_SLOT_READY);
            }
        });
    }
    for (auto& thread : threads) thread.join();
    CHECK(wa_jit_registry_stats(registry, &stats) == WA_OK);
    CHECK(stats.next_slot == count && stats.published_chunks == (count + 31) / 32);
    const std::array bindings{wa_jit_chunk_binding_t{static_cast<uint32_t>(slots[1]), 1},
                              wa_jit_chunk_binding_t{static_cast<uint32_t>(slots[2]), 2}};
    CHECK(wa_jit_registry_publish_chunk(registry, 0, bindings.data(), bindings.size()) == WA_OK);
    CHECK(wa_jit_registry_publish_chunk(registry, 1, bindings.data(), bindings.size()) == WA_ERR_EXIST);
    CHECK(wa_jit_registry_reserve(registry, 17, 0) == WA_ERR_NOMEM);
    std::sort(slots.begin(), slots.end());
    for (uint32_t i = 0; i < count; ++i) CHECK(slots[i] == i);

    // Compare successful lookups near the start and across the whole table.
    // The allowance keeps this insensitive to brief scheduler interruptions.
    auto measure = [&](bool spread) {
        const auto start = std::chrono::steady_clock::now();
        for (uint32_t i = 0; i < 32'768; ++i) {
            const auto id = spread ? (i * 1049u) % count : i % 64;
            wa_jit_slot_entry_t entry;
            CHECK(wa_jit_registry_lookup(registry, key(id), &entry) >= 0 && entry.unit_key == key(id));
        }
        return std::chrono::steady_clock::now() - start;
    };
    const auto hot = measure(false), spread = measure(true);
    CHECK(spread < 20 * hot + 35ms);
    wa_jit_registry_destroy(registry);

    registry = wa_jit_registry_create(3);
    CHECK(registry);
    CHECK(wa_jit_registry_reserve(registry, 1, 0) == 0);
    CHECK(wa_jit_registry_reserve(registry, 2, UINT64_MAX) == 1);
    const wa_jit_chunk_binding_t new_bindings[]{{0, 17}, {1, 18}};
    CHECK(wa_jit_registry_publish_chunk(registry, UINT32_MAX, new_bindings, 2) == WA_OK);
    CHECK(wa_jit_registry_stats(registry, &stats) == WA_OK && stats.published_chunks == 1);
    wa_jit_slot_entry_t entry{};
    CHECK(wa_jit_registry_lookup(registry, 2, &entry) == 1 && entry.chunk_id == UINT32_MAX &&
          entry.export_idx == 18 && entry.code_hash == UINT64_MAX);
    wa_jit_registry_destroy(registry);
}

}  // namespace

int main() {
    test_futex();
    test_cooperative_sync();
    test_sync_stress();
    test_sync_namespaces();
    test_futex_bitsets();
    test_epoll();
    test_epoll_local_priority_fairness();
    test_fd_scale();
    test_instance_fd_tables();
    test_timer_and_external_fds();
    test_binder();
    test_vfs_and_syscalls();
    test_jit_registry();
    test_jit_scale();
    std::puts("PASS futex and synchronization, FD table, Binder, VFS/syscalls, JIT registry");
}
