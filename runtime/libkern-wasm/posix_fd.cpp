#include "posix_fd.h"
#include "linux_errno.h"

#include <fcntl.h>
#include <poll.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#include <emscripten/proxying.h>
#include <emscripten/threading.h>

EM_JS_DEPS(wa_posix_fds, "$FS");
EM_JS(void, wa_enable_dynamic_posix_fds, (), {
    if (FS.waDynamicFds) return;
    FS.waDynamicFds = true;
    let lowest = 0;
    FS.nextfd = () => {
        while (FS.streams[lowest]) ++lowest;
        return lowest;
    };
    const closeStream = FS.closeStream;
    FS.closeStream = fd => {
        closeStream.call(FS, fd);
        lowest = Math.min(lowest, fd);
    };
});
#endif

namespace wa::fd {
namespace {

constexpr struct { uint32_t linux_flag; int host_flag; } kOpenFlags[] = {
    {00000100, O_CREAT}, {00000200, O_EXCL}, {00000400, O_NOCTTY}, {00001000, O_TRUNC},
    {00002000, O_APPEND}, {00004000, O_NONBLOCK}, {00010000, O_DSYNC}, {00040000, O_DIRECTORY},
    {00100000, O_NOFOLLOW}, {02000000, O_CLOEXEC}, {04000000, O_SYNC},
#ifdef O_ASYNC
    {00020000, O_ASYNC},
#endif
};

template <typename T> T result(T value) {
    return value < 0 ? -linux_errno(errno) : value;
}

PosixFd& file(void* c) { return *static_cast<PosixFd*>(c); }

void destroy_file(void* context) {
    const auto destroy = +[](void* data) { delete &file(data); };
#ifdef __EMSCRIPTEN__
    // A worker can release the final pin after close or dup2. Keep the
    // notifier context alive until the MEMFS owner detaches and closes it.
    if ((file(context).owned || file(context).publishes_readiness) && !emscripten_is_main_runtime_thread()) {
        const auto queue = emscripten_proxy_get_system_queue();
        const auto owner = emscripten_main_runtime_thread_id();
        if (emscripten_proxy_async(queue, owner, destroy, context)) return;
        if (emscripten_proxy_sync(queue, owner, destroy, context)) return;
        std::terminate();
    }
#endif
    destroy(context);
}

uint32_t readiness(void* c) {
    const auto& fd = file(c);
    pollfd p{fd.fd, POLLIN | POLLOUT | POLLPRI | POLLRDNORM | POLLWRNORM | POLLRDBAND | POLLWRBAND
#ifdef POLLRDHUP
        | POLLRDHUP
#endif
        , 0};
    if (::poll(&p, 1, 0) < 0) return 0;
    uint32_t events = (p.revents & (POLLIN | POLLRDNORM) ? WA_EPOLLIN | 0x040 : 0) |
                      (p.revents & (POLLOUT | POLLWRNORM) ? WA_EPOLLOUT | 0x100 : 0) |
                      (p.revents & POLLPRI ? WA_EPOLLPRI : 0) |
                      (p.revents & (POLLERR | POLLNVAL) ? WA_EPOLLERR : 0) |
                      (p.revents & POLLHUP ? WA_EPOLLHUP : 0) |
                      (p.revents & POLLRDBAND ? 0x080 : 0) |
                      (p.revents & POLLWRBAND ? 0x200 : 0);
#ifdef POLLRDHUP
    if (p.revents & POLLRDHUP) events |= WA_EPOLLRDHUP;
#else
    if (fd.socket && (events & WA_EPOLLIN)) {
        int type;
        socklen_t size = sizeof(type);
        char byte;
        if (::getsockopt(fd.fd, SOL_SOCKET, SO_TYPE, &type, &size) == 0 && type == SOCK_STREAM &&
            ::recv(fd.fd, &byte, 1, MSG_PEEK | MSG_DONTWAIT) == 0) events |= WA_EPOLLRDHUP;
    }
#endif
    return events;
}

const wa_kern_fd_backend_t kPosixBackend{
    .ops = {
        .read = [](void* c, void* data, size_t count) -> int64_t {
            return result(::read(file(c).fd, data, count));
        },
        .write = [](void* c, const void* data, size_t count) -> int64_t {
            const auto& fd = file(c);
#if defined(MSG_NOSIGNAL) && !defined(__EMSCRIPTEN__)
            if (fd.socket) return result(::send(fd.fd, data, count, MSG_NOSIGNAL));
#endif
            return result(::write(fd.fd, data, count));
        },
        .pread = [](void* c, void* data, size_t count, int64_t offset) -> int64_t {
            return result(::pread(file(c).fd, data, count, offset));
        },
        .pwrite = [](void* c, const void* data, size_t count, int64_t offset) -> int64_t {
            return result(::pwrite(file(c).fd, data, count, offset));
        },
        .poll_mask = readiness,
        .close = destroy_file,
    },
    .set_status_flags = [](void* c, uint32_t flags) -> int32_t {
        const auto& fd = file(c);
        return result(::fcntl(fd.fd, F_SETFL, native_open_flags(flags) | (fd.force_nonblock ? O_NONBLOCK : 0)));
    },
    .seek = [](void* c, int64_t offset, int32_t whence) -> int64_t {
        return result(::lseek(file(c).fd, offset, whence));
    },
    .stat = [](void* c, wa_stat_t* out) -> int32_t {
        struct stat st{};
        const auto status = result(::fstat(file(c).fd, &st));
        if (status < 0) return status;
#ifdef __APPLE__
        const auto& time = st.st_mtimespec;
#else
        const auto& time = st.st_mtim;
#endif
        *out = {static_cast<uint64_t>(st.st_size), st.st_mode, 0, time.tv_sec * kNsPerSecond + time.tv_nsec};
        return WA_OK;
    },
    .truncate = [](void* c, int64_t length) -> int32_t { return result(::ftruncate(file(c).fd, length)); },
    .sync = [](void* c) -> int32_t { return result(::fsync(file(c).fd)); },
    .flock = [](void* c, int32_t op) -> int32_t { return result(::flock(file(c).fd, op)); },
};

}  // namespace

int native_open_flags(uint32_t flags) {
    int result = flags & 3;
    for (const auto& [linux_flag, host_flag] : kOpenFlags)
        if (flags & linux_flag) result |= host_flag;
    return result;
}

uint32_t linux_open_flags(int flags) {
    uint32_t result = flags & O_ACCMODE;
    for (const auto& [linux_flag, host_flag] : kOpenFlags)
        if (host_flag && (flags & host_flag) == host_flag) result |= linux_flag;
    return result;
}

PosixFd::~PosixFd() {
    const auto previous = errno;
    if (detach) detach(fd, this);
    if (owned) ::close(fd);
    errno = previous;
}

std::shared_ptr<wa_kern_fd_table_t> create_posix_table() {
#ifdef __EMSCRIPTEN__
    // The guest namespace can grow independently of the MEMFS adapter.
    wa_enable_dynamic_posix_fds();
#endif
    auto table = std::shared_ptr<wa_kern_fd_table_t>(wa_kern_fd_table_create(), wa_kern_fd_table_destroy);
    if (!table) throw std::bad_alloc();
    for (int fd = 0; fd < 3; ++fd) {
        if (adopt_posix(table.get(), fd, fd == 0 ? WA_O_RDONLY : WA_O_WRONLY, false, fd) == WA_ERR_NOMEM)
            throw std::bad_alloc();
    }
    return table;
}

PosixFd* posix_fd(const DescriptorPtr& descriptor) {
    if (!descriptor || !descriptor->external || descriptor->external->type != &kPosixBackend) return nullptr;
    return &file(descriptor->external->context);
}

int32_t adopt_posix(wa_kern_fd_table_t* table, int raw, uint32_t flags, bool owned,
                    int32_t replace, bool publishes_readiness, DescriptorPtr* installed) {
    if (raw < 0) return -linux_errno(errno);
    PosixFd pending{raw, owned, false, false, false, {}};
    struct stat st{};
    const bool has_stat = ::fstat(raw, &st) == 0;
    const bool socket = (has_stat && S_ISSOCK(st.st_mode)) || publishes_readiness;
#ifdef SO_NOSIGPIPE
    const int enabled = 1;
    if (socket) ::setsockopt(raw, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled));
#endif
    const bool force = owned && !publishes_readiness && has_stat && (socket || S_ISFIFO(st.st_mode));
    if (force && ::fcntl(raw, F_SETFL, native_open_flags(flags) | O_NONBLOCK) < 0)
        return -linux_errno(errno);
    auto file = std::unique_ptr<PosixFd>(new (std::nothrow) PosixFd{raw, owned, socket, publishes_readiness, force, {}});
    if (!file) return WA_ERR_NOMEM;
    pending.owned = false;
    auto backend = kPosixBackend;
    backend.regular_file = has_stat && (S_ISREG(st.st_mode) || S_ISDIR(st.st_mode));
    backend.sample_poll = !backend.regular_file && !publishes_readiness;
    const auto result = register_external(table, backend, file.get(), flags, &kPosixBackend, replace, installed);
    if (result >= 0) file.release();
    return result;
}

}  // namespace wa::fd
