#pragma once

#include "wasmandroid/abi.h"

#ifdef __cplusplus
extern "C" {
#endif

void wa_kern_set_ui_thread(int32_t is_ui);
int32_t wa_kern_is_ui_thread(void);

// The callback runs on the notifying thread. It should enqueue work for the UI
// and return promptly. It may run concurrently on multiple workers.
typedef void (*wa_kern_wake_callback_t)(uint64_t address);
void wa_kern_set_wake_callback(wa_kern_wake_callback_t callback);

// A zero-initialized handle selects cooperative waiting on any thread. If a
// call returns WA_ERR_AGAIN with a live handle, resume it instead of repeating
// the original operation. The handle has one caller at a time. A null handle
// selects blocking on a worker or an immediate attempt on a UI thread.
typedef struct wa_kern_wait {
    void* _state;
} wa_kern_wait_t;

int32_t wa_kern_wait_resume(wa_kern_wait_t* wait);
int64_t wa_kern_wait_remaining_ns(const wa_kern_wait_t* wait);
// Check a wait without consuming it. With expire set, also process its deadline.
// Report the mutex key if a condition waiter has moved to the mutex queue.
int32_t wa_kern_wait_poll(const wa_kern_wait_t* wait, uint64_t* reacquiring_mutex, int32_t expire);
// Cancellation removes a pending waiter without reacquiring a released mutex.
// WA_ERR_BUSY means it has completed. Resume it to consume the result.
int32_t wa_kern_wait_cancel(wa_kern_wait_t* wait);

#define WA_KERN_MUTEX_NORMAL 0u
#define WA_KERN_MUTEX_RECURSIVE 1u
#define WA_KERN_MUTEX_ERRORCHECK 2u
#define WA_KERN_BARRIER_SERIAL_THREAD 1

// Addresses identify objects within the caller's shared kernel instance.
// Owner IDs are nonzero guest thread IDs and may move between worker threads.
// Timeouts are relative monotonic nanoseconds. A negative value waits forever.
int32_t wa_kern_mutex_lock(uint64_t address, uint64_t owner, uint32_t type,
                           int64_t timeout_ns, wa_kern_wait_t* wait);
int32_t wa_kern_mutex_trylock(uint64_t address, uint64_t owner, uint32_t type);
// Apply the caller's ABI recursion limit and report the acquired depth.
int32_t wa_kern_mutex_trylock_depth(uint64_t address, uint64_t owner, uint32_t type,
                                    uint32_t limit, uint32_t* depth);
int32_t wa_kern_mutex_unlock(uint64_t address, uint64_t owner);
// Report the owner after unlock, including a reservation for a queued waiter.
int32_t wa_kern_mutex_unlock_owner(uint64_t address, uint64_t owner, uint64_t* next_owner);
uint64_t wa_kern_mutex_owner(uint64_t address);
int32_t wa_kern_mutex_destroy(uint64_t address);
// Tear down a set of objects and complete pending waits with WA_ERR_CANCELED.
int32_t wa_kern_sync_destroy_namespace(uint64_t mask, uint64_t value);

// A completed condition wait holds the mutex again, even after a timeout.
// Signal and broadcast return the number of condition waiters selected.
int32_t wa_kern_cond_wait(uint64_t address, uint64_t mutex, uint64_t owner,
                          int64_t timeout_ns, wa_kern_wait_t* wait);
int32_t wa_kern_cond_signal(uint64_t address);
int32_t wa_kern_cond_broadcast(uint64_t address);
int32_t wa_kern_cond_destroy(uint64_t address);

int32_t wa_kern_rwlock_rdlock(uint64_t address, int64_t timeout_ns, wa_kern_wait_t* wait);
int32_t wa_kern_rwlock_tryrdlock(uint64_t address);
int32_t wa_kern_rwlock_rdlock_owned(uint64_t address, uint64_t owner, int64_t timeout_ns,
                                   wa_kern_wait_t* wait);
int32_t wa_kern_rwlock_tryrdlock_owned(uint64_t address, uint64_t owner);
int32_t wa_kern_rwlock_wrlock(uint64_t address, uint64_t owner, int64_t timeout_ns,
                             wa_kern_wait_t* wait);
int32_t wa_kern_rwlock_trywrlock(uint64_t address, uint64_t owner);
// Use owner 0 for an anonymous reader, or the acquiring reader's or writer's ID.
int32_t wa_kern_rwlock_unlock(uint64_t address, uint64_t owner);
int32_t wa_kern_rwlock_destroy(uint64_t address);

int32_t wa_kern_sem_init(uint64_t address, uint32_t value);
int32_t wa_kern_sem_init_limit(uint64_t address, uint32_t value, uint32_t limit);
int32_t wa_kern_sem_wait(uint64_t address, int64_t timeout_ns, wa_kern_wait_t* wait);
int32_t wa_kern_sem_trywait(uint64_t address);
int32_t wa_kern_sem_post(uint64_t address);
int32_t wa_kern_sem_getvalue(uint64_t address, uint32_t* value);
int32_t wa_kern_sem_destroy(uint64_t address);

int32_t wa_kern_barrier_init(uint64_t address, uint32_t participants);
int32_t wa_kern_barrier_wait(uint64_t address, wa_kern_wait_t* wait);
int32_t wa_kern_barrier_destroy(uint64_t address);

// The load runs under the address stripe before the waiter is registered.
// The implementation must perform an atomic load and must not reenter libkern.
typedef int32_t (*wa_kern_futex_load_t)(void* context, uint64_t address, uint32_t* value);
int32_t wa_kern_futex_wait(uint64_t address, uint32_t expected, wa_kern_futex_load_t load,
                           void* context, int64_t timeout_ns, wa_kern_wait_t* wait);
int32_t wa_kern_futex_wait_bitset(uint64_t address, uint32_t expected, uint32_t bitset,
                                  wa_kern_futex_load_t load, void* context,
                                  int64_t timeout_ns, wa_kern_wait_t* wait);
int32_t wa_kern_futex_wait_word(uint64_t address, const volatile uint32_t* word,
                                uint32_t expected, int64_t timeout_ns, wa_kern_wait_t* wait);
int32_t wa_kern_futex_wake(uint64_t address, uint32_t max_wake);
int32_t wa_kern_futex_wake_bitset(uint64_t address, uint32_t max_wake, uint32_t bitset);
// Return the total number woken and moved. Moved waiters retain their deadline.
int32_t wa_kern_futex_requeue(uint64_t from, uint64_t to, uint32_t max_wake,
                              uint32_t max_requeue);
int32_t wa_kern_futex_cmp_requeue(uint64_t from, uint64_t to, uint32_t max_wake,
                                  uint32_t max_requeue, uint32_t expected,
                                  wa_kern_futex_load_t load, void* context);

#ifdef __cplusplus
}  // extern "C"
#endif
