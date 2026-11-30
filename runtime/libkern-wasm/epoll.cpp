#include "fd_table.h"

#include <algorithm>

namespace {

void prune_watches(wa::fd::Epoll& epoll) {
    std::erase_if(epoll.watches, [](const auto& watch) {
        const auto descriptor = watch.descriptor.lock();
        return !descriptor || descriptor->closed.load(std::memory_order_acquire);
    });
    if (epoll.cursor >= epoll.watches.size()) {
        epoll.cursor = 0;
    }
}

int64_t shorter_delay(int64_t a, int64_t b) {
    if (a < 0) {
        return b;
    }
    return b < 0 ? a : std::min(a, b);
}

}  // namespace

extern "C" int32_t wa_epoll_create(uint32_t flags) try {
    if (flags & ~WA_O_CLOEXEC) {
        return WA_ERR_INVALID;
    }
    const auto descriptor = std::make_shared<wa::fd::Descriptor>(wa::fd::Kind::Epoll, flags);
    descriptor->epoll = std::make_unique<wa::fd::Epoll>();
    return wa::fd::insert(descriptor);
} catch (const std::bad_alloc&) {
    return WA_ERR_NOMEM;
}

int32_t wa::epoll_control(int32_t epfd, int32_t op, int32_t fd, int32_t backing_fd,
                          const wa_epoll_event_t* event) try {
    if (op != WA_EPOLL_CTL_ADD && op != WA_EPOLL_CTL_DEL && op != WA_EPOLL_CTL_MOD) {
        return WA_ERR_INVALID;
    }
    if (op != WA_EPOLL_CTL_DEL) {
        if (!event) {
            return WA_ERR_FAULT;
        }
        if (event->events & ~wa::fd::kEvents) {
            return WA_ERR_INVALID;
        }
    }
    wa::fd::DescriptorPtr poller, target;
    if (const auto status = wa::fd::get(epfd, poller); status != WA_OK) {
        return status;
    }
    if (const auto status = wa::fd::get(backing_fd, target); status != WA_OK) {
        return status;
    }
    if (poller->kind != wa::fd::Kind::Epoll || epfd == backing_fd) {
        return WA_ERR_INVALID;
    }
    if (target->kind == wa::fd::Kind::Epoll) {
        return WA_ERR_NOTSUP;
    }

    // Control and scanning take the epoll lock before a target lock. Readiness
    // producers only touch the epoll's atomic epoch while holding a target.
    std::unique_lock lock(poller->mutex, std::defer_lock);
    std::unique_lock target_lock(target->mutex, std::defer_lock);
    if (!wa::lock_for_role(lock) || !wa::lock_for_role(target_lock)) {
        return WA_ERR_AGAIN;
    }
    if (poller->closed.load(std::memory_order_acquire) ||
        target->closed.load(std::memory_order_acquire)) {
        return WA_ERR_BADF;
    }
    auto& epoll = *poller->epoll;
    prune_watches(epoll);
    const auto watches_target = [&](const auto& item) { return item.descriptor.lock() == target; };
    const auto watch = std::find_if(epoll.watches.begin(), epoll.watches.end(),
                                    [&](const auto& item) {
        return item.fd == fd && watches_target(item);
    });
    if (watch == epoll.watches.end()) {
        if (op != WA_EPOLL_CTL_ADD) {
            return WA_ERR_NOENT;
        }
        const bool subscribed = std::any_of(epoll.watches.begin(), epoll.watches.end(), watches_target);
        epoll.watches.push_back({fd, *event, target});
        if (!subscribed) {
            try {
                std::erase_if(target->pollers, [](const auto& candidate) { return candidate.expired(); });
                target->pollers.emplace_back(poller);
            } catch (const std::bad_alloc&) {
                epoll.watches.pop_back();
                return WA_ERR_NOMEM;
            }
        }
    } else if (op == WA_EPOLL_CTL_ADD) {
        return WA_ERR_EXIST;
    } else if (op == WA_EPOLL_CTL_MOD) {
        watch->event = *event;
    } else {
        epoll.watches.erase(watch);
        if (epoll.cursor >= epoll.watches.size()) {
            epoll.cursor = 0;
        }
        if (std::none_of(epoll.watches.begin(), epoll.watches.end(), watches_target)) {
            std::erase_if(target->pollers, [&](const auto& weak) {
                const auto ep = weak.lock();
                return !ep || ep == poller;
            });
        }
    }
    wa::fd::signal(poller->epoch);
    return WA_OK;
} catch (const std::bad_alloc&) {
    return WA_ERR_NOMEM;
}

extern "C" int32_t wa_epoll_ctl(int32_t epfd, int32_t op, int32_t fd,
                                 const wa_epoll_event_t* event) {
    return wa::epoll_control(epfd, op, fd, fd, event);
}

extern "C" int32_t wa_epoll_wait(int32_t epfd, wa_epoll_event_t* events, int32_t maxevents,
                                  int32_t timeout_ms) {
    if (!events) {
        return WA_ERR_FAULT;
    }
    if (maxevents <= 0) {
        return WA_ERR_INVALID;
    }
    const wa::Deadline deadline(timeout_ms);
    wa::fd::DescriptorPtr poller;
    if (const auto status = wa::fd::get(epfd, poller); status != WA_OK) {
        return status;
    }
    if (poller->kind != wa::fd::Kind::Epoll) {
        return WA_ERR_INVALID;
    }

    for (;;) {
        int64_t timer_delay = -1;
        const uint32_t observed = wa::atomic(poller->epoch).load(std::memory_order_acquire);
        {
            std::unique_lock lock(poller->mutex, std::defer_lock);
            if (!wa::lock_for_role(lock)) {
                return WA_ERR_AGAIN;
            }
            if (poller->closed.load(std::memory_order_acquire)) {
                return WA_ERR_BADF;
            }
            auto& epoll = *poller->epoll;
            prune_watches(epoll);
            int32_t count = 0;
            size_t index = epoll.cursor;
            for (size_t i = 0; i < epoll.watches.size() && count < maxevents; ++i) {
                const auto& watch = epoll.watches[index];
                index = (index + 1) % epoll.watches.size();
                const auto target = watch.descriptor.lock();
                if (!target || target->closed.load(std::memory_order_acquire)) {
                    continue;
                }
                if (target->kind == wa::fd::Kind::Timer && (watch.event.events & WA_EPOLLIN)) {
                    std::unique_lock target_lock(target->mutex, std::defer_lock);
                    if (!wa::lock_for_role(target_lock)) {
                        return count ? count : WA_ERR_AGAIN;
                    }
                    const int64_t delay = wa::fd::refresh_timer(*target);
                    // Deadline is relative to the scan, so time spent scanning
                    // later watches is charged before entering the futex.
                    timer_delay = shorter_delay(timer_delay, wa::deadline_ns(delay));
                }
                const uint32_t mask = target->mask.load(std::memory_order_acquire) &
                                      (watch.event.events | WA_EPOLLERR | WA_EPOLLHUP);
                if (mask) {
                    events[count++] = {mask, 0, watch.event.data};
                    epoll.cursor = index;
                }
            }
            if (count) {
                return count;
            }
        }
        const auto remaining = deadline.remaining();
        if (!remaining) {
            return 0;
        }
        if (wa_kern_is_ui_thread()) {
            return WA_ERR_AGAIN;
        }
        wa_futex_wait(&poller->epoch, observed,
                       shorter_delay(remaining, wa::remaining_ns(timer_delay)));
    }
}
