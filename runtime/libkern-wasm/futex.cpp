#include "kernel_internal.h"

#if !defined(__EMSCRIPTEN__)
#include <array>
#include <chrono>
#include <condition_variable>
#endif

namespace {

#if defined(__EMSCRIPTEN__)
// A mutable Wasm global belongs to the worker's instance. The raw reactor
// shares linear memory and has its own stacks, without a pthread TLS setup.
__attribute__((address_space(1))) uint32_t ui_thread = 0;
#else
thread_local bool ui_thread = false;
#endif
constinit std::atomic<wa_kern_wake_callback_t> wake_callback{nullptr};

bool valid_word(const volatile uint32_t* addr) {
    return addr && reinterpret_cast<uintptr_t>(addr) % alignof(uint32_t) == 0;
}

#if !defined(__EMSCRIPTEN__)
// Each waiter has its own condition variable so a wake can select an exact
// number even when the caller leaves the futex word unchanged.
struct Waiter {
    const volatile uint32_t* addr;
    Waiter* next;
    bool ready = false;
    std::condition_variable condition;
};

struct Stripe {
    std::mutex mutex;
    Waiter* head = nullptr;
};

Stripe& stripe_for(const volatile uint32_t* addr) {
    static std::array<Stripe, wa::kStripeCount> stripes;
    return stripes[wa::hash_address(reinterpret_cast<uintptr_t>(addr)) % stripes.size()];
}
#endif

}  // namespace

extern "C" void wa_kern_set_ui_thread(int32_t is_ui) {
    ui_thread = is_ui != 0;
}

extern "C" int32_t wa_kern_is_ui_thread() {
    return ui_thread;
}

extern "C" void wa_kern_set_wake_callback(wa_kern_wake_callback_t callback) {
    wake_callback.store(callback, std::memory_order_release);
}

void wa::notify_ui(uint64_t address) {
    if (const auto callback = wake_callback.load(std::memory_order_acquire)) {
        callback(address);
    }
}

extern "C" int32_t wa_futex_wait(volatile uint32_t* addr, uint32_t expected, int64_t timeout_ns) {
    if (!valid_word(addr)) {
        return WA_ERR_INVALID;
    }
    auto* word = const_cast<uint32_t*>(addr);

    // Even a zero-duration memory.atomic.wait32 can trap on a browser's UI
    // thread. Preserve the mismatch and zero-timeout results without using it.
    if (ui_thread || timeout_ns == 0) {
        if (wa::atomic(*word).load(std::memory_order_acquire) != expected) {
            return WA_ERR_AGAIN;
        }
        return timeout_ns == 0 ? WA_ERR_TIMEDOUT : WA_ERR_AGAIN;
    }

#if defined(__EMSCRIPTEN__)
    switch (__builtin_wasm_memory_atomic_wait32(reinterpret_cast<int32_t*>(word),
                                                 static_cast<int32_t>(expected), timeout_ns)) {
    case 0:
        return WA_OK;
    case 1:
        return WA_ERR_AGAIN;
    default:
        return WA_ERR_TIMEDOUT;
    }
#else
    auto& stripe = stripe_for(addr);
    std::unique_lock lock(stripe.mutex);
    if (wa::atomic(*word).load(std::memory_order_acquire) != expected) {
        return WA_ERR_AGAIN;
    }

    Waiter waiter{addr, stripe.head, false, {}};
    stripe.head = &waiter;
    if (timeout_ns < 0) {
        waiter.condition.wait(lock, [&] { return waiter.ready; });
    } else {
        using namespace std::chrono;
        const auto deadline = steady_clock::time_point(nanoseconds(wa::deadline_ns(timeout_ns)));
        waiter.condition.wait_until(lock, deadline, [&] { return waiter.ready; });
    }

    Waiter** link = &stripe.head;
    while (*link != &waiter) {
        link = &(*link)->next;
    }
    *link = waiter.next;
    return waiter.ready ? WA_OK : WA_ERR_TIMEDOUT;
#endif
}

extern "C" int32_t wa_futex_wake(volatile uint32_t* addr, uint32_t max_wake) {
    if (!valid_word(addr)) {
        return WA_ERR_INVALID;
    }
    const int32_t limit = max_wake > INT32_MAX ? INT32_MAX : static_cast<int32_t>(max_wake);
#if defined(__EMSCRIPTEN__)
    return __builtin_wasm_memory_atomic_notify(
        reinterpret_cast<int32_t*>(const_cast<uint32_t*>(addr)), limit);
#else
    if (!limit) {
        return 0;
    }
    auto& stripe = stripe_for(addr);
    std::lock_guard lock(stripe.mutex);
    int32_t woken = 0;
    for (auto* waiter = stripe.head; waiter && woken < limit; waiter = waiter->next) {
        if (waiter->addr == addr && !waiter->ready) {
            waiter->ready = true;
            ++woken;
            waiter->condition.notify_one();
        }
    }
    return woken;
#endif
}
