#include "fd_table.h"

#include <algorithm>
#include <bit>

namespace wa::fd {
namespace {

uint32_t ready_events(const Watch& watch, const Descriptor& target) {
    const uint32_t events = target.mask & (watch.event.events | kAlways);
    if (!(watch.event.events & WA_EPOLLET) || watch.initial) return events;
    for (auto bits = events; bits; bits &= bits - 1) {
        if (target.edges[std::countr_zero(bits)] > watch.seen) return events;
    }
    return 0;
}

void unsubscribe(Descriptor& target, const Watch* watch) {
    std::erase_if(target.pollers, [&](const auto& weak) {
        const auto candidate = weak.lock();
        return !candidate || candidate.get() == watch;
    });
}

void erase_watch(Epoll& epoll, std::vector<std::shared_ptr<Watch>>::iterator watch) {
    const size_t index = watch - epoll.watches.begin();
    epoll.watches.erase(watch);
    if (index < epoll.cursor) --epoll.cursor;
    if (epoll.cursor >= epoll.watches.size()) epoll.cursor = 0;
}

void arm(Watch& watch, const wa_epoll_event_t& event, const Descriptor& target) {
    watch.event = event;
    watch.initial = true;
    watch.armed = true;
    watch.local_seen = target.local_sequence;
    watch.interest.store((event.events & kEvents) | kAlways, std::memory_order_relaxed);
}

}  // namespace

void remove_watch(Descriptor& poller, const std::shared_ptr<Watch>& watch) {
    std::lock_guard lock(poller.mutex);
    auto& epoll = *poller.epoll;
    const auto it = std::find(epoll.watches.begin(), epoll.watches.end(), watch);
    if (it != epoll.watches.end()) erase_watch(epoll, it);
}

void detach_watches(Descriptor& descriptor) {
    std::vector<std::weak_ptr<Watch>> subscribers;
    {
        std::lock_guard lock(descriptor.ready_mutex);
        subscribers.swap(descriptor.pollers);
    }
    for (const auto& weak : subscribers) {
        if (const auto watch = weak.lock()) {
            if (const auto poller = watch->poller.lock()) remove_watch(*poller, watch);
        }
    }
    if (!descriptor.epoll) return;
    std::vector<std::shared_ptr<Watch>> watches;
    {
        std::lock_guard lock(descriptor.mutex);
        watches.swap(descriptor.epoll->watches);
        descriptor.epoll->cursor = 0;
    }
    for (const auto& watch : watches) {
        if (const auto target = watch->target.lock()) {
            std::lock_guard lock(target->ready_mutex);
            unsubscribe(*target, watch.get());
        }
    }
}

int32_t epoll_scan(const DescriptorPtr& poller, std::span<wa_epoll_event_t> output,
                   int64_t& next_deadline, bool prefer_local, bool finish_local_handoff) {
    if (!poller) return WA_ERR_BADF;
    if (!poller->epoll) return WA_ERR_INVALID;
    std::unique_lock lock(poller->mutex, std::defer_lock);
    if (!lock_for_role(lock)) {
        next_deadline = shorter(next_deadline, deadline_ns(kSampleIntervalNs));
        return WA_ERR_AGAIN;
    }
    if (poller->closed.load(std::memory_order_acquire)) return WA_ERR_BADF;
    auto& epoll = *poller->epoll;

    const uint64_t delivery = output.empty() ? 0 : ++epoll.delivery;
    int32_t count = 0;
    const auto scan = [&](bool local_only, size_t limit, bool advance_cursor) {
        size_t index = epoll.cursor;
        for (size_t i = 0; i < epoll.watches.size(); ++i) {
            auto& watch = *epoll.watches[index];
            index = (index + 1) % epoll.watches.size();
            if (!watch.armed || (delivery && watch.delivered == delivery)) continue;
            const auto target = watch.target.lock();
            if (!target || target->closed.load(std::memory_order_acquire)) continue;
            refresh(*target, next_deadline);
            std::lock_guard ready(target->ready_mutex);
            const auto events = ready_events(watch, *target);
            if (!events || (local_only && watch.local_seen == target->local_sequence)) continue;
            if (output.empty()) {
                count = 1;
                continue;
            }
            output[count++] = {events, 0, watch.event.data};
            watch.delivered = delivery;
            if (advance_cursor) epoll.cursor = index;
            watch.initial = false;
            watch.seen = target->sequence;
            watch.local_seen = target->local_sequence;
            if (watch.event.events & WA_EPOLLONESHOT) {
                watch.armed = false;
                watch.interest.store(0, std::memory_order_relaxed);
            }
            if (static_cast<size_t>(count) == limit) break;
        }
    };
    if (prefer_local && !output.empty()) {
        if (finish_local_handoff) {
            scan(true, output.size(), true);
            if (count) return count;
        } else if (output.size() > 1) {
            // A repeatedly signaled local FD must not restart round robin at
            // the same point or fill every slot before socket readiness runs.
            scan(true, 1, false);
        }
    }
    scan(false, output.size(), true);
    return count;
}

}  // namespace wa::fd

using namespace wa::fd;

extern "C" int32_t wa_kern_fd_table_epoll_create(wa_kern_fd_table_t* table, uint32_t flags) try {
    if (flags & ~WA_O_CLOEXEC) return WA_ERR_INVALID;
    const auto descriptor = make(table, Kind::Epoll, WA_O_RDWR);
    descriptor->epoll = std::make_unique<Epoll>();
    return insert(table, descriptor, flags);
} catch (const std::bad_alloc&) {
    return WA_ERR_NOMEM;
}

extern "C" int32_t wa_kern_fd_table_epoll_ctl(wa_kern_fd_table_t* table, int32_t epfd, int32_t op,
                                               int32_t fd, const wa_epoll_event_t* event) try {
    const auto poller = get(table, epfd);
    const auto target = get(table, fd);
    if (!poller || !target) return WA_ERR_BADF;
    if (!poller->epoll || poller == target) return WA_ERR_INVALID;
    if (target->epoll) return WA_ERR_NOTSUP;
    if (target->external && target->external->backend.regular_file) return WA_ERR_PERM;
    if (op != WA_EPOLL_CTL_ADD && op != WA_EPOLL_CTL_MOD && op != WA_EPOLL_CTL_DEL)
        return WA_ERR_INVALID;
    if (op != WA_EPOLL_CTL_DEL) {
        if (!event) return WA_ERR_FAULT;
        if (event->events & ~(kEvents | WA_EPOLLET | WA_EPOLLONESHOT | (1u << 29))) // EPOLLWAKEUP.
            return WA_ERR_INVALID;
    }

    {
        std::lock_guard lock(poller->mutex);
        std::lock_guard ready(target->ready_mutex);
        if (poller->closed.load(std::memory_order_acquire) ||
            target->closed.load(std::memory_order_acquire)) return WA_ERR_BADF;
        auto& epoll = *poller->epoll;
        const auto watch = std::find_if(epoll.watches.begin(), epoll.watches.end(), [&](const auto& item) {
            return item->fd == fd && item->target.lock() == target;
        });
        if (op == WA_EPOLL_CTL_ADD) {
            if (watch != epoll.watches.end()) return WA_ERR_EXIST;
            auto added = std::make_shared<Watch>();
            added->fd = fd;
            added->target = target;
            added->poller = poller;
            arm(*added, *event, *target);
            target->pollers.emplace_back(added);
            try {
                epoll.watches.push_back(std::move(added));
            } catch (...) {
                target->pollers.pop_back();
                throw;
            }
        } else {
            if (watch == epoll.watches.end()) return WA_ERR_NOENT;
            if (op == WA_EPOLL_CTL_MOD) {
                arm(**watch, *event, *target);
            } else {
                unsubscribe(*target, watch->get());
                erase_watch(epoll, watch);
            }
        }
    }
    poller->epoch.signal();
    poller->activity->signal();
    return WA_OK;
} catch (const std::bad_alloc&) {
    return WA_ERR_NOMEM;
}

extern "C" int32_t wa_kern_fd_table_epoll_wait(wa_kern_fd_table_t* table, int32_t epfd,
                    wa_epoll_event_t* events, int32_t maxevents, int64_t timeout_ns) {
    if (!events) return WA_ERR_FAULT;
    if (maxevents <= 0) return WA_ERR_INVALID;
    const auto end = wa::deadline_ns(timeout_ns);
    const auto poller = get(table, epfd);
    if (!poller) return WA_ERR_BADF;

    for (;;) {
        const auto observed = poller->epoch.load();
        int64_t next = -1;
        const auto count = epoll_scan(poller, {events, static_cast<size_t>(maxevents)}, next);
        if (count != 0) return count;
        if (wa::remaining_ns(end) == 0) return 0;
        if (wa_kern_is_ui_thread()) return WA_ERR_AGAIN;
        wa_futex_wait(&poller->epoch.word, observed, wa::remaining_ns(shorter(end, next)));
    }
}

extern "C" int64_t wa_kern_epoll_next_deadline_ns(wa_kern_fd_table_t* table, int32_t epfd) {
    int64_t next = -1;
    epoll_scan(get(table, epfd), {}, next);
    return next;
}
