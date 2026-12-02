#include "fd_table.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <shared_mutex>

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

}  // namespace wa::fd

struct wa_kern_fd_table {
    struct Slot {
        wa::fd::DescriptorPtr descriptor;
        uint32_t flags = 0;
    };

    wa::SharedMutex mutex;
    std::map<int32_t, Slot> slots;
    int64_t lowest = 0;
    const std::shared_ptr<wa::fd::Epoch> activity = std::make_shared<wa::fd::Epoch>();

    // The caller holds mutex exclusively. Consecutive allocations at the
    // low end advance the hint without revisiting any occupied descriptors.
    int32_t allocate(const wa::fd::DescriptorPtr& descriptor, uint32_t flags, int32_t minimum) {
        int64_t candidate = std::max<int64_t>(lowest, minimum);
        if (candidate > INT32_MAX) return -24; // EMFILE.
        auto it = slots.lower_bound(candidate);
        while (it != slots.end() && it->first == candidate) {
            ++it;
            ++candidate;
        }
        if (candidate > INT32_MAX) return -24;
        slots.emplace_hint(it, candidate, Slot{descriptor, flags});
        ++descriptor->slots;
        if (minimum <= lowest) lowest = candidate + 1;
        return static_cast<int32_t>(candidate);
    }
};

namespace wa::fd {
namespace {

constexpr uint64_t kMaxEventCounter = UINT64_MAX - 1;
constexpr uint32_t kStatusFlags = WA_O_NONBLOCK | WA_O_APPEND | 0x2000 | 0x4000 | 0x40000;
constexpr uint32_t kReadNormal = 0x040;
constexpr uint32_t kWriteNormal = 0x100;

uint32_t descriptor_flags(uint32_t open_flags) {
    return open_flags & WA_O_CLOEXEC ? WA_FD_CLOEXEC : 0;
}

uint32_t with_normal_events(uint32_t events) {
    return events | (events & WA_EPOLLIN ? kReadNormal : 0) |
           (events & WA_EPOLLOUT ? kWriteNormal : 0);
}

void update_ready(Descriptor& descriptor, uint32_t mask, uint32_t pulses = 0,
                  bool force = false, bool local = true) {
    // The readiness lock protects both edge generations and subscriptions.
    // Producers only touch a poller's epochs, so they can run while it scans.
    const auto previous = std::exchange(descriptor.mask, mask);
    const uint32_t raised = (mask & ~previous) | (mask & pulses);
    if (!raised && previous == mask && !force) return;
    const auto sequence = ++descriptor.sequence;
    for (auto bits = raised; bits; bits &= bits - 1) {
        descriptor.edges[std::countr_zero(bits)] = sequence;
    }
    if (local && raised) descriptor.local_sequence = sequence;
    descriptor.epoch.signal();
    bool local_notified = false;
    std::erase_if(descriptor.pollers, [&](const auto& weak) {
        const auto watch = weak.lock();
        const auto poller = watch ? watch->poller.lock() : nullptr;
        if (!poller || poller->closed.load(std::memory_order_acquire)) return true;
        const auto interest = watch->interest.load(std::memory_order_relaxed);
        if (interest && (force || (interest & raised))) {
            if (local && (interest & raised)) {
                poller->local_epoch.fetch_add(1, std::memory_order_release);
                local_notified = true;
            }
            poller->epoch.signal();
        }
        return false;
    });
    if (local_notified) descriptor.activity->local.fetch_add(1, std::memory_order_release);
    descriptor.activity->signal();
}

void update_eventfd(Descriptor& descriptor, uint32_t pulses = 0, bool force = false) {
    std::lock_guard lock(descriptor.ready_mutex);
    update_ready(descriptor, with_normal_events((descriptor.counter ? WA_EPOLLIN : 0) |
                     (descriptor.counter < kMaxEventCounter ? WA_EPOLLOUT : 0)),
                 with_normal_events(pulses), force);
}

void update_pipe(Pipe& pipe, bool wrote = false) {
    const auto reader = pipe.reader.lock();
    const auto writer = pipe.writer.lock();
    const bool can_read = reader && !reader->closed.load(std::memory_order_acquire);
    const bool can_write = writer && !writer->closed.load(std::memory_order_acquire);
    if (can_read) {
        std::lock_guard lock(reader->ready_mutex);
        update_ready(*reader, with_normal_events((pipe.size ? WA_EPOLLIN : 0) |
                                                (can_write ? 0 : WA_EPOLLHUP)),
                     wrote ? with_normal_events(WA_EPOLLIN) : 0);
    }
    if (can_write) {
        std::lock_guard lock(writer->ready_mutex);
        update_ready(*writer, with_normal_events(WA_EPOLLOUT | (can_read ? 0 : WA_EPOLLERR)));
    }
}

// Mark the last close while still holding the table lock. A concurrent dup
// therefore cannot resurrect the open file description under a new number.
DescriptorPtr release_slot(DescriptorPtr descriptor) {
    if (!descriptor || --descriptor->slots) return nullptr;
    descriptor->closed.store(true, std::memory_order_release);
    return descriptor;
}

void finish_close(const DescriptorPtr& descriptor) {
    if (!descriptor) return;
    {
        std::lock_guard lock(descriptor->ready_mutex);
        update_ready(*descriptor, 0, 0, true);
    }
    detach_watches(*descriptor);
    if (descriptor->pipe) {
        std::lock_guard lock(descriptor->pipe->mutex);
        update_pipe(*descriptor->pipe);
    }
}

void replace(wa_kern_fd_table_t& table, int32_t fd, const DescriptorPtr& descriptor,
             uint32_t flags, DescriptorPtr& previous) {
    auto& slot = table.slots.try_emplace(fd).first->second;
    ++descriptor->slots;
    previous = release_slot(std::move(slot.descriptor));
    slot = {descriptor, flags};
    if (fd == table.lowest) ++table.lowest;
}

int32_t dup_to(wa_kern_fd_table_t* table, int32_t fd, int32_t target,
               uint32_t flags, bool allow_equal) try {
    if (!table) return WA_ERR_BADF;
    if (flags & ~WA_O_CLOEXEC || (fd == target && !allow_equal)) return WA_ERR_INVALID;
    if (target < 0) return WA_ERR_BADF;
    DescriptorPtr previous;
    {
        std::lock_guard lock(table->mutex);
        const auto it = table->slots.find(fd);
        if (it == table->slots.end()) return WA_ERR_BADF;
        if (fd == target) return target;
        replace(*table, target, it->second.descriptor, descriptor_flags(flags), previous);
    }
    table->activity->signal();
    finish_close(previous);
    return target;
} catch (const std::bad_alloc&) {
    return WA_ERR_NOMEM;
}

int64_t refresh_timer(Descriptor& descriptor) {
    auto& timer = descriptor.timer;
    if (!timer.next) return -1;
    const auto now = clock_ns(timer.running_clock);
    if (now < timer.next) return timer.next - now;

    const auto elapsed = now - timer.next;
    const uint64_t expired = timer.interval ? 1 + static_cast<uint64_t>(elapsed / timer.interval) : 1;
    descriptor.counter += std::min(expired, UINT64_MAX - descriptor.counter);
    const int64_t delay = timer.interval ? timer.interval - elapsed % timer.interval : 0;
    timer.next = delay && now <= INT64_MAX - delay ? now + delay : 0;
    std::lock_guard lock(descriptor.ready_mutex);
    update_ready(descriptor, with_normal_events(WA_EPOLLIN), with_normal_events(WA_EPOLLIN));
    return timer.next ? delay : -1;
}

wa_timerfd_time_t timer_time(const Descriptor& descriptor) {
    const auto& timer = descriptor.timer;
    const auto delay = timer.next ? std::max<int64_t>(0, timer.next - clock_ns(timer.running_clock)) : 0;
    return {timer.interval, delay};
}

int64_t read_count(Descriptor& descriptor, void* buffer, size_t count) {
    if (count < sizeof(uint64_t)) return WA_ERR_INVALID;
    if (!descriptor.counter) return WA_ERR_AGAIN;
    const uint64_t value = descriptor.semaphore ? 1 : descriptor.counter;
    std::memcpy(buffer, &value, sizeof(value));
    descriptor.counter -= value;
    if (descriptor.kind == Kind::Event) {
        update_eventfd(descriptor, WA_EPOLLOUT, true);
    } else {
        std::lock_guard lock(descriptor.ready_mutex);
        update_ready(descriptor, 0);
    }
    return sizeof(value);
}

int64_t write_eventfd(Descriptor& descriptor, const void* buffer, size_t count) {
    if (count < sizeof(uint64_t)) return WA_ERR_INVALID;
    uint64_t value;
    std::memcpy(&value, buffer, sizeof(value));
    if (value > kMaxEventCounter) return WA_ERR_INVALID;
    if (descriptor.counter > kMaxEventCounter - value) return WA_ERR_AGAIN;
    if (value) {
        descriptor.counter += value;
        update_eventfd(descriptor, WA_EPOLLIN);
    }
    return sizeof(value);
}

int64_t transfer_pipe(Descriptor& descriptor, void* buffer, size_t count, bool write) {
    if (write != (descriptor.kind == Kind::PipeWrite)) return WA_ERR_BADF;
    auto& pipe = *descriptor.pipe;
    std::unique_lock lock(pipe.mutex, std::defer_lock);
    if (!lock_for_role(lock)) return WA_ERR_AGAIN;
    if (descriptor.closed.load(std::memory_order_acquire)) return WA_ERR_BADF;
    if (!count) return 0;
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
    if (!reader || reader->closed.load(std::memory_order_acquire)) return -32; // EPIPE.
    if (count > SIZE_MAX - pipe.size || !pipe.grow(pipe.size + count)) return WA_ERR_NOMEM;
    const size_t tail = (pipe.head + pipe.size) % pipe.bytes.size();
    const size_t first = std::min(count, pipe.bytes.size() - tail);
    std::memcpy(pipe.bytes.data() + tail, buffer, first);
    std::memcpy(pipe.bytes.data(), static_cast<const uint8_t*>(buffer) + first, count - first);
    pipe.size += count;
    update_pipe(pipe, true);
    return count;
}

int64_t external_io(External& external, void* buffer, size_t count, bool write, int64_t offset) {
    const auto& ops = external.backend.ops;
    if (offset >= 0) {
        if (write) return ops.pwrite ? ops.pwrite(external.context, buffer, count, offset) : -29;
        return ops.pread ? ops.pread(external.context, buffer, count, offset) : -29;
    }
    if (write) return ops.write ? ops.write(external.context, buffer, count) : WA_ERR_BADF;
    return ops.read ? ops.read(external.context, buffer, count) : WA_ERR_BADF;
}

}  // namespace

External::~External() {
    if (backend.ops.close) backend.ops.close(context);
}

void Epoch::signal() {
    atomic(word).fetch_add(1, std::memory_order_release);
    wa_futex_wake(&word, UINT32_MAX);
    notify_ui(reinterpret_cast<uintptr_t>(&word));
}

int64_t shorter(int64_t a, int64_t b) {
    if (a < 0) return b;
    return b < 0 ? a : std::min(a, b);
}

DescriptorPtr get(wa_kern_fd_table_t* table, int32_t fd) {
    if (!table) return nullptr;
    std::shared_lock lock(table->mutex);
    const auto it = table->slots.find(fd);
    return it == table->slots.end() ? nullptr : it->second.descriptor;
}

DescriptorPtr make(wa_kern_fd_table_t* table, Kind kind, uint32_t flags) {
    if (!table) throw std::bad_alloc();
    return std::make_shared<Descriptor>(kind, flags & ~WA_O_CLOEXEC, table->activity);
}

int32_t insert(wa_kern_fd_table_t* table, const DescriptorPtr& descriptor, uint32_t flags) try {
    int32_t fd;
    {
        std::lock_guard lock(table->mutex);
        fd = table->allocate(descriptor, descriptor_flags(flags), 0);
    }
    if (fd >= 0) table->activity->signal();
    return fd;
} catch (const std::bad_alloc&) {
    return WA_ERR_NOMEM;
}

int32_t register_external(wa_kern_fd_table_t* table, const wa_kern_fd_backend_t& backend,
                          void* context, uint32_t flags, const void* type, int32_t target,
                          DescriptorPtr* installed) try {
    if (!table) return WA_ERR_INVALID;
    auto descriptor = make(table, Kind::External, flags);
    descriptor->external = std::make_unique<External>();
    auto& external = *descriptor->external;
    external.context = context;
    external.type = type;
    external.backend = backend;
    external.backend.ops.close = nullptr; // Ownership transfers at publication.
    if (backend.ops.poll_mask) descriptor->mask = backend.ops.poll_mask(context) & kEvents;
    DescriptorPtr previous;
    int32_t fd = target;
    {
        std::lock_guard lock(table->mutex);
        if (target < 0) {
            fd = table->allocate(descriptor, descriptor_flags(flags), 0);
            if (fd < 0) return fd;
        } else {
            replace(*table, target, descriptor, descriptor_flags(flags), previous);
        }
        external.backend.ops.close = backend.ops.close;
    }
    if (installed) *installed = descriptor;
    table->activity->signal();
    finish_close(previous);
    return fd;
} catch (const std::bad_alloc&) {
    return WA_ERR_NOMEM;
}

int32_t notify(const DescriptorPtr& descriptor, uint32_t mask, uint32_t pulses, bool local, bool force) {
    if ((mask | pulses) & ~kEvents) return WA_ERR_INVALID;
    if (!descriptor) return WA_ERR_BADF;
    if (descriptor->kind != Kind::External) return WA_ERR_INVALID;
    std::lock_guard lock(descriptor->ready_mutex);
    if (descriptor->closed.load(std::memory_order_acquire)) return WA_ERR_BADF;
    update_ready(*descriptor, mask, pulses, force, local);
    return WA_OK;
}

uint32_t table_epoch(wa_kern_fd_table_t* table) {
    return table->activity->load();
}

const uint32_t* table_epoch_address(wa_kern_fd_table_t* table) {
    return &table->activity->word;
}

uint32_t table_local_epoch(wa_kern_fd_table_t* table) {
    return table->activity->local.load(std::memory_order_acquire);
}

void refresh(Descriptor& descriptor, int64_t& next_deadline) {
    if (descriptor.kind == Kind::Timer) {
        std::unique_lock lock(descriptor.mutex, std::defer_lock);
        const auto delay = lock_for_role(lock) ? refresh_timer(descriptor) : kSampleIntervalNs;
        next_deadline = shorter(next_deadline, deadline_ns(delay));
    } else if (descriptor.external && descriptor.external->backend.sample_poll) {
        next_deadline = shorter(next_deadline, deadline_ns(kSampleIntervalNs));
        auto& external = *descriptor.external;
        if (!external.backend.ops.poll_mask) return;
        std::unique_lock sample(external.sample_mutex, std::defer_lock);
        if (!lock_for_role(sample)) return;
        const auto mask = external.backend.ops.poll_mask(external.context) & kEvents;
        std::lock_guard lock(descriptor.ready_mutex);
        if (!descriptor.closed.load(std::memory_order_acquire))
            update_ready(descriptor, mask, 0, false, false);
    }
}

int64_t transfer(const DescriptorPtr& descriptor, void* buffer, size_t count, bool write,
                 int64_t offset, bool cooperative, int64_t* next_deadline) try {
    if (!descriptor) return WA_ERR_BADF;
    if (!buffer && count) return WA_ERR_FAULT;
    if (offset >= 0 && !descriptor->external) return -29; // ESPIPE.
    for (;;) {
        const uint32_t observed = descriptor->epoch.load();
        if (descriptor->closed.load(std::memory_order_acquire)) return WA_ERR_BADF;
        int64_t delay = -1;
        int64_t result;
        switch (descriptor->kind) {
        case Kind::PipeRead:
        case Kind::PipeWrite:
            result = transfer_pipe(*descriptor, buffer, count, write);
            if (result == WA_ERR_AGAIN && wa_kern_is_ui_thread()) delay = kSampleIntervalNs;
            break;
        case Kind::External:
            result = external_io(*descriptor->external, buffer, count, write, offset);
            if (descriptor->external->backend.sample_poll) delay = kSampleIntervalNs;
            break;
        case Kind::Epoll:
            return WA_ERR_INVALID;
        case Kind::Event:
        case Kind::Timer: {
            std::unique_lock lock(descriptor->mutex, std::defer_lock);
            if (!lock_for_role(lock)) {
                result = WA_ERR_AGAIN;
                delay = kSampleIntervalNs;
                break;
            }
            if (descriptor->closed.load(std::memory_order_acquire)) return WA_ERR_BADF;
            if (descriptor->kind == Kind::Timer) {
                if (write) return WA_ERR_INVALID;
                delay = refresh_timer(*descriptor);
                result = read_count(*descriptor, buffer, count);
            } else {
                result = write ? write_eventfd(*descriptor, buffer, count)
                               : read_count(*descriptor, buffer, count);
            }
            break;
        }
        }
        if (next_deadline) *next_deadline = deadline_ns(delay);
        if (result != WA_ERR_AGAIN || cooperative || wa_kern_is_ui_thread() ||
            descriptor->flags.load(std::memory_order_acquire) & WA_O_NONBLOCK) return result;
        wa_futex_wait(&descriptor->epoch.word, observed, delay);
    }
} catch (const std::bad_alloc&) {
    return WA_ERR_NOMEM;
}

int32_t poll(wa_kern_fd_table_t* table, std::span<wa_kern_pollfd_t> fds, int64_t& next_deadline) {
    int32_t count = 0;
    for (auto& fd : fds) {
        fd.revents = 0;
        if (fd.fd < 0) continue;
        const auto descriptor = get(table, fd.fd);
        if (!descriptor || descriptor->closed.load(std::memory_order_acquire)) {
            fd.revents = WA_POLLNVAL;
        } else if (descriptor->epoll) {
            const auto ready = epoll_scan(descriptor, {}, next_deadline);
            if (ready > 0) fd.revents = with_normal_events(WA_EPOLLIN) & fd.events;
        } else {
            refresh(*descriptor, next_deadline);
            std::lock_guard lock(descriptor->ready_mutex);
            fd.revents = descriptor->mask & (fd.events | kAlways);
        }
        count += fd.revents != 0;
    }
    return count;
}

}  // namespace wa::fd

using namespace wa::fd;

extern "C" wa_kern_fd_table_t* wa_kern_fd_table_create() try {
    auto table = std::make_unique<wa_kern_fd_table_t>();
    const wa_kern_fd_backend_t empty{};
    for (int32_t fd = 0; fd < 3; ++fd) {
        if (register_external(table.get(), empty, nullptr, fd == 0 ? WA_O_RDONLY : WA_O_WRONLY) < 0)
            return nullptr;
    }
    return table.release();
} catch (const std::bad_alloc&) {
    return nullptr;
}

extern "C" void wa_kern_fd_table_destroy(wa_kern_fd_table_t* table) {
    if (!table) return;
    decltype(table->slots) slots;
    {
        std::lock_guard lock(table->mutex);
        slots.swap(table->slots);
        for (auto& [fd, slot] : slots) slot.descriptor = release_slot(std::move(slot.descriptor));
    }
    table->activity->signal();
    for (auto& [fd, slot] : slots) finish_close(slot.descriptor);
    delete table;
}

int32_t wa::fd::close(wa_kern_fd_table_t* table, int32_t fd, const DescriptorPtr& expected) {
    DescriptorPtr previous;
    {
        std::lock_guard lock(table->mutex);
        const auto it = table->slots.find(fd);
        if (it == table->slots.end() || (expected && it->second.descriptor != expected)) return WA_ERR_BADF;
        previous = release_slot(std::move(it->second.descriptor));
        table->slots.erase(it);
        table->lowest = std::min<int64_t>(table->lowest, fd);
    }
    table->activity->signal();
    finish_close(previous);
    return WA_OK;
}

extern "C" int32_t wa_kern_fd_table_close(wa_kern_fd_table_t* table, int32_t fd) {
    return table ? wa::fd::close(table, fd) : WA_ERR_BADF;
}

extern "C" int32_t wa_kern_fd_table_dup(wa_kern_fd_table_t* table, int32_t fd) {
    return wa_kern_fd_table_fcntl(table, fd, WA_F_DUPFD, 0);
}

extern "C" int32_t wa_kern_fd_table_dup2(wa_kern_fd_table_t* table, int32_t fd, int32_t target) {
    return dup_to(table, fd, target, 0, true);
}

extern "C" int32_t wa_kern_fd_table_dup3(wa_kern_fd_table_t* table, int32_t fd, int32_t target,
                                        uint32_t flags) {
    return dup_to(table, fd, target, flags, false);
}

int32_t wa::fd::set_status_flags(const DescriptorPtr& descriptor, uint32_t argument, uint32_t mask) try {
    if (!descriptor) return WA_ERR_BADF;
    std::lock_guard lock(descriptor->mutex);
    const auto old = descriptor->flags.load(std::memory_order_relaxed);
    mask &= kStatusFlags;
    const auto flags = (old & ~mask) | (argument & mask);
    if (const auto& external = descriptor->external; external && external->backend.set_status_flags) {
        const auto result = external->backend.set_status_flags(external->context, flags);
        if (result < 0) return result;
    }
    descriptor->flags.store(flags, std::memory_order_release);
    descriptor->epoch.signal();
    return WA_OK;
} catch (const std::bad_alloc&) {
    return WA_ERR_NOMEM;
}

extern "C" int32_t wa_kern_fd_table_fcntl(wa_kern_fd_table_t* table, int32_t fd, int32_t command,
                                          int32_t argument) try {
    if (!table) return WA_ERR_BADF;
    if (command == WA_F_SETFL) return set_status_flags(get(table, fd), argument);
    if (command == WA_F_GETFL) {
        const auto descriptor = get(table, fd);
        return descriptor ? static_cast<int32_t>(descriptor->flags.load(std::memory_order_acquire)) : WA_ERR_BADF;
    }
    int32_t duplicate;
    {
        std::lock_guard lock(table->mutex);
        const auto it = table->slots.find(fd);
        if (it == table->slots.end()) return WA_ERR_BADF;
        switch (command) {
        case WA_F_GETFD:
            return it->second.flags;
        case WA_F_SETFD:
            it->second.flags = argument & WA_FD_CLOEXEC;
            return WA_OK;
        case WA_F_DUPFD:
        case WA_F_DUPFD_CLOEXEC:
            if (argument < 0) return WA_ERR_INVALID;
            duplicate = table->allocate(it->second.descriptor,
                command == WA_F_DUPFD_CLOEXEC ? WA_FD_CLOEXEC : 0, argument);
            break;
        default:
            return WA_ERR_INVALID;
        }
    }
    if (duplicate >= 0) table->activity->signal();
    return duplicate;
} catch (const std::bad_alloc&) {
    return WA_ERR_NOMEM;
}

extern "C" int32_t wa_kern_fd_table_eventfd(wa_kern_fd_table_t* table, uint64_t value,
                                             uint32_t flags) try {
    if (value > kMaxEventCounter || flags & ~(WA_EFD_SEMAPHORE | WA_O_NONBLOCK | WA_O_CLOEXEC))
        return WA_ERR_INVALID;
    const auto descriptor = make(table, Kind::Event, (flags & ~WA_EFD_SEMAPHORE) | WA_O_RDWR);
    descriptor->counter = value;
    descriptor->semaphore = flags & WA_EFD_SEMAPHORE;
    descriptor->mask = with_normal_events((value ? WA_EPOLLIN : 0) |
                                           (value < kMaxEventCounter ? WA_EPOLLOUT : 0));
    return insert(table, descriptor, flags);
} catch (const std::bad_alloc&) {
    return WA_ERR_NOMEM;
}

extern "C" int32_t wa_kern_fd_table_pipe2(wa_kern_fd_table_t* table, int32_t output[2],
                                           uint32_t flags) try {
    if (!output) return WA_ERR_FAULT;
    if (flags & ~(WA_O_CLOEXEC | WA_O_NONBLOCK)) return WA_ERR_INVALID;
    const auto pipe = std::make_shared<Pipe>();
    const auto reader = make(table, Kind::PipeRead, flags | WA_O_RDONLY);
    const auto writer = make(table, Kind::PipeWrite, flags | WA_O_WRONLY);
    reader->pipe = writer->pipe = pipe;
    pipe->reader = reader;
    pipe->writer = writer;
    writer->mask = with_normal_events(WA_EPOLLOUT);
    int32_t read_fd, write_fd;
    {
        std::lock_guard lock(table->mutex);
        read_fd = table->allocate(reader, descriptor_flags(flags), 0);
        if (read_fd < 0) return read_fd;
        const auto rollback = [&] {
            table->slots.erase(read_fd);
            table->lowest = read_fd;
        };
        try {
            write_fd = table->allocate(writer, descriptor_flags(flags), 0);
        } catch (...) {
            rollback();
            throw;
        }
        if (write_fd < 0) {
            rollback();
            return write_fd;
        }
    }
    table->activity->signal();
    output[0] = read_fd;
    output[1] = write_fd;
    return WA_OK;
} catch (const std::bad_alloc&) {
    return WA_ERR_NOMEM;
}

extern "C" int32_t wa_kern_fd_table_timerfd_create(wa_kern_fd_table_t* table, int32_t clock_id,
                                                    uint32_t flags) try {
    if ((clock_id != WA_TFD_CLOCK_REALTIME && clock_id != WA_TFD_CLOCK_MONOTONIC &&
         clock_id != WA_TFD_CLOCK_BOOTTIME) || flags & ~(WA_O_NONBLOCK | WA_O_CLOEXEC))
        return WA_ERR_INVALID;
    const auto descriptor = make(table, Kind::Timer, flags | WA_O_RDWR);
    descriptor->timer.clock_id = clock_id;
    return insert(table, descriptor, flags);
} catch (const std::bad_alloc&) {
    return WA_ERR_NOMEM;
}

extern "C" int32_t wa_kern_fd_table_timerfd_settime(wa_kern_fd_table_t* table, int32_t fd,
                    uint32_t flags, const wa_timerfd_time_t* new_time, wa_timerfd_time_t* old_time) {
    if (!new_time) return WA_ERR_FAULT;
    const auto time = *new_time;
    if (flags & ~WA_TFD_TIMER_ABSTIME || time.interval_ns < 0 || time.value_ns < 0)
        return WA_ERR_INVALID;
    const auto descriptor = get(table, fd);
    if (!descriptor) return WA_ERR_BADF;
    if (descriptor->kind != Kind::Timer) return WA_ERR_INVALID;
    std::lock_guard lock(descriptor->mutex);
    if (descriptor->closed.load(std::memory_order_acquire)) return WA_ERR_BADF;
    if (old_time) {
        refresh_timer(*descriptor);
        *old_time = timer_time(*descriptor);
    }
    auto& timer = descriptor->timer;
    const bool absolute = flags & WA_TFD_TIMER_ABSTIME;
    timer.running_clock = !absolute && timer.clock_id == WA_TFD_CLOCK_REALTIME
        ? WA_TFD_CLOCK_MONOTONIC : timer.clock_id;
    const int64_t now = wa::clock_ns(timer.running_clock);
    timer.interval = time.interval_ns;
    timer.next = !time.value_ns || absolute ? time.value_ns
                                           : now + std::min(time.value_ns, INT64_MAX - now);
    descriptor->counter = 0;
    refresh_timer(*descriptor);
    std::lock_guard ready(descriptor->ready_mutex);
    update_ready(*descriptor, descriptor->counter ? with_normal_events(WA_EPOLLIN) : 0, 0, true);
    return WA_OK;
}

extern "C" int32_t wa_kern_fd_table_timerfd_gettime(wa_kern_fd_table_t* table, int32_t fd,
                                                      wa_timerfd_time_t* time) {
    if (!time) return WA_ERR_FAULT;
    const auto descriptor = get(table, fd);
    if (!descriptor) return WA_ERR_BADF;
    if (descriptor->kind != Kind::Timer) return WA_ERR_INVALID;
    std::lock_guard lock(descriptor->mutex);
    if (descriptor->closed.load(std::memory_order_acquire)) return WA_ERR_BADF;
    refresh_timer(*descriptor);
    *time = timer_time(*descriptor);
    return WA_OK;
}

extern "C" int32_t wa_kern_fd_table_register_external(wa_kern_fd_table_t* table,
                    const wa_kern_fd_backend_t* backend, void* context, uint32_t flags) {
    if (!backend) return WA_ERR_INVALID;
    return register_external(table, *backend, context, flags);
}

extern "C" int32_t wa_kern_fd_table_notify(wa_kern_fd_table_t* table, int32_t fd, uint32_t events) {
    return notify(get(table, fd), events, 0, false, true);
}

extern "C" int64_t wa_kern_fd_table_read(wa_kern_fd_table_t* table, int32_t fd, void* buffer, size_t count) {
    return transfer(get(table, fd), buffer, count, false, -1, false);
}

extern "C" int64_t wa_kern_fd_table_write(wa_kern_fd_table_t* table, int32_t fd,
                                            const void* buffer, size_t count) {
    return transfer(get(table, fd), const_cast<void*>(buffer), count, true, -1, false);
}

extern "C" int64_t wa_kern_fd_table_pread(wa_kern_fd_table_t* table, int32_t fd, void* buffer,
                                            size_t count, int64_t offset) {
    return offset < 0 ? WA_ERR_INVALID : transfer(get(table, fd), buffer, count, false, offset, false);
}

extern "C" int64_t wa_kern_fd_table_pwrite(wa_kern_fd_table_t* table, int32_t fd, const void* buffer,
                                             size_t count, int64_t offset) {
    return offset < 0 ? WA_ERR_INVALID :
           transfer(get(table, fd), const_cast<void*>(buffer), count, true, offset, false);
}

extern "C" int64_t wa_kern_fd_table_ioctl(wa_kern_fd_table_t* table, int32_t fd, uint64_t request,
                                            uint64_t argument) {
    const auto descriptor = get(table, fd);
    if (!descriptor) return WA_ERR_BADF;
    if (const auto& external = descriptor->external; external && external->backend.ops.ioctl)
        return external->backend.ops.ioctl(external->context, request, argument);
    if (request == 0x541b && descriptor->pipe) { // Linux FIONREAD.
        if (!argument) return WA_ERR_FAULT;
        std::lock_guard lock(descriptor->pipe->mutex);
        const auto bytes = static_cast<int32_t>(std::min<size_t>(descriptor->pipe->size, INT32_MAX));
        std::memcpy(reinterpret_cast<void*>(argument), &bytes, sizeof(bytes));
        return WA_OK;
    }
    return -25; // ENOTTY.
}

int64_t wa::fd::seek(const DescriptorPtr& descriptor, int64_t offset, int32_t whence) {
    if (!descriptor) return WA_ERR_BADF;
    const auto& external = descriptor->external;
    return external && external->backend.seek ? external->backend.seek(external->context, offset, whence)
                                               : -29; // ESPIPE.
}

extern "C" int64_t wa_kern_fd_table_seek(wa_kern_fd_table_t* table, int32_t fd, int64_t offset,
                                           int32_t whence) {
    return wa::fd::seek(get(table, fd), offset, whence);
}

int32_t wa::fd::stat(const DescriptorPtr& descriptor, wa_stat_t* out) {
    if (!out) return WA_ERR_FAULT;
    if (!descriptor) return WA_ERR_BADF;
    if (const auto& external = descriptor->external; external && external->backend.stat)
        return external->backend.stat(external->context, out);
    *out = {0, (descriptor->pipe ? 0010000u : 0u) | 0600u, 0, 0};
    return WA_OK;
}

extern "C" int32_t wa_kern_fd_table_stat(wa_kern_fd_table_t* table, int32_t fd, wa_stat_t* out) {
    return wa::fd::stat(get(table, fd), out);
}

int32_t wa::fd::truncate(const DescriptorPtr& descriptor, int64_t length) {
    if (length < 0) return WA_ERR_INVALID;
    if (!descriptor) return WA_ERR_BADF;
    const auto& external = descriptor->external;
    return external && external->backend.truncate ? external->backend.truncate(external->context, length)
                                                   : WA_ERR_INVALID;
}

extern "C" int32_t wa_kern_fd_table_truncate(wa_kern_fd_table_t* table, int32_t fd, int64_t length) {
    return wa::fd::truncate(get(table, fd), length);
}

int32_t wa::fd::sync(const DescriptorPtr& descriptor) {
    if (!descriptor) return WA_ERR_BADF;
    const auto& external = descriptor->external;
    return external && external->backend.sync ? external->backend.sync(external->context) : WA_ERR_INVALID;
}

extern "C" int32_t wa_kern_fd_table_sync(wa_kern_fd_table_t* table, int32_t fd) {
    return wa::fd::sync(get(table, fd));
}

extern "C" int32_t wa_kern_fd_table_flock(wa_kern_fd_table_t* table, int32_t fd, int32_t operation) {
    const auto descriptor = get(table, fd);
    if (!descriptor) return WA_ERR_BADF;
    const auto& external = descriptor->external;
    return external && external->backend.flock ? external->backend.flock(external->context, operation)
                                                : WA_ERR_INVALID;
}

extern "C" int32_t wa_kern_fd_table_poll(wa_kern_fd_table_t* table, wa_kern_pollfd_t* fds,
                                           size_t count, int64_t timeout_ns) {
    if (!table) return WA_ERR_BADF;
    if (!fds && count) return WA_ERR_FAULT;
    if (count > INT32_MAX) return WA_ERR_INVALID;
    const auto deadline = wa::deadline_ns(timeout_ns);
    const auto activity = table->activity;
    for (;;) {
        const auto observed = activity->load();
        int64_t next = -1;
        const auto ready = poll(table, {fds, count}, next);
        const auto remaining = wa::remaining_ns(deadline);
        if (ready || remaining == 0) return ready;
        if (wa_kern_is_ui_thread()) return WA_ERR_AGAIN;
        wa_futex_wait(&activity->word, observed, wa::remaining_ns(shorter(next, deadline)));
    }
}
