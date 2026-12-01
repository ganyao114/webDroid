#include "fd_table.h"
#include "platform.h"

#include <cerrno>
#include <cstdio>
#include <cstdlib>

#if !defined(__EMSCRIPTEN__)
#include <fcntl.h>
#include <poll.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {

#if defined(__EMSCRIPTEN__)
extern "C" {
WA_IMPORT(vfs_open) int32_t host_open(const char* path, uint32_t flags, uint32_t mode);
WA_IMPORT(vfs_write) int64_t host_write(int32_t fd, const void* buf, size_t count, int64_t offset);
WA_IMPORT(vfs_ftruncate) int32_t host_ftruncate(int32_t fd, int64_t length);
WA_IMPORT(vfs_fsync) int32_t host_fsync(int32_t fd);
WA_IMPORT(vfs_fstat) int32_t host_fstat(int32_t fd, wa_stat_t* st);
WA_IMPORT(vfs_flock) int32_t host_flock(int32_t fd, int32_t operation);
WA_IMPORT(vfs_close) int32_t host_close(int32_t fd);
}
#else
int32_t linux_error(int error) {
    switch (error) {
    case EAGAIN: return WA_ERR_AGAIN;
    case ENOSYS: return WA_ERR_NOSYS;
    case ETIMEDOUT: return WA_ERR_TIMEDOUT;
    case ENOTSUP:
#if EOPNOTSUPP != ENOTSUP
    case EOPNOTSUPP:
#endif
        return WA_ERR_NOTSUP;
    case EOVERFLOW: return WA_ERR_OVERFLOW;
    case ENAMETOOLONG: return -36;
    case ENOTEMPTY: return -39;
    case ELOOP: return -40;
    default: return -error;
    }
}

template <typename T>
T posix_result(T result) {
    return result < 0 ? linux_error(errno) : result;
}

int native_flags(uint32_t flags) {
    return (flags & 3) | (flags & WA_O_CREAT ? O_CREAT : 0) |
           (flags & WA_O_TRUNC ? O_TRUNC : 0) | (flags & WA_O_APPEND ? O_APPEND : 0) |
           (flags & WA_O_NONBLOCK ? O_NONBLOCK : 0) | (flags & WA_O_CLOEXEC ? O_CLOEXEC : 0);
}

uint32_t native_poll(int fd) {
    pollfd p{fd, POLLIN | POLLOUT | POLLPRI
#ifdef POLLRDHUP
        | POLLRDHUP
#endif
        , 0};
    if (::poll(&p, 1, 0) < 0) return 0;
    return (p.revents & POLLIN ? WA_EPOLLIN | 0x040 : 0) |
           (p.revents & POLLOUT ? WA_EPOLLOUT | 0x100 : 0) |
           (p.revents & POLLPRI ? WA_EPOLLPRI : 0) |
           (p.revents & (POLLERR | POLLNVAL) ? WA_EPOLLERR : 0) |
           (p.revents & POLLHUP ? WA_EPOLLHUP : 0)
#ifdef POLLRDHUP
           | (p.revents & POLLRDHUP ? WA_EPOLLRDHUP : 0)
#endif
           ;
}
#endif

struct File {
    File(int32_t raw, bool owned, uint32_t flags) : raw(raw), owned(owned), flags(flags) {}
    ~File() {
        if (!owned) return;
#if defined(__EMSCRIPTEN__)
        host_close(raw);
#else
        ::close(raw);
#endif
    }

    const int32_t raw;
    bool owned;
    uint32_t flags;
#if defined(__EMSCRIPTEN__)
    wa::FutexMutex mutex;
    int64_t position = 0;
#endif
};

File& file(void* context) { return *static_cast<File*>(context); }

#if defined(__EMSCRIPTEN__)
int64_t transfer(File& file, void* buffer, size_t count, bool write) {
    if (!file.owned) {
        return write ? host_write(file.raw, buffer, count, -1) : wa::vfs_pread_backing(file.raw, buffer, count, -1);
    }
    std::unique_lock lock(file.mutex, std::defer_lock);
    if (!wa::lock_for_role(lock)) return WA_ERR_AGAIN;
    auto position = file.position;
    if (write && (file.flags & WA_O_APPEND)) {
        wa_stat_t stat{};
        const auto status = host_fstat(file.raw, &stat);
        if (status < 0) return status;
        if (stat.size > INT64_MAX) return WA_ERR_OVERFLOW;
        position = stat.size;
    }
    if (count > static_cast<uint64_t>(INT64_MAX - position)) return WA_ERR_OVERFLOW;
    const auto done = write ? host_write(file.raw, buffer, count, position)
                            : wa::vfs_pread_backing(file.raw, buffer, count, position);
    if (done > 0) file.position = position + done;
    return done;
}
#endif

const wa_kern_fd_backend_t file_backend{
    .ops = {
        .read = [](void* c, void* buffer, size_t count) -> int64_t {
#if defined(__EMSCRIPTEN__)
            return transfer(file(c), buffer, count, false);
#else
            if (wa_kern_is_ui_thread() && !(native_poll(file(c).raw) & (WA_EPOLLIN | WA_EPOLLHUP | WA_EPOLLERR)))
                return WA_ERR_AGAIN;
            return posix_result(::read(file(c).raw, buffer, count));
#endif
        },
        .write = [](void* c, const void* buffer, size_t count) -> int64_t {
#if defined(__EMSCRIPTEN__)
            return transfer(file(c), const_cast<void*>(buffer), count, true);
#else
            return posix_result(::write(file(c).raw, buffer, count));
#endif
        },
        .pread = [](void* c, void* buffer, size_t count, int64_t offset) -> int64_t {
#if defined(__EMSCRIPTEN__)
            return wa::vfs_pread_backing(file(c).raw, buffer, count, offset);
#else
            return posix_result(::pread(file(c).raw, buffer, count, offset));
#endif
        },
        .pwrite = [](void* c, const void* buffer, size_t count, int64_t offset) -> int64_t {
#if defined(__EMSCRIPTEN__)
            return host_write(file(c).raw, buffer, count, offset);
#else
            return posix_result(::pwrite(file(c).raw, buffer, count, offset));
#endif
        },
        .poll_mask = [](void* c) -> uint32_t {
#if defined(__EMSCRIPTEN__)
            return file(c).owned ? WA_EPOLLIN | WA_EPOLLOUT | 0x140
                                 : file(c).raw == 0 ? 0 : WA_EPOLLOUT | 0x100;
#else
            return native_poll(file(c).raw);
#endif
        },
        .close = [](void* c) { delete &file(c); },
    },
    .set_status_flags = [](void* c, uint32_t flags) -> int32_t {
#if defined(__EMSCRIPTEN__)
        std::unique_lock lock(file(c).mutex, std::defer_lock);
        if (!wa::lock_for_role(lock)) return WA_ERR_AGAIN;
        file(c).flags = flags;
        return WA_OK;
#else
        return posix_result(::fcntl(file(c).raw, F_SETFL, native_flags(flags)));
#endif
    },
    .seek = [](void* c, int64_t offset, int32_t whence) -> int64_t {
#if defined(__EMSCRIPTEN__)
        auto& fd = file(c);
        if (!fd.owned) return -29; // ESPIPE.
        if (whence < SEEK_SET || whence > SEEK_END) return WA_ERR_INVALID;
        std::unique_lock lock(fd.mutex, std::defer_lock);
        if (!wa::lock_for_role(lock)) return WA_ERR_AGAIN;
        int64_t base = whence == SEEK_CUR ? fd.position : 0;
        if (whence == SEEK_END) {
            wa_stat_t stat{};
            const auto status = host_fstat(fd.raw, &stat);
            if (status < 0) return status;
            if (stat.size > INT64_MAX) return WA_ERR_OVERFLOW;
            base = stat.size;
        }
        if (offset > INT64_MAX - base) return WA_ERR_OVERFLOW;
        if (offset < -base) return WA_ERR_INVALID;
        return fd.position = base + offset;
#else
        return posix_result(::lseek(file(c).raw, offset, whence));
#endif
    },
    .stat = [](void* c, wa_stat_t* stat) -> int32_t {
#if defined(__EMSCRIPTEN__)
        return host_fstat(file(c).raw, stat);
#else
        struct stat info{};
        if (const auto result = posix_result(::fstat(file(c).raw, &info)); result < 0) return result;
#if defined(__APPLE__)
        const auto& mtime = info.st_mtimespec;
#else
        const auto& mtime = info.st_mtim;
#endif
        *stat = {static_cast<uint64_t>(info.st_size), static_cast<uint32_t>(info.st_mode), 0,
                 mtime.tv_sec * wa::kNsPerSecond + mtime.tv_nsec};
        return WA_OK;
#endif
    },
    .truncate = [](void* c, int64_t length) -> int32_t {
#if defined(__EMSCRIPTEN__)
        return host_ftruncate(file(c).raw, length);
#else
        return posix_result(::ftruncate(file(c).raw, length));
#endif
    },
    .sync = [](void* c) -> int32_t {
#if defined(__EMSCRIPTEN__)
        return host_fsync(file(c).raw);
#else
        return posix_result(::fsync(file(c).raw));
#endif
    },
    .flock = [](void* c, int32_t operation) -> int32_t {
#if defined(__EMSCRIPTEN__)
        return host_flock(file(c).raw, operation);
#else
        return posix_result(::flock(file(c).raw, operation));
#endif
    },
};

int32_t register_file(wa_kern_fd_table_t* table, int32_t raw, uint32_t flags, bool owned, int32_t slot) {
    File pending(raw, owned, flags);
    auto backend = file_backend;
#if defined(__EMSCRIPTEN__)
    backend.regular_file = owned;
#else
    struct stat stat{};
    backend.regular_file = ::fstat(raw, &stat) == 0 && S_ISREG(stat.st_mode);
    backend.sample_poll = !backend.regular_file;
#endif
    // Allocate the owning context only after establishing a cleanup path for raw.
    auto record = std::unique_ptr<File>(new (std::nothrow) File(raw, false, flags));
    if (!record) return WA_ERR_NOMEM;
    record->owned = owned;
    pending.owned = false;
    const auto fd = wa::fd::register_external(table, backend, record.get(), flags & ~(WA_O_CREAT | WA_O_TRUNC),
                                                  &file_backend, slot);
    if (fd >= 0) record.release();
    return fd;
}

}  // namespace

namespace {

// Raw Wasm reactors share this word but do not provide a pthread runtime.
constinit std::atomic<wa_kern_fd_table_t*> process_fds{nullptr};

}  // namespace

wa_kern_fd_table_t* wa::fd::default_table() {
    if (auto* installed = process_fds.load(std::memory_order_acquire)) return installed;
    std::unique_ptr<wa_kern_fd_table_t, decltype(&wa_kern_fd_table_destroy)> table(
        wa_kern_fd_table_create(), wa_kern_fd_table_destroy);
    if (!table) return nullptr;
    for (int fd = 0; fd < 3; ++fd) {
        if (register_file(table.get(), fd, fd == 0 ? WA_O_RDONLY : WA_O_WRONLY, false, fd) < 0)
            return nullptr;
    }
    wa_kern_fd_table_t* previous = nullptr;
    if (!process_fds.compare_exchange_strong(previous, table.get(), std::memory_order_acq_rel))
        return previous;
#if !defined(__EMSCRIPTEN__)
    std::atexit([] { wa_kern_fd_table_destroy(process_fds.exchange(nullptr, std::memory_order_acq_rel)); });
#endif
    return table.release();
}

int32_t wa::vfs_native_fd(const fd::DescriptorPtr& descriptor) {
    if (!descriptor || !descriptor->external || descriptor->external->type != &file_backend) return -1;
    return file(descriptor->external->context).raw;
}

int32_t wa::vfs_openat(int32_t dirfd, const char* path, uint32_t flags, uint32_t mode) {
    constexpr uint32_t supported = 3 | WA_O_CREAT | WA_O_TRUNC | WA_O_APPEND | kNonblock | kCloexec;
    const uint32_t access = flags & 3;
    if (!path) return WA_ERR_FAULT;
    if ((flags & ~supported) || access == 3 || (access == WA_O_RDONLY && flags & WA_O_TRUNC))
        return WA_ERR_INVALID;
    const auto table = fd::default_table();
    if (!table) return WA_ERR_NOMEM;
#if defined(__EMSCRIPTEN__)
    if (dirfd != -100 && path[0] != '/') return WA_ERR_BADF;
    const int32_t raw = host_open(path, flags, mode);
#else
    const auto directory = fd::get(table, dirfd);
    const int32_t native_dir = dirfd == -100 ? AT_FDCWD : directory ? vfs_native_fd(directory) : dirfd;
    const int32_t raw = posix_result(::openat(native_dir, path, native_flags(flags), static_cast<mode_t>(mode)));
#endif
    return raw < 0 ? raw : register_file(table, raw, flags, true, -1);
}

extern "C" int32_t wa_vfs_open(const char* path, uint32_t flags, uint32_t mode) {
    return wa::vfs_openat(-100, path, flags, mode);
}

extern "C" int64_t wa_vfs_read(int32_t fd, void* buffer, size_t count) {
    const auto table = wa::fd::default_table();
    if (!buffer && count) return WA_ERR_FAULT;
#if !defined(__EMSCRIPTEN__)
    if (!wa::fd::get(table, fd)) return posix_result(::read(fd, buffer, count));
#endif
    return wa_kern_fd_table_read(table, fd, buffer, count);
}

extern "C" int64_t wa_vfs_write(int32_t fd, const void* buffer, size_t count) {
    const auto table = wa::fd::default_table();
    if (!buffer && count) return WA_ERR_FAULT;
#if !defined(__EMSCRIPTEN__)
    if (!wa::fd::get(table, fd)) return posix_result(::write(fd, buffer, count));
#endif
    return wa_kern_fd_table_write(table, fd, buffer, count);
}

extern "C" int64_t wa_vfs_pread(int32_t fd, void* buffer, size_t count, int64_t offset) {
    const auto table = wa::fd::default_table();
    if (!buffer && count) return WA_ERR_FAULT;
#if !defined(__EMSCRIPTEN__)
    if (!wa::fd::get(table, fd)) return posix_result(::pread(fd, buffer, count, offset));
#endif
    return wa_kern_fd_table_pread(table, fd, buffer, count, offset);
}

extern "C" int64_t wa_vfs_pwrite(int32_t fd, const void* buffer, size_t count, int64_t offset) {
    const auto table = wa::fd::default_table();
    if (!buffer && count) return WA_ERR_FAULT;
#if !defined(__EMSCRIPTEN__)
    if (!wa::fd::get(table, fd)) return posix_result(::pwrite(fd, buffer, count, offset));
#endif
    return wa_kern_fd_table_pwrite(table, fd, buffer, count, offset);
}

extern "C" int32_t wa_vfs_ftruncate(int32_t fd, int64_t length) {
    return wa_kern_fd_table_truncate(wa::fd::default_table(), fd, length);
}

extern "C" int32_t wa_vfs_fsync(int32_t fd) {
    return wa_kern_fd_table_sync(wa::fd::default_table(), fd);
}

extern "C" int32_t wa_vfs_fstat(int32_t fd, wa_stat_t* stat) {
    return wa_kern_fd_table_stat(wa::fd::default_table(), fd, stat);
}

extern "C" int32_t wa_vfs_flock(int32_t fd, int32_t operation) {
    return wa_kern_fd_table_flock(wa::fd::default_table(), fd, operation);
}

extern "C" int32_t wa_vfs_close(int32_t fd) {
    const auto result = wa_kern_fd_table_close(wa::fd::default_table(), fd);
#if !defined(__EMSCRIPTEN__)
    if (result == WA_ERR_BADF) return posix_result(::close(fd));
#endif
    return result;
}

extern "C" int32_t wa_eventfd(uint64_t value, uint32_t flags) {
    return wa_kern_fd_table_eventfd(wa::fd::default_table(), value, flags);
}

extern "C" int32_t wa_pipe(int32_t output[2]) {
    return wa_kern_fd_table_pipe2(wa::fd::default_table(), output, 0);
}

extern "C" int32_t wa_epoll_create(uint32_t flags) {
    return wa_kern_fd_table_epoll_create(wa::fd::default_table(), flags);
}

extern "C" int32_t wa_epoll_ctl(int32_t epfd, int32_t op, int32_t fd, const wa_epoll_event_t* event) {
    return wa_kern_fd_table_epoll_ctl(wa::fd::default_table(), epfd, op, fd, event);
}

extern "C" int32_t wa_epoll_wait(int32_t epfd, wa_epoll_event_t* events, int32_t count, int32_t ms) {
    return wa_kern_fd_table_epoll_wait(wa::fd::default_table(), epfd, events, count, int64_t{ms} * 1'000'000);
}

extern "C" int32_t wa_timerfd_create(int32_t clock_id, uint32_t flags) {
    return wa_kern_fd_table_timerfd_create(wa::fd::default_table(), clock_id, flags);
}

extern "C" int32_t wa_timerfd_settime(int32_t fd, uint32_t flags, const wa_timerfd_time_t* time,
                                       wa_timerfd_time_t* previous) {
    return wa_kern_fd_table_timerfd_settime(wa::fd::default_table(), fd, flags, time, previous);
}

extern "C" int32_t wa_timerfd_gettime(int32_t fd, wa_timerfd_time_t* time) {
    return wa_kern_fd_table_timerfd_gettime(wa::fd::default_table(), fd, time);
}

extern "C" int32_t wa_kern_fd_register_external(const wa_kern_external_ops_t* ops, void* context,
                                                 uint32_t flags) {
    if (!ops || flags & ~(WA_O_NONBLOCK | WA_O_CLOEXEC)) return WA_ERR_INVALID;
    const wa_kern_fd_backend_t backend{.ops = *ops};
    return wa_kern_fd_table_register_external(wa::fd::default_table(), &backend, context, flags | WA_O_RDWR);
}

extern "C" int32_t wa_kern_fd_notify(int32_t fd, uint32_t events) {
    const auto result = wa_kern_fd_table_notify(wa::fd::default_table(), fd, events);
    if (result == WA_OK) wa::notify_ui(static_cast<uint64_t>(fd));
    return result;
}

extern "C" int64_t wa_kern_fd_ioctl(int32_t fd, uint64_t request, uint64_t argument) {
    return wa_kern_fd_table_ioctl(wa::fd::default_table(), fd, request, argument);
}
