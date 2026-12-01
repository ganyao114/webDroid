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
// Replace the entire readiness mask and wake descriptor and epoll waiters,
// including when the mask remains unchanged.
int32_t wa_kern_fd_notify(int32_t fd, uint32_t events);
int64_t wa_kern_fd_ioctl(int32_t fd, uint64_t request, uint64_t argument);

typedef struct wa_kern_fd_table wa_kern_fd_table_t;

#define WA_F_DUPFD 0
#define WA_F_GETFD 1
#define WA_F_SETFD 2
#define WA_F_GETFL 3
#define WA_F_SETFL 4
#define WA_F_DUPFD_CLOEXEC 1030
#define WA_FD_CLOEXEC 1u
#define WA_POLLNVAL 0x020u

// Backends with a readiness publisher leave sample_poll clear. Set it for
// backends that can only query readiness, such as a portable host POSIX fd.
// Regular files are pollable but Linux disallows adding them to an epoll set.
typedef struct wa_kern_fd_backend {
    wa_kern_external_ops_t ops;
    int32_t (*set_status_flags)(void* context, uint32_t flags);
    int64_t (*seek)(void* context, int64_t offset, int32_t whence);
    int32_t (*stat)(void* context, wa_stat_t* stat);
    int32_t (*truncate)(void* context, int64_t length);
    int32_t (*sync)(void* context);
    int32_t (*flock)(void* context, int32_t operation);
    uint32_t sample_poll;
    uint32_t regular_file;
} wa_kern_fd_backend_t;

typedef struct wa_kern_pollfd {
    int32_t fd;
    uint32_t events;
    uint32_t revents;
} wa_kern_pollfd_t;

// Each table starts with slots 0 through 2. The embedding runtime can bind
// those slots to its standard streams. Stop issuing new calls before destroy.
wa_kern_fd_table_t* wa_kern_fd_table_create(void);
void wa_kern_fd_table_destroy(wa_kern_fd_table_t* table);
int32_t wa_kern_fd_table_eventfd(wa_kern_fd_table_t* table, uint64_t initval, uint32_t flags);
int32_t wa_kern_fd_table_pipe2(wa_kern_fd_table_t* table, int32_t pipefd[2], uint32_t flags);
int32_t wa_kern_fd_table_timerfd_create(wa_kern_fd_table_t* table, int32_t clock_id, uint32_t flags);
int32_t wa_kern_fd_table_timerfd_settime(wa_kern_fd_table_t* table, int32_t fd, uint32_t flags,
                                       const wa_timerfd_time_t* new_time, wa_timerfd_time_t* old_time);
int32_t wa_kern_fd_table_timerfd_gettime(wa_kern_fd_table_t* table, int32_t fd, wa_timerfd_time_t* time);
int32_t wa_kern_fd_table_epoll_create(wa_kern_fd_table_t* table, uint32_t flags);
int32_t wa_kern_fd_table_epoll_ctl(wa_kern_fd_table_t* table, int32_t epfd, int32_t op,
                                   int32_t fd, const wa_epoll_event_t* event);
// Timeouts and scheduler deadlines use the monotonic clock in nanoseconds.
// A negative timeout waits indefinitely, and -1 denotes no scheduled wake.
int32_t wa_kern_fd_table_epoll_wait(wa_kern_fd_table_t* table, int32_t epfd,
                                    wa_epoll_event_t* events, int32_t maxevents, int64_t timeout_ns);
int64_t wa_kern_epoll_next_deadline_ns(wa_kern_fd_table_t* table, int32_t epfd);
int32_t wa_kern_fd_table_poll(wa_kern_fd_table_t* table, wa_kern_pollfd_t* fds,
                             size_t count, int64_t timeout_ns);
int32_t wa_kern_fd_table_register_external(wa_kern_fd_table_t* table,
                                           const wa_kern_fd_backend_t* backend, void* context,
                                           uint32_t flags);
// Like wa_kern_fd_notify, every publication wakes interested waiters.
int32_t wa_kern_fd_table_notify(wa_kern_fd_table_t* table, int32_t fd, uint32_t events);
int32_t wa_kern_fd_table_close(wa_kern_fd_table_t* table, int32_t fd);
int32_t wa_kern_fd_table_dup(wa_kern_fd_table_t* table, int32_t fd);
int32_t wa_kern_fd_table_dup2(wa_kern_fd_table_t* table, int32_t fd, int32_t target);
int32_t wa_kern_fd_table_dup3(wa_kern_fd_table_t* table, int32_t fd, int32_t target, uint32_t flags);
int32_t wa_kern_fd_table_fcntl(wa_kern_fd_table_t* table, int32_t fd, int32_t command, int32_t argument);
int64_t wa_kern_fd_table_read(wa_kern_fd_table_t* table, int32_t fd, void* buffer, size_t count);
int64_t wa_kern_fd_table_write(wa_kern_fd_table_t* table, int32_t fd, const void* buffer, size_t count);
int64_t wa_kern_fd_table_pread(wa_kern_fd_table_t* table, int32_t fd, void* buffer, size_t count, int64_t offset);
int64_t wa_kern_fd_table_pwrite(wa_kern_fd_table_t* table, int32_t fd, const void* buffer, size_t count, int64_t offset);
int64_t wa_kern_fd_table_ioctl(wa_kern_fd_table_t* table, int32_t fd, uint64_t request, uint64_t argument);
int64_t wa_kern_fd_table_seek(wa_kern_fd_table_t* table, int32_t fd, int64_t offset, int32_t whence);
int32_t wa_kern_fd_table_stat(wa_kern_fd_table_t* table, int32_t fd, wa_stat_t* stat);
int32_t wa_kern_fd_table_truncate(wa_kern_fd_table_t* table, int32_t fd, int64_t length);
int32_t wa_kern_fd_table_sync(wa_kern_fd_table_t* table, int32_t fd);
int32_t wa_kern_fd_table_flock(wa_kern_fd_table_t* table, int32_t fd, int32_t operation);

#ifdef __cplusplus
}  // extern "C"
#endif
