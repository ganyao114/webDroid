#pragma once

#include "kernel_internal.h"
#include "wasmandroid/libkern_fd.h"

#include <memory>
#include <vector>

namespace wa::fd {

constexpr uint32_t kEvents = WA_EPOLLIN | WA_EPOLLOUT | WA_EPOLLERR | WA_EPOLLHUP;

enum class Kind { Event, PipeRead, PipeWrite, Timer, Epoll, External };

struct Descriptor;
using DescriptorPtr = std::shared_ptr<Descriptor>;

struct Watch {
    int32_t fd;
    wa_epoll_event_t event;
    std::weak_ptr<Descriptor> descriptor;
};

struct Epoll {
    std::vector<Watch> watches;
    size_t cursor = 0;
};

struct Pipe;

struct Timer {
    int32_t clock_id = WA_TFD_CLOCK_MONOTONIC;
    int64_t next = 0;
    int64_t interval = 0;
};

struct External {
    ~External();

    wa_kern_external_ops_t ops{};
    void* context = nullptr;
};

struct Descriptor {
    Descriptor(Kind type, uint32_t status_flags) : kind(type), flags(status_flags) {}

    const Kind kind;
    FutexMutex mutex;
    std::atomic<uint32_t> flags;
    std::atomic<uint32_t> mask{0};
    std::atomic<bool> closed{false};
    uint32_t epoch = 0;
    std::vector<std::weak_ptr<Descriptor>> pollers;
    uint64_t counter = 0;
    std::shared_ptr<Pipe> pipe;
    Timer timer;
    std::unique_ptr<Epoll> epoll;
    std::shared_ptr<External> external;
};

int32_t get(int32_t fd, DescriptorPtr& descriptor);
int32_t insert(const DescriptorPtr& descriptor);
void signal(uint32_t& epoch);
// Update readiness while holding the descriptor mutex. The returned timer
// delay is relative to the timer's clock. A negative delay means disarmed.
int64_t refresh_timer(Descriptor& descriptor);

}  // namespace wa::fd
