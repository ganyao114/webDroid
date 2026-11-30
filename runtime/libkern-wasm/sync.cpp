#include "kernel_internal.h"

#include <algorithm>
#include <array>
#include <list>
#include <memory>
#include <optional>
#include <unordered_map>

namespace {

enum class Kind { Mutex, Cond, Rwlock, Sem, Barrier, Futex };

struct Key {
    uint64_t address;
    Kind kind;
    bool operator==(const Key&) const = default;
};

struct KeyHash {
    size_t operator()(Key key) const {
        return wa::hash_address(key.address) ^ static_cast<size_t>(key.kind);
    }
};

struct Waiter;
struct Stripe;
using WaitPtr = std::shared_ptr<Waiter>;
using Queue = std::list<WaitPtr>;

struct Waiter {
    Waiter(Key key, uint64_t owner_id, int64_t until, bool async, uint64_t mutex)
        : wake_address(key.address), owner(owner_id), mutex_address(mutex),
          condition(key.kind == Kind::Cond), cooperative(async),
          deadline(until), location(key) {}

    const uint64_t wake_address;
    const uint64_t owner;
    const uint64_t mutex_address;
    const bool condition;
    const bool cooperative;
    std::atomic<int64_t> deadline;
    std::atomic<Stripe*> stripe{nullptr};
    Key location; // Protected by the current stripe.
    Queue::iterator position;
    uint32_t depth = 1;
    uint32_t ready = 0;
    int32_t result = WA_OK;
};

struct Object {
    Queue waiters;
    uint64_t owner = 0;
    uint64_t readers = 0;
    uint64_t mutex_address = 0;
    size_t condition_refs = 0;
    uint32_t depth = 0;
    uint32_t value = 0;
    uint32_t mutex_type = WA_KERN_MUTEX_NORMAL;
};

struct Stripe {
    wa::FutexMutex mutex;
    std::optional<std::unordered_map<Key, Object, KeyHash>> objects;

    Object* find(Key key) {
        if (objects) {
            const auto it = objects->find(key);
            if (it != objects->end()) {
                return &it->second;
            }
        }
        return nullptr;
    }

    void erase(Key key) {
        objects->erase(key);
    }

    Object& ensure(Key key) {
        if (!objects) {
            objects.emplace();
        }
        return objects->try_emplace(key).first->second;
    }
};

constinit std::array<Stripe, wa::kStripeCount> stripes{};

Stripe& stripe_for(uint64_t address) {
    return stripes[wa::hash_address(address) % stripes.size()];
}

class StripeLocks {
public:
    StripeLocks(Stripe& a, Stripe& b)
        : first_(std::min(&a, &b)->mutex, std::defer_lock) {
        if (wa::lock_for_role(first_) && &a != &b) {
            second_ = std::unique_lock(std::max(&a, &b)->mutex, std::defer_lock);
            if (!wa::lock_for_role(second_)) {
                first_.unlock();
            }
        }
    }

    explicit operator bool() const { return first_.owns_lock(); }

private:
    std::unique_lock<wa::FutexMutex> first_;
    std::unique_lock<wa::FutexMutex> second_;
};

// Keep waiters alive across notification and run callbacks after releasing the
// stripes. The ready word is set under the stripe to arbitrate wake vs timeout.
struct WakeBatch {
    Queue ready;

    void complete(Queue& queue, Queue::iterator position, int32_t status) {
        auto& waiter = **position;
        waiter.result = status;
        ready.splice(ready.end(), queue, position);
        wa::atomic(waiter.ready).store(1, std::memory_order_release);
    }

    ~WakeBatch() {
        for (const auto& waiter : ready) {
            if (waiter->cooperative) {
                if (waiter->result != WA_ERR_CANCELED && waiter->result != WA_ERR_TIMEDOUT) {
                    wa::notify_ui(waiter->wake_address);
                } else if (waiter->condition && waiter->result == WA_ERR_TIMEDOUT) {
                    // A timed-out condition wait can still need a mutex handoff.
                    wa::notify_ui(waiter->wake_address);
                }
            } else {
                wa_futex_wake(&waiter->ready, 1);
            }
        }
    }
};

bool ready(Waiter& waiter) {
    return wa::atomic(waiter.ready).load(std::memory_order_acquire) != 0;
}

void grant_mutex(Object& mutex, WakeBatch& wakes) {
    if (!mutex.owner && !mutex.waiters.empty()) {
        const auto& waiter = *mutex.waiters.front();
        mutex.owner = waiter.owner;
        mutex.depth = waiter.depth;
        wakes.complete(mutex.waiters, mutex.waiters.begin(), waiter.result);
    }
}

void grant_rwlock(Object& rwlock, WakeBatch& wakes) {
    while (!rwlock.owner && !rwlock.waiters.empty()) {
        const auto owner = rwlock.waiters.front()->owner;
        if (owner) {
            if (rwlock.readers) {
                break;
            }
            rwlock.owner = owner;
        } else {
            ++rwlock.readers;
        }
        wakes.complete(rwlock.waiters, rwlock.waiters.begin(), WA_OK);
    }
}

void cond_handoff(Object& cond, Object& mutex, Waiter& waiter, int32_t result,
                  WakeBatch& wakes) {
    waiter.result = result;
    waiter.deadline.store(-1, std::memory_order_release);
    waiter.location = {waiter.mutex_address, Kind::Mutex};
    mutex.waiters.splice(mutex.waiters.end(), cond.waiters, waiter.position);
    --mutex.condition_refs;
    waiter.stripe.store(&stripe_for(waiter.mutex_address), std::memory_order_release);
    grant_mutex(mutex, wakes);
}

int32_t withdraw(Waiter& waiter, bool cancel) {
    WakeBatch wakes;
    while (!ready(waiter)) {
        auto& stripe = *waiter.stripe.load(std::memory_order_acquire);
        auto& other = waiter.condition ? stripe_for(waiter.mutex_address) : stripe;
        StripeLocks locks(stripe, other);
        if (!locks) {
            return WA_ERR_AGAIN;
        }
        if (ready(waiter)) {
            break;
        }
        if (waiter.stripe.load(std::memory_order_relaxed) != &stripe) {
            continue;
        }
        if (!cancel && wa::remaining_ns(waiter.deadline.load(std::memory_order_relaxed)) != 0) {
            return WA_ERR_AGAIN;
        }
        const auto key = waiter.location;
        auto& object = *stripe.find(key);
        if (key.kind == Kind::Cond) {
            auto& mutex = *other.find({waiter.mutex_address, Kind::Mutex});
            if (!cancel) {
                cond_handoff(object, mutex, waiter, WA_ERR_TIMEDOUT, wakes);
                return ready(waiter) ? waiter.result : WA_ERR_AGAIN;
            }
            --mutex.condition_refs;
        }
        wakes.complete(object.waiters, waiter.position, cancel ? WA_ERR_CANCELED : WA_ERR_TIMEDOUT);
        if (key.kind == Kind::Rwlock) {
            grant_rwlock(object, wakes);
        }
        if (key.kind == Kind::Futex && object.waiters.empty()) {
            stripe.erase(key);
        }
        return cancel ? WA_OK : waiter.result;
    }
    return cancel ? WA_ERR_BUSY : waiter.result;
}

struct Pending {
    WaitPtr waiter;

    void enqueue(Key key, Stripe& stripe, Object& object, uint64_t owner, int64_t deadline,
                 wa_kern_wait_t* handle, uint64_t mutex = 0) {
        waiter = std::make_shared<Waiter>(key, owner, deadline, handle != nullptr, mutex);
        auto continuation = handle ? std::make_unique<WaitPtr>(waiter) : nullptr;
        waiter->position = object.waiters.insert(object.waiters.end(), waiter);
        waiter->stripe.store(&stripe, std::memory_order_relaxed);
        if (handle) {
            handle->_state = continuation.release();
        }
    }

    int32_t finish() {
        if (waiter->cooperative) {
            return WA_ERR_AGAIN;
        }
        while (!ready(*waiter)) {
            const auto timeout = wa::remaining_ns(waiter->deadline.load(std::memory_order_acquire));
            if (timeout == 0) {
                withdraw(*waiter, false);
            } else {
                wa_futex_wait(&waiter->ready, 0, timeout);
            }
        }
        return waiter->result;
    }
};

bool can_wait(wa_kern_wait_t* wait) {
    return wait || !wa_kern_is_ui_thread();
}

bool empty_handle(wa_kern_wait_t* wait) {
    return !wait || !wait->_state;
}

int32_t acquire(Key key, uint64_t owner, uint32_t type, int64_t timeout, wa_kern_wait_t* handle,
                bool try_only) try {
    if (!empty_handle(handle)) {
        return WA_ERR_BUSY;
    }
    const auto deadline = try_only ? 0 : wa::deadline_ns(timeout);
    Pending pending;
    auto& stripe = stripe_for(key.address);
    {
        std::unique_lock lock(stripe.mutex, std::defer_lock);
        if (!wa::lock_for_role(lock)) {
            return WA_ERR_AGAIN;
        }
        Object* object = stripe.find(key);
        if (!object) {
            if (key.kind == Kind::Sem) {
                return WA_ERR_INVALID;
            }
            object = &stripe.ensure(key);
            object->mutex_type = type;
        }
        if (key.kind == Kind::Mutex) {
            if (object->mutex_type != type) {
                return WA_ERR_INVALID;
            }
            if (!object->owner || (object->owner == owner && type == WA_KERN_MUTEX_RECURSIVE)) {
                if (object->depth == UINT32_MAX) {
                    return WA_ERR_OVERFLOW;
                }
                object->owner = owner;
                ++object->depth;
                return WA_OK;
            }
        } else if (key.kind == Kind::Rwlock) {
            if (!object->owner && object->waiters.empty() && (!owner || !object->readers)) {
                if (owner) {
                    object->owner = owner;
                } else {
                    ++object->readers;
                }
                return WA_OK;
            }
        } else if (object->value) {
            --object->value;
            return WA_OK;
        }
        if (try_only || !can_wait(handle)) {
            return WA_ERR_AGAIN;
        }
        if (wa::remaining_ns(deadline) == 0) {
            return WA_ERR_TIMEDOUT;
        }
        pending.enqueue(key, stripe, *object, owner, deadline, handle);
    }
    return pending.finish();
} catch (const std::bad_alloc&) {
    return WA_ERR_NOMEM;
}

int32_t destroy(Key key) {
    auto& stripe = stripe_for(key.address);
    std::unique_lock lock(stripe.mutex, std::defer_lock);
    if (!wa::lock_for_role(lock)) {
        return WA_ERR_AGAIN;
    }
    if (const auto* object = stripe.find(key)) {
        if (object->owner || object->readers || object->condition_refs || !object->waiters.empty()) {
            return WA_ERR_BUSY;
        }
        stripe.erase(key);
        return WA_OK;
    }
    return key.kind == Kind::Sem || key.kind == Kind::Barrier ? WA_ERR_INVALID : WA_OK;
}

int32_t init(Key key, uint32_t value) try {
    auto& stripe = stripe_for(key.address);
    std::unique_lock lock(stripe.mutex, std::defer_lock);
    if (!wa::lock_for_role(lock)) {
        return WA_ERR_AGAIN;
    }
    if (stripe.find(key)) {
        return WA_ERR_BUSY;
    }
    stripe.ensure(key).value = value;
    return WA_OK;
} catch (const std::bad_alloc&) {
    return WA_ERR_NOMEM;
}

int32_t signal_cond(uint64_t address, int32_t limit) {
    auto& stripe = stripe_for(address);
    const Key key{address, Kind::Cond};
    WakeBatch wakes;
    for (;;) {
        uint64_t mutex_address;
        {
            std::unique_lock lock(stripe.mutex, std::defer_lock);
            if (!wa::lock_for_role(lock)) {
                return WA_ERR_AGAIN;
            }
            const auto* cond = stripe.find(key);
            if (!cond || cond->waiters.empty()) {
                return 0;
            }
            mutex_address = cond->mutex_address;
        }
        auto& other = stripe_for(mutex_address);
        StripeLocks locks(stripe, other);
        if (!locks) {
            return WA_ERR_AGAIN;
        }
        auto* cond = stripe.find(key);
        if (!cond || cond->waiters.empty()) {
            return 0;
        }
        if (cond->mutex_address != mutex_address) {
            continue;
        }
        auto& mutex = *other.find({mutex_address, Kind::Mutex});
        int32_t count = 0;
        while (count < limit && !cond->waiters.empty()) {
            cond_handoff(*cond, mutex, *cond->waiters.front(), WA_OK, wakes);
            ++count;
        }
        return count;
    }
}

int32_t load_word(void* context, uint64_t, uint32_t* value) {
    *value = wa::atomic(*static_cast<uint32_t*>(context)).load(std::memory_order_acquire);
    return WA_OK;
}

}  // namespace

extern "C" int32_t wa_kern_wait_resume(wa_kern_wait_t* wait) {
    if (!wait || !wait->_state) {
        return WA_ERR_INVALID;
    }
    auto* continuation = static_cast<WaitPtr*>(wait->_state);
    auto& waiter = **continuation;
    const int32_t status = ready(waiter) ? waiter.result : withdraw(waiter, false);
    if (status != WA_ERR_AGAIN) {
        wait->_state = nullptr;
        delete continuation;
    }
    return status;
}

extern "C" int64_t wa_kern_wait_remaining_ns(const wa_kern_wait_t* wait) {
    if (!wait || !wait->_state) {
        return 0;
    }
    auto& waiter = **static_cast<const WaitPtr*>(wait->_state);
    return ready(waiter) ? 0 : wa::remaining_ns(waiter.deadline.load(std::memory_order_acquire));
}

extern "C" int32_t wa_kern_wait_cancel(wa_kern_wait_t* wait) {
    if (!wait || !wait->_state) {
        return WA_ERR_INVALID;
    }
    auto* continuation = static_cast<WaitPtr*>(wait->_state);
    const int32_t status = withdraw(**continuation, true);
    if (status == WA_OK) {
        wait->_state = nullptr;
        delete continuation;
    }
    return status;
}

extern "C" int32_t wa_kern_mutex_lock(uint64_t address, uint64_t owner, uint32_t type,
                                      int64_t timeout_ns, wa_kern_wait_t* wait) {
    if (!owner || type > WA_KERN_MUTEX_RECURSIVE) {
        return WA_ERR_INVALID;
    }
    return acquire({address, Kind::Mutex}, owner, type, timeout_ns, wait, false);
}

extern "C" int32_t wa_kern_mutex_trylock(uint64_t address, uint64_t owner, uint32_t type) {
    if (!owner || type > WA_KERN_MUTEX_RECURSIVE) {
        return WA_ERR_INVALID;
    }
    return acquire({address, Kind::Mutex}, owner, type, 0, nullptr, true);
}

extern "C" int32_t wa_kern_mutex_unlock(uint64_t address, uint64_t owner) {
    auto& stripe = stripe_for(address);
    WakeBatch wakes;
    std::unique_lock lock(stripe.mutex, std::defer_lock);
    if (!wa::lock_for_role(lock)) {
        return WA_ERR_AGAIN;
    }
    auto* mutex = stripe.find({address, Kind::Mutex});
    if (!mutex || !owner || mutex->owner != owner) {
        return WA_ERR_INVALID;
    }
    if (--mutex->depth == 0) {
        mutex->owner = 0;
        grant_mutex(*mutex, wakes);
    }
    return WA_OK;
}

extern "C" int32_t wa_kern_mutex_destroy(uint64_t address) {
    return destroy({address, Kind::Mutex});
}

extern "C" int32_t wa_kern_cond_wait(uint64_t address, uint64_t mutex_address, uint64_t owner,
                                     int64_t timeout_ns, wa_kern_wait_t* wait) try {
    if (!empty_handle(wait)) {
        return WA_ERR_BUSY;
    }
    const auto deadline = wa::deadline_ns(timeout_ns);
    Pending pending;
    auto& stripe = stripe_for(address);
    auto& other = stripe_for(mutex_address);
    {
        WakeBatch wakes;
        StripeLocks locks(stripe, other);
        if (!locks) {
            return WA_ERR_AGAIN;
        }
        auto* mutex = other.find({mutex_address, Kind::Mutex});
        if (!mutex || !owner || mutex->owner != owner) {
            return WA_ERR_INVALID;
        }
        if (!can_wait(wait)) {
            return WA_ERR_AGAIN;
        }
        const Key key{address, Kind::Cond};
        auto& cond = stripe.ensure(key);
        if (!cond.waiters.empty() && cond.mutex_address != mutex_address) {
            return WA_ERR_INVALID;
        }
        pending.enqueue(key, stripe, cond, owner, deadline, wait, mutex_address);
        pending.waiter->depth = mutex->depth;
        cond.mutex_address = mutex_address;
        ++mutex->condition_refs;
        mutex->owner = 0;
        mutex->depth = 0;
        grant_mutex(*mutex, wakes);
    }
    return pending.finish();
} catch (const std::bad_alloc&) {
    return WA_ERR_NOMEM;
}

extern "C" int32_t wa_kern_cond_signal(uint64_t address) {
    return signal_cond(address, 1);
}

extern "C" int32_t wa_kern_cond_broadcast(uint64_t address) {
    return signal_cond(address, INT32_MAX);
}

extern "C" int32_t wa_kern_cond_destroy(uint64_t address) {
    return destroy({address, Kind::Cond});
}

extern "C" int32_t wa_kern_rwlock_rdlock(uint64_t address, int64_t timeout_ns, wa_kern_wait_t* wait) {
    return acquire({address, Kind::Rwlock}, 0, 0, timeout_ns, wait, false);
}

extern "C" int32_t wa_kern_rwlock_tryrdlock(uint64_t address) {
    return acquire({address, Kind::Rwlock}, 0, 0, 0, nullptr, true);
}

extern "C" int32_t wa_kern_rwlock_wrlock(uint64_t address, uint64_t owner, int64_t timeout_ns,
                                        wa_kern_wait_t* wait) {
    return owner ? acquire({address, Kind::Rwlock}, owner, 0, timeout_ns, wait, false)
                 : WA_ERR_INVALID;
}

extern "C" int32_t wa_kern_rwlock_trywrlock(uint64_t address, uint64_t owner) {
    return owner ? acquire({address, Kind::Rwlock}, owner, 0, 0, nullptr, true) : WA_ERR_INVALID;
}

extern "C" int32_t wa_kern_rwlock_unlock(uint64_t address, uint64_t owner) {
    auto& stripe = stripe_for(address);
    WakeBatch wakes;
    std::unique_lock lock(stripe.mutex, std::defer_lock);
    if (!wa::lock_for_role(lock)) {
        return WA_ERR_AGAIN;
    }
    auto* object = stripe.find({address, Kind::Rwlock});
    if (!object || (owner ? owner != object->owner : !object->readers)) {
        return WA_ERR_INVALID;
    }
    if (owner) {
        object->owner = 0;
    } else {
        --object->readers;
    }
    grant_rwlock(*object, wakes);
    return WA_OK;
}

extern "C" int32_t wa_kern_rwlock_destroy(uint64_t address) {
    return destroy({address, Kind::Rwlock});
}

extern "C" int32_t wa_kern_sem_init(uint64_t address, uint32_t value) {
    return init({address, Kind::Sem}, value);
}

extern "C" int32_t wa_kern_sem_wait(uint64_t address, int64_t timeout_ns, wa_kern_wait_t* wait) {
    return acquire({address, Kind::Sem}, 0, 0, timeout_ns, wait, false);
}

extern "C" int32_t wa_kern_sem_trywait(uint64_t address) {
    return acquire({address, Kind::Sem}, 0, 0, 0, nullptr, true);
}

extern "C" int32_t wa_kern_sem_post(uint64_t address) {
    auto& stripe = stripe_for(address);
    WakeBatch wakes;
    std::unique_lock lock(stripe.mutex, std::defer_lock);
    if (!wa::lock_for_role(lock)) {
        return WA_ERR_AGAIN;
    }
    auto* sem = stripe.find({address, Kind::Sem});
    if (!sem) {
        return WA_ERR_INVALID;
    }
    if (!sem->waiters.empty()) {
        wakes.complete(sem->waiters, sem->waiters.begin(), WA_OK);
    } else {
        if (sem->value == UINT32_MAX) {
            return WA_ERR_OVERFLOW;
        }
        ++sem->value;
    }
    return WA_OK;
}

extern "C" int32_t wa_kern_sem_getvalue(uint64_t address, uint32_t* value) {
    if (!value) {
        return WA_ERR_FAULT;
    }
    auto& stripe = stripe_for(address);
    std::unique_lock lock(stripe.mutex, std::defer_lock);
    if (!wa::lock_for_role(lock)) {
        return WA_ERR_AGAIN;
    }
    const auto* sem = stripe.find({address, Kind::Sem});
    if (!sem) {
        return WA_ERR_INVALID;
    }
    *value = sem->value;
    return WA_OK;
}

extern "C" int32_t wa_kern_sem_destroy(uint64_t address) {
    return destroy({address, Kind::Sem});
}

extern "C" int32_t wa_kern_barrier_init(uint64_t address, uint32_t participants) {
    return participants ? init({address, Kind::Barrier}, participants) : WA_ERR_INVALID;
}

extern "C" int32_t wa_kern_barrier_wait(uint64_t address, wa_kern_wait_t* wait) try {
    if (!empty_handle(wait)) {
        return WA_ERR_BUSY;
    }
    Pending pending;
    auto& stripe = stripe_for(address);
    {
        WakeBatch wakes;
        std::unique_lock lock(stripe.mutex, std::defer_lock);
        if (!wa::lock_for_role(lock)) {
            return WA_ERR_AGAIN;
        }
        const Key key{address, Kind::Barrier};
        auto* barrier = stripe.find(key);
        if (!barrier) {
            return WA_ERR_INVALID;
        }
        if (barrier->waiters.size() == barrier->value - 1) {
            while (!barrier->waiters.empty()) {
                wakes.complete(barrier->waiters, barrier->waiters.begin(), WA_OK);
            }
            return WA_KERN_BARRIER_SERIAL_THREAD;
        }
        if (!can_wait(wait)) {
            return WA_ERR_AGAIN;
        }
        pending.enqueue(key, stripe, *barrier, 0, -1, wait);
    }
    return pending.finish();
} catch (const std::bad_alloc&) {
    return WA_ERR_NOMEM;
}

extern "C" int32_t wa_kern_barrier_destroy(uint64_t address) {
    return destroy({address, Kind::Barrier});
}

extern "C" int32_t wa_kern_futex_wait(uint64_t address, uint32_t expected, wa_kern_futex_load_t load,
                                      void* context, int64_t timeout_ns, wa_kern_wait_t* wait) try {
    if (!load || address % alignof(uint32_t)) {
        return WA_ERR_INVALID;
    }
    if (!empty_handle(wait)) {
        return WA_ERR_BUSY;
    }
    const Key key{address, Kind::Futex};
    const auto deadline = wa::deadline_ns(timeout_ns);
    auto& stripe = stripe_for(address);
    Pending pending;
    {
        std::unique_lock lock(stripe.mutex, std::defer_lock);
        if (!wa::lock_for_role(lock)) {
            return WA_ERR_AGAIN;
        }
        uint32_t value;
        const int32_t status = load(context, address, &value);
        if (status != WA_OK) {
            return status;
        }
        if (value != expected || !can_wait(wait)) {
            return WA_ERR_AGAIN;
        }
        if (wa::remaining_ns(deadline) == 0) {
            return WA_ERR_TIMEDOUT;
        }
        auto& futex = stripe.ensure(key);
        try {
            pending.enqueue(key, stripe, futex, 0, deadline, wait);
        } catch (const std::bad_alloc&) {
            if (futex.waiters.empty()) {
                stripe.erase(key);
            }
            return WA_ERR_NOMEM;
        }
    }
    return pending.finish();
} catch (const std::bad_alloc&) {
    return WA_ERR_NOMEM;
}

extern "C" int32_t wa_kern_futex_wait_word(uint64_t address, const volatile uint32_t* word,
                                           uint32_t expected, int64_t timeout_ns,
                                           wa_kern_wait_t* wait) {
    if (!word || reinterpret_cast<uintptr_t>(word) % alignof(uint32_t)) {
        return WA_ERR_INVALID;
    }
    return wa_kern_futex_wait(address, expected, load_word, const_cast<uint32_t*>(word), timeout_ns,
                              wait);
}

extern "C" int32_t wa_kern_futex_requeue(uint64_t from, uint64_t to, uint32_t max_wake,
                                         uint32_t max_requeue) try {
    if (from % alignof(uint32_t) || to % alignof(uint32_t) || (from == to && max_requeue)) {
        return WA_ERR_INVALID;
    }
    auto& stripe = stripe_for(from);
    auto& other = stripe_for(to);
    const Key source{from, Kind::Futex};
    const Key target{to, Kind::Futex};
    WakeBatch wakes;
    StripeLocks locks(stripe, other);
    if (!locks) {
        return WA_ERR_AGAIN;
    }
    auto* futex = stripe.find(source);
    if (!futex) {
        return 0;
    }
    const size_t woken = std::min({size_t{max_wake}, size_t{INT32_MAX}, futex->waiters.size()});
    const size_t moved = std::min({size_t{max_requeue}, size_t{INT32_MAX} - woken,
                                   futex->waiters.size() - woken});
    auto* destination = moved ? &other.ensure(target) : nullptr;
    for (size_t i = 0; i < woken; ++i) {
        wakes.complete(futex->waiters, futex->waiters.begin(), WA_OK);
    }
    for (size_t i = 0; i < moved; ++i) {
        auto& waiter = *futex->waiters.front();
        waiter.location = target;
        destination->waiters.splice(destination->waiters.end(), futex->waiters, waiter.position);
        waiter.stripe.store(&other, std::memory_order_release);
    }
    if (futex->waiters.empty()) {
        stripe.erase(source);
    }
    return static_cast<int32_t>(woken + moved);
} catch (const std::bad_alloc&) {
    return WA_ERR_NOMEM;
}

extern "C" int32_t wa_kern_futex_wake(uint64_t address, uint32_t max_wake) {
    return wa_kern_futex_requeue(address, address, max_wake, 0);
}
