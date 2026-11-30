#pragma once

#include "wasmandroid/libkern.h"

#ifdef __cplusplus
extern "C" {
#endif

#define WA_EFD_SEMAPHORE 1u
#define WA_O_NONBLOCK 0x800u
#define WA_O_CLOEXEC 0x80000u

#define WA_TFD_CLOCK_REALTIME 0
#define WA_TFD_CLOCK_MONOTONIC 1
#define WA_TFD_CLOCK_BOOTTIME 7
#define WA_TFD_TIMER_ABSTIME 1u

typedef struct wa_timerfd_time {
    int64_t interval_ns;
    int64_t value_ns;
} wa_timerfd_time_t;

int32_t wa_timerfd_create(int32_t clock_id, uint32_t flags);
// A zero value disarms the timer. gettime and old_time report relative time.
// Reads yield a uint64_t expiration count and clear the pending expirations.
int32_t wa_timerfd_settime(int32_t fd, uint32_t flags, const wa_timerfd_time_t* new_time,
                           wa_timerfd_time_t* old_time);
int32_t wa_timerfd_gettime(int32_t fd, wa_timerfd_time_t* time);

// libkern copies the vtable. Operations can run concurrently and should return
// WA_ERR_AGAIN if they would block. poll_mask supplies initial readiness.
// After registration the backend publishes changes through wa_kern_fd_notify.
// close runs once, after the descriptor is closed and in-flight calls finish.
typedef struct wa_kern_external_ops {
    int64_t (*read)(void* context, void* buffer, size_t count);
    int64_t (*write)(void* context, const void* buffer, size_t count);
    int64_t (*pread)(void* context, void* buffer, size_t count, int64_t offset);
    int64_t (*pwrite)(void* context, const void* buffer, size_t count, int64_t offset);
    uint32_t (*poll_mask)(void* context);
    int64_t (*ioctl)(void* context, uint64_t request, uint64_t argument);
    void (*close)(void* context);
} wa_kern_external_ops_t;

// The caller transfers ownership of context only on successful registration.
int32_t wa_kern_fd_register_external(const wa_kern_external_ops_t* ops, void* context,
                                     uint32_t flags);
// Replace the entire readiness mask and wake descriptor and epoll waiters.
int32_t wa_kern_fd_notify(int32_t fd, uint32_t events);
int64_t wa_kern_fd_ioctl(int32_t fd, uint64_t request, uint64_t argument);

#ifdef __cplusplus
}  // extern "C"
#endif
