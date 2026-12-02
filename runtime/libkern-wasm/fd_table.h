#pragma once

#include "kernel_internal.h"
#include "wasmandroid/libkern_fd.h"

#include <array>
#include <map>
#include <memory>
#include <span>
#include <vector>

namespace wa::fd {

constexpr uint32_t kEvents = 0x3df | WA_EPOLLRDHUP;
constexpr uint32_t kAlways = WA_EPOLLERR | WA_EPOLLHUP;
constexpr int64_t kSampleIntervalNs = 2'000'000;

enum class Kind { Event, PipeRead, PipeWrite, Timer, Epoll, External };

struct Epoch {
    uint32_t word = 0;
    std::atomic<uint32_t> local{0};
    uint32_t load() { return atomic(word).load(std::memory_order_acquire); }
    void signal();
};

struct Descriptor;
using DescriptorPtr = std::shared_ptr<Descriptor>;

struct Watch {
    int32_t fd;
    wa_epoll_event_t event;
    std::weak_ptr<Descriptor> target;
    std::weak_ptr<Descriptor> poller;
    std::atomic<uint32_t> interest{0};
    uint64_t seen = 0;
    uint64_t local_seen = 0;
    uint64_t delivered = 0;
    bool initial = true;
    bool armed = true;
};

struct Epoll {
    std::vector<std::shared_ptr<Watch>> watches;
    size_t cursor = 0;
    uint64_t delivery = 0;
};

struct Pipe;

struct Timer {
    int32_t clock_id = WA_TFD_CLOCK_MONOTONIC;
    int32_t running_clock = WA_TFD_CLOCK_MONOTONIC;
    int64_t next = 0;
    int64_t interval = 0;
};

struct External {
    ~External();

    wa_kern_fd_backend_t backend{};
    void* context = nullptr;
    const void* type = nullptr;
    FutexMutex sample_mutex;
};

struct Descriptor {
    Descriptor(Kind kind, uint32_t flags, std::shared_ptr<Epoch> activity)
        : kind(kind), flags(flags), activity(std::move(activity)) {}

    const Kind kind;
    std::atomic<uint32_t> flags;
    std::atomic<bool> closed{false};
    size_t slots = 0; // Protected by the owning table's mutex.
    const std::shared_ptr<Epoch> activity;
    Epoch epoch;
    std::atomic<uint32_t> local_epoch{0};

    FutexMutex mutex;
    uint64_t counter = 0;
    bool semaphore = false;
    std::shared_ptr<Pipe> pipe;
    Timer timer;
    std::unique_ptr<Epoll> epoll;
    std::unique_ptr<External> external;

    FutexMutex ready_mutex;
    uint32_t mask = 0;
    uint64_t sequence = 0;
    uint64_t local_sequence = 0;
    std::array<uint64_t, 14> edges{};
    std::vector<std::weak_ptr<Watch>> pollers;
};

wa_kern_fd_table_t* default_table();
DescriptorPtr get(wa_kern_fd_table_t* table, int32_t fd);
DescriptorPtr make(wa_kern_fd_table_t* table, Kind kind, uint32_t flags);
int32_t close(wa_kern_fd_table_t* table, int32_t fd, const DescriptorPtr& expected = {});
int64_t seek(const DescriptorPtr& descriptor, int64_t offset, int32_t whence);
int32_t stat(const DescriptorPtr& descriptor, wa_stat_t* out);
int32_t set_status_flags(const DescriptorPtr& descriptor, uint32_t argument, uint32_t mask = UINT32_MAX);
int32_t truncate(const DescriptorPtr& descriptor, int64_t length);
int32_t sync(const DescriptorPtr& descriptor);
int32_t insert(wa_kern_fd_table_t* table, const DescriptorPtr& descriptor, uint32_t flags);
int32_t register_external(wa_kern_fd_table_t* table, const wa_kern_fd_backend_t& backend,
                          void* context, uint32_t flags, const void* type = nullptr,
                          int32_t replace = -1, DescriptorPtr* installed = nullptr);

int32_t notify(const DescriptorPtr& descriptor, uint32_t mask, uint32_t pulses, bool local,
               bool force = false);
uint32_t table_epoch(wa_kern_fd_table_t* table);
const uint32_t* table_epoch_address(wa_kern_fd_table_t* table);
uint32_t table_local_epoch(wa_kern_fd_table_t* table);
int64_t shorter(int64_t first, int64_t second);
void refresh(Descriptor& descriptor, int64_t& next_deadline);
int64_t transfer(const DescriptorPtr& descriptor, void* buffer, size_t count,
                 bool write, int64_t offset, bool cooperative, int64_t* next_deadline = nullptr);
int32_t poll(wa_kern_fd_table_t* table, std::span<wa_kern_pollfd_t> fds, int64_t& next_deadline);

// An empty output span checks readiness without consuming edges or one-shots.
int32_t epoll_scan(const DescriptorPtr& poller, std::span<wa_epoll_event_t> output,
                   int64_t& next_deadline, bool prefer_local = false,
                   bool finish_local_handoff = false);
void remove_watch(Descriptor& poller, const std::shared_ptr<Watch>& watch);
void detach_watches(Descriptor& descriptor);

}  // namespace wa::fd

namespace wa {
int32_t vfs_native_fd(const fd::DescriptorPtr& descriptor);
}
