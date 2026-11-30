#include "fd_table.h"

#include <algorithm>
#include <cstring>

namespace wa::fd {

struct Pipe {
    FutexMutex mutex;
    std::vector<uint8_t> bytes;
    size_t head = 0;
    size_t size = 0;
    std::weak_ptr<Descriptor> reader;
    std::weak_ptr<Descriptor> writer;

    bool grow(size_t required) {
        if (required <= bytes.size()) {
            return true;
        }
        if (required > bytes.max_size()) {
            return false;
        }
        const size_t doubled = bytes.size() + std::min(bytes.size(), bytes.max_size() - bytes.size());
        std::vector<uint8_t> expanded(std::max({required, doubled, size_t{WA_PAGE_SIZE}}));
        if (size) {
            copy_to(expanded.data(), size);
        }
        head = 0;
        bytes.swap(expanded);
        return true;
    }

    void copy_to(void* buffer, size_t length) const {
        const size_t first = std::min(length, bytes.size() - head);
        std::memcpy(buffer, bytes.data() + head, first);
        std::memcpy(static_cast<uint8_t*>(buffer) + first, bytes.data(), length - first);
    }
};

namespace {

constexpr int32_t kFirstFd = 0x4000'0000;
constexpr size_t kFdCount = size_t{INT32_MAX} - kFirstFd + 1;
constexpr size_t kNoSlot = SIZE_MAX;
constexpr uint64_t kMaxEventCounter = UINT64_MAX - 1;

class KernelFdTable {
    struct Slot {
        DescriptorPtr descriptor;
        size_t next_free = kNoSlot;
    };

    struct Shard {
        FutexMutex mutex;
        std::vector<Slot> slots;
        size_t free = kNoSlot;
    };

public:
    int32_t insert(const DescriptorPtr& descriptor) {
        const size_t first = next_.fetch_add(1, std::memory_order_relaxed) % kStripeCount;
        for (size_t n = 0; n < kStripeCount; ++n) {
            const size_t index = (first + n) % kStripeCount;
            auto& shard = shards_[index];
            std::lock_guard lock(shard.mutex);
            size_t slot = shard.free;
            if (slot != kNoSlot) {
                shard.free = shard.slots[slot].next_free;
                shard.slots[slot].descriptor = descriptor;
            } else {
                slot = shard.slots.size();
                if (slot >= kFdCount / kStripeCount) {
                    continue;
                }
                shard.slots.push_back({descriptor});
            }
            return kFirstFd + static_cast<int32_t>(slot * kStripeCount + index);
        }
        return -24;  // EMFILE
    }

    int32_t find(int32_t fd, DescriptorPtr& descriptor, bool remove) {
        if (fd < kFirstFd) {
            return WA_ERR_BADF;
        }
        const size_t index = fd - kFirstFd;
        auto& shard = shards_[index % kStripeCount];
        std::unique_lock lock(shard.mutex, std::defer_lock);
        if (remove) {
            lock.lock();
        } else if (!lock_for_role(lock)) {
            return WA_ERR_AGAIN;
        }
        const size_t slot = index / kStripeCount;
        if (slot >= shard.slots.size() || !shard.slots[slot].descriptor) {
            return WA_ERR_BADF;
        }
        descriptor = shard.slots[slot].descriptor;
        if (remove) {
            shard.slots[slot] = {nullptr, shard.free};
            shard.free = slot;
        }
        return WA_OK;
    }

private:
    Shard shards_[kStripeCount]{};
    std::atomic<size_t> next_{0};
};

constinit KernelFdTable descriptors;

void wake_pollers(Descriptor& descriptor) {
    std::erase_if(descriptor.pollers, [](const auto& weak) {
        if (const auto epoll = weak.lock(); epoll && !epoll->closed.load(std::memory_order_acquire)) {
            signal(epoll->epoch);
            return false;
        }
        return true;
    });
}

void update_ready(Descriptor& descriptor, uint32_t mask, bool force_poll = false) {
    const uint32_t previous = descriptor.mask.exchange(mask, std::memory_order_release);
    signal(descriptor.epoch);
    if (force_poll || previous != mask) {
        wake_pollers(descriptor);
    }
}

void update_eventfd(Descriptor& descriptor) {
    update_ready(descriptor, (descriptor.counter ? WA_EPOLLIN : 0) |
                                 (descriptor.counter < kMaxEventCounter ? WA_EPOLLOUT : 0));
}

void update_pipe(Pipe& pipe) {
    const auto reader = pipe.reader.lock();
    const auto writer = pipe.writer.lock();
    const bool can_read = reader && !reader->closed.load(std::memory_order_acquire);
    const bool can_write = writer && !writer->closed.load(std::memory_order_acquire);
    if (can_read) {
        std::lock_guard lock(reader->mutex);
        update_ready(*reader, (pipe.size ? WA_EPOLLIN : 0) | (can_write ? 0 : WA_EPOLLHUP));
    }
    if (can_write) {
        std::lock_guard lock(writer->mutex);
        update_ready(*writer, WA_EPOLLOUT | (can_read ? 0 : WA_EPOLLERR));
    }
}

int64_t read_count(Descriptor& descriptor, void* buffer, size_t count, bool semaphore) {
    if (count < sizeof(uint64_t)) {
        return WA_ERR_INVALID;
    }
    if (!descriptor.counter) {
        return WA_ERR_AGAIN;
    }
    const uint64_t value = semaphore ? 1 : descriptor.counter;
    std::memcpy(buffer, &value, sizeof(value));
    descriptor.counter -= value;
    if (descriptor.kind == Kind::Event) {
        update_eventfd(descriptor);
    } else {
        update_ready(descriptor, 0);
    }
    return sizeof(value);
}

int64_t write_eventfd(Descriptor& descriptor, const void* buffer, size_t count) {
    if (count < sizeof(uint64_t)) {
        return WA_ERR_INVALID;
    }
    uint64_t value;
    std::memcpy(&value, buffer, sizeof(value));
    if (value > kMaxEventCounter) {
        return WA_ERR_INVALID;
    }
    if (descriptor.counter > kMaxEventCounter - value) {
        return WA_ERR_AGAIN;
    }
    if (value) {
        descriptor.counter += value;
        update_eventfd(descriptor);
    }
    return sizeof(value);
}

int64_t transfer_pipe(Descriptor& descriptor, void* buffer, size_t count, bool write) {
    if (write != (descriptor.kind == Kind::PipeWrite)) {
        return WA_ERR_BADF;
    }
    auto& pipe = *descriptor.pipe;
    std::unique_lock lock(pipe.mutex, std::defer_lock);
    if (!lock_for_role(lock)) {
        return WA_ERR_AGAIN;
    }
    if (descriptor.closed.load(std::memory_order_acquire)) {
        return WA_ERR_BADF;
    }
    if (!count) {
        return 0;
    }
    if (!write) {
        if (!pipe.size) {
            const auto writer = pipe.writer.lock();
            return writer && !writer->closed.load(std::memory_order_acquire) ? WA_ERR_AGAIN : 0;
        }
        const size_t length = std::min(count, pipe.size);
        pipe.copy_to(buffer, length);
        pipe.head = (pipe.head + length) % pipe.bytes.size();
        pipe.size -= length;
        update_pipe(pipe);
        return length;
    }

    const auto reader = pipe.reader.lock();
    if (!reader || reader->closed.load(std::memory_order_acquire)) {
        return -32;  // EPIPE
    }
    if (count > SIZE_MAX - pipe.size || !pipe.grow(pipe.size + count)) {
        return WA_ERR_NOMEM;
    }
    const size_t tail = (pipe.head + pipe.size) % pipe.bytes.size();
    const size_t first = std::min(count, pipe.bytes.size() - tail);
    std::memcpy(pipe.bytes.data() + tail, buffer, first);
    std::memcpy(pipe.bytes.data(), static_cast<const uint8_t*>(buffer) + first, count - first);
    pipe.size += count;
    update_pipe(pipe);
    return count;
}

int32_t pin_external(Descriptor& descriptor, std::shared_ptr<External>& external) {
    std::unique_lock lock(descriptor.mutex, std::defer_lock);
    if (!lock_for_role(lock)) {
        return WA_ERR_AGAIN;
    }
    if (descriptor.closed.load(std::memory_order_acquire)) {
        return WA_ERR_BADF;
    }
    external = descriptor.external;
    return WA_OK;
}

int64_t external_io(Descriptor& descriptor, void* buffer, size_t count, bool write,
                    int64_t offset) {
    std::shared_ptr<External> external;
    if (const auto status = pin_external(descriptor, external); status != WA_OK) {
        return status;
    }
    const auto& ops = external->ops;
    void* context = external->context;
    if (offset >= 0) {
        if (write) {
            return ops.pwrite ? ops.pwrite(context, buffer, count, offset) : -29;  // ESPIPE
        }
        return ops.pread ? ops.pread(context, buffer, count, offset) : -29;
    }
    if (write) {
        return ops.write ? ops.write(context, buffer, count) : WA_ERR_BADF;
    }
    return ops.read ? ops.read(context, buffer, count) : WA_ERR_BADF;
}

int64_t transfer(int32_t fd, void* buffer, size_t count, bool write, int64_t offset = -1) try {
    DescriptorPtr descriptor;
    if (const int32_t status = get(fd, descriptor); status != WA_OK) {
        return status;
    }
    if (offset >= 0 && descriptor->kind != Kind::External) {
        return -29;  // ESPIPE
    }

    for (;;) {
        const uint32_t observed = atomic(descriptor->epoch).load(std::memory_order_acquire);
        if (descriptor->closed.load(std::memory_order_acquire)) {
            return WA_ERR_BADF;
        }
        int64_t delay = -1;
        int64_t result;
        switch (descriptor->kind) {
        case Kind::PipeRead:
        case Kind::PipeWrite:
            result = transfer_pipe(*descriptor, buffer, count, write);
            break;
        case Kind::External:
            result = external_io(*descriptor, buffer, count, write, offset);
            break;
        case Kind::Epoll:
            return WA_ERR_BADF;
        case Kind::Event:
        case Kind::Timer: {
            std::unique_lock lock(descriptor->mutex, std::defer_lock);
            if (!lock_for_role(lock)) {
                return WA_ERR_AGAIN;
            }
            if (descriptor->closed.load(std::memory_order_acquire)) {
                return WA_ERR_BADF;
            }
            if (descriptor->kind == Kind::Timer) {
                if (write) {
                    return WA_ERR_BADF;
                }
                delay = refresh_timer(*descriptor);
                result = read_count(*descriptor, buffer, count, false);
            } else if (write) {
                result = write_eventfd(*descriptor, buffer, count);
            } else {
                result = read_count(*descriptor, buffer, count,
                                    descriptor->flags.load(std::memory_order_relaxed) & WA_EFD_SEMAPHORE);
            }
            break;
        }
        }
        if (result != WA_ERR_AGAIN || wa_kern_is_ui_thread() ||
            descriptor->flags.load(std::memory_order_acquire) & kNonblock) {
            return result;
        }
        wa_futex_wait(&descriptor->epoch, observed, delay);
    }
} catch (const std::bad_alloc&) {
    return WA_ERR_NOMEM;
}

int32_t get_timer(int32_t fd, DescriptorPtr& descriptor) {
    const int32_t status = get(fd, descriptor);
    if (status != WA_OK) {
        return status;
    }
    return descriptor->kind == Kind::Timer ? WA_OK : WA_ERR_INVALID;
}

wa_timerfd_time_t timer_time(const Descriptor& descriptor) {
    const auto& timer = descriptor.timer;
    const int64_t delay = timer.next ? std::max<int64_t>(0, timer.next - clock_ns(timer.clock_id)) : 0;
    return {timer.interval, delay};
}

}  // namespace

External::~External() {
    if (ops.close) {
        ops.close(context);
    }
}

int32_t get(int32_t fd, DescriptorPtr& descriptor) {
    return descriptors.find(fd, descriptor, false);
}

int32_t insert(const DescriptorPtr& descriptor) try {
    return descriptors.insert(descriptor);
} catch (const std::bad_alloc&) {
    return WA_ERR_NOMEM;
}

void signal(uint32_t& epoch) {
    atomic(epoch).fetch_add(1, std::memory_order_release);
    wa_futex_wake(&epoch, UINT32_MAX);
}

int64_t refresh_timer(Descriptor& descriptor) {
    auto& timer = descriptor.timer;
    if (!timer.next) {
        return -1;
    }
    const int64_t now = clock_ns(timer.clock_id);
    if (now < timer.next) {
        return timer.next - now;
    }

    const int64_t elapsed = now - timer.next;
    const uint64_t expired = timer.interval ? 1 + static_cast<uint64_t>(elapsed / timer.interval) : 1;
    descriptor.counter += std::min(expired, UINT64_MAX - descriptor.counter);
    const int64_t delay = timer.interval ? timer.interval - elapsed % timer.interval : 0;
    timer.next = delay && now <= INT64_MAX - delay ? now + delay : 0;
    update_ready(descriptor, WA_EPOLLIN);
    return timer.next ? delay : -1;
}

}  // namespace wa::fd

namespace wa {

bool is_event_fd(int32_t fd) {
    return fd >= fd::kFirstFd;
}

int32_t pipe2(int32_t output[2], uint32_t flags) try {
    if (!output) {
        return WA_ERR_FAULT;
    }
    if (flags & ~(kCloexec | kNonblock)) {
        return WA_ERR_INVALID;
    }
    const auto pipe = std::make_shared<fd::Pipe>();
    const auto reader = std::make_shared<fd::Descriptor>(fd::Kind::PipeRead, flags);
    const auto writer = std::make_shared<fd::Descriptor>(fd::Kind::PipeWrite, flags);
    reader->pipe = writer->pipe = pipe;
    pipe->reader = reader;
    pipe->writer = writer;
    writer->mask.store(WA_EPOLLOUT, std::memory_order_relaxed);
    const int32_t read_fd = fd::insert(reader);
    if (read_fd < 0) {
        return read_fd;
    }
    const int32_t write_fd = fd::insert(writer);
    if (write_fd < 0) {
        event_close(read_fd);
        return write_fd;
    }
    output[0] = read_fd;
    output[1] = write_fd;
    return WA_OK;
} catch (const std::bad_alloc&) {
    return WA_ERR_NOMEM;
}

int64_t event_read(int32_t fd, void* buffer, size_t count) {
    return wa::fd::transfer(fd, buffer, count, false);
}

int64_t event_write(int32_t fd, const void* buffer, size_t count) {
    return wa::fd::transfer(fd, const_cast<void*>(buffer), count, true);
}

int64_t event_positioned(int32_t fd, void* buffer, size_t count, int64_t offset, bool write) {
    return wa::fd::transfer(fd, buffer, count, write, offset);
}

int32_t event_set_nonblock(int32_t fd, bool enabled) {
    fd::DescriptorPtr descriptor;
    if (const auto status = fd::get(fd, descriptor); status != WA_OK) {
        return status;
    }
    if (enabled) {
        descriptor->flags.fetch_or(kNonblock, std::memory_order_release);
    } else {
        descriptor->flags.fetch_and(~kNonblock, std::memory_order_release);
    }
    fd::signal(descriptor->epoch);
    return WA_OK;
}

int32_t event_get_flags(int32_t fd, uint32_t& flags) {
    fd::DescriptorPtr descriptor;
    if (const auto status = fd::get(fd, descriptor); status != WA_OK) {
        return status;
    }
    flags = descriptor->flags.load(std::memory_order_acquire) & (kNonblock | kCloexec);
    switch (descriptor->kind) {
    case fd::Kind::PipeWrite:
        flags |= WA_O_WRONLY;
        break;
    case fd::Kind::Event:
    case fd::Kind::External:
        flags |= WA_O_RDWR;
        break;
    default:
        break;
    }
    return WA_OK;
}

int32_t event_close(int32_t fd) {
    fd::DescriptorPtr descriptor;
    if (const int32_t status = fd::descriptors.find(fd, descriptor, true); status != WA_OK) {
        return status;
    }
    std::shared_ptr<fd::External> external;
    {
        std::lock_guard lock(descriptor->mutex);
        descriptor->closed.store(true, std::memory_order_release);
        fd::update_ready(*descriptor, 0, true);
        descriptor->pollers.clear();
        external = std::move(descriptor->external);
    }
    if (descriptor->pipe) {
        std::lock_guard lock(descriptor->pipe->mutex);
        fd::update_pipe(*descriptor->pipe);
    }
    return WA_OK;
}

}  // namespace wa

extern "C" int32_t wa_eventfd(uint64_t initval, uint32_t flags) try {
    if (initval > wa::fd::kMaxEventCounter || flags & ~(WA_EFD_SEMAPHORE | WA_O_NONBLOCK | WA_O_CLOEXEC)) {
        return WA_ERR_INVALID;
    }
    const auto descriptor = std::make_shared<wa::fd::Descriptor>(wa::fd::Kind::Event, flags);
    descriptor->counter = initval;
    wa::fd::update_eventfd(*descriptor);
    return wa::fd::insert(descriptor);
} catch (const std::bad_alloc&) {
    return WA_ERR_NOMEM;
}

extern "C" int32_t wa_pipe(int32_t output[2]) {
    return wa::pipe2(output, 0);
}

extern "C" int32_t wa_timerfd_create(int32_t clock_id, uint32_t flags) try {
    if ((clock_id != WA_TFD_CLOCK_REALTIME && clock_id != WA_TFD_CLOCK_MONOTONIC &&
         clock_id != WA_TFD_CLOCK_BOOTTIME) || flags & ~(WA_O_NONBLOCK | WA_O_CLOEXEC)) {
        return WA_ERR_INVALID;
    }
    const auto descriptor = std::make_shared<wa::fd::Descriptor>(wa::fd::Kind::Timer, flags);
    descriptor->timer.clock_id = clock_id;
    return wa::fd::insert(descriptor);
} catch (const std::bad_alloc&) {
    return WA_ERR_NOMEM;
}

extern "C" int32_t wa_timerfd_settime(int32_t fd, uint32_t flags,
                                      const wa_timerfd_time_t* new_time, wa_timerfd_time_t* old_time) {
    if (!new_time) {
        return WA_ERR_FAULT;
    }
    const auto time = *new_time;
    if (flags & ~WA_TFD_TIMER_ABSTIME || time.interval_ns < 0 || time.value_ns < 0) {
        return WA_ERR_INVALID;
    }
    wa::fd::DescriptorPtr descriptor;
    if (const auto status = wa::fd::get_timer(fd, descriptor); status != WA_OK) {
        return status;
    }
    std::unique_lock lock(descriptor->mutex, std::defer_lock);
    if (!wa::lock_for_role(lock)) {
        return WA_ERR_AGAIN;
    }
    if (descriptor->closed.load(std::memory_order_acquire)) {
        return WA_ERR_BADF;
    }
    auto& timer = descriptor->timer;
    const int64_t now = wa::clock_ns(timer.clock_id);
    if (old_time) {
        wa::fd::refresh_timer(*descriptor);
        *old_time = wa::fd::timer_time(*descriptor);
    }
    timer.interval = time.interval_ns;
    timer.next = !time.value_ns || flags & WA_TFD_TIMER_ABSTIME
                     ? time.value_ns
                     : now + std::min(time.value_ns, INT64_MAX - now);
    descriptor->counter = 0;
    wa::fd::refresh_timer(*descriptor);
    wa::fd::update_ready(*descriptor, descriptor->counter ? WA_EPOLLIN : 0, true);
    return WA_OK;
}

extern "C" int32_t wa_timerfd_gettime(int32_t fd, wa_timerfd_time_t* time) {
    if (!time) {
        return WA_ERR_FAULT;
    }
    wa::fd::DescriptorPtr descriptor;
    if (const auto status = wa::fd::get_timer(fd, descriptor); status != WA_OK) {
        return status;
    }
    std::unique_lock lock(descriptor->mutex, std::defer_lock);
    if (!wa::lock_for_role(lock)) {
        return WA_ERR_AGAIN;
    }
    if (descriptor->closed.load(std::memory_order_acquire)) {
        return WA_ERR_BADF;
    }
    wa::fd::refresh_timer(*descriptor);
    *time = wa::fd::timer_time(*descriptor);
    return WA_OK;
}

extern "C" int32_t wa_kern_fd_register_external(const wa_kern_external_ops_t* ops, void* context,
                                                uint32_t flags) try {
    if (!ops || flags & ~(WA_O_NONBLOCK | WA_O_CLOEXEC)) {
        return WA_ERR_INVALID;
    }
    const auto descriptor = std::make_shared<wa::fd::Descriptor>(wa::fd::Kind::External, flags);
    const auto external = std::make_shared<wa::fd::External>();
    const uint32_t mask = ops->poll_mask ? ops->poll_mask(context) : 0;
    external->ops = *ops;
    external->context = context;
    descriptor->external = external;
    descriptor->mask.store(mask & wa::fd::kEvents, std::memory_order_relaxed);
    const int32_t fd = wa::fd::insert(descriptor);
    if (fd < 0) {
        external->ops.close = nullptr;
    }
    return fd;
} catch (const std::bad_alloc&) {
    return WA_ERR_NOMEM;
}

extern "C" int32_t wa_kern_fd_notify(int32_t fd, uint32_t events) {
    if (events & ~wa::fd::kEvents) {
        return WA_ERR_INVALID;
    }
    wa::fd::DescriptorPtr descriptor;
    if (const auto status = wa::fd::get(fd, descriptor); status != WA_OK) {
        return status;
    }
    {
        std::unique_lock lock(descriptor->mutex, std::defer_lock);
        if (!wa::lock_for_role(lock)) {
            return WA_ERR_AGAIN;
        }
        if (descriptor->kind != wa::fd::Kind::External) {
            return WA_ERR_INVALID;
        }
        if (descriptor->closed.load(std::memory_order_acquire)) {
            return WA_ERR_BADF;
        }
        wa::fd::update_ready(*descriptor, events, true);
    }
    wa::notify_ui(static_cast<uint64_t>(fd));
    return WA_OK;
}

extern "C" int64_t wa_kern_fd_ioctl(int32_t fd, uint64_t request, uint64_t argument) {
    wa::fd::DescriptorPtr descriptor;
    if (const auto status = wa::fd::get(fd, descriptor); status != WA_OK) {
        return status;
    }
    std::shared_ptr<wa::fd::External> external;
    if (const auto status = wa::fd::pin_external(*descriptor, external); status != WA_OK) {
        return status;
    }
    return external && external->ops.ioctl
               ? external->ops.ioctl(external->context, request, argument)
               : -25;  // ENOTTY
}
