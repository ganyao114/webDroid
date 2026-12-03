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

EM_JS_DEPS(wa_posix_fds, "$FS,$MEMFS,$PATH,$TTY,$UTF8ToString,$lengthBytesUTF8,$stringToUTF8");

extern "C" EMSCRIPTEN_KEEPALIVE void wa_invalidate_posix_access(const char* path, const char* destination) {
    wa::fd::posix_access_cache().invalidate(path ? std::string_view(path) : std::string_view{},
                                           destination ? std::string_view(destination) : std::string_view{});
}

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

EM_JS(void, wa_observe_posix_access, (char* buffer, int capacity), {
    if (FS.waPathAccessCache) return;
    FS.waPathAccessCache = true;
    buffer >>>= 0;
    // Observe owner-side changes from both libc syscalls and direct FS users.
    // mknod includes mkdir and open(O_CREAT). doSetAttr includes fchmod and truncation.
    const invalidate = paths => {
        if (paths.some(path => !path?.startsWith('/') || lengthBytesUTF8(path) >= capacity)) {
            _wa_invalidate_posix_access(0, 0);
            return;
        }
        stringToUTF8(paths[0], buffer, capacity);
        let destination = 0;
        if (paths.length === 2) {
            destination = buffer + capacity;
            stringToUTF8(paths[1], destination, capacity);
        }
        _wa_invalidate_posix_access(buffer, destination);
    };
    const nodePath = node => node?.mount?.type === MEMFS ? FS.getPath(node) : undefined;
    const childPath = path => {
        try {
            const parent = nodePath(FS.lookupPath(path, { parent: true }).node);
            if (parent) return PATH.join2(parent, PATH.basename(path));
        } catch { /* An unresolved mutation invalidates conservatively. */ }
    };
    const observe = (name, affected) => {
        const original = FS[name];
        if (typeof original !== 'function') return;
        FS[name] = function(...args) {
            const paths = affected?.(...args) ?? [undefined];
            try { return original.apply(this, args); }
            finally { if (paths.length) invalidate(paths); }
        };
    };
    for (const name of ['mknod', 'unlink', 'rmdir']) observe(name, path => [childPath(path)]);
    observe('symlink', (target, path) => [childPath(path)]);
    observe('rename', (from, to) => [childPath(from), childPath(to)]);
    for (const name of ['link', 'mount', 'unmount']) observe(name);
    observe('doSetAttr', (stream, node, attr) => 'mode' in attr || 'size' in attr ? [nodePath(node)] : []);
    let ignorePermissions = FS.ignorePermissions;
    Object.defineProperty(FS, 'ignorePermissions', {
        get: () => ignorePermissions,
        set(value) {
            if (value === ignorePermissions) return;
            ignorePermissions = value;
            _wa_invalidate_posix_access(0, 0);
        },
    });
});

EM_JS(int, wa_posix_access_path_kind, (const char* path), {
    // A symlink can lead into a mounted filesystem such as /proc/self/fd.
    // Check the namespace traced by MEMFS even when the final lookup fails.
    const lookupNode = FS.lookupNode;
    const requested = UTF8ToString(path);
    let stable = FS.root?.mount?.type === MEMFS;
    let traversed = false;
    let aliased = requested.includes('//') || requested.split('/').some(part => part === '.' || part === '..');
    for (let i = 0; !aliased && i < requested.length; ++i) aliased = requested.charCodeAt(i) >= 128;
    FS.lookupNode = (parent, name) => {
        traversed = true;
        stable &&= parent.mount?.type === MEMFS;
        const node = lookupNode.call(FS, parent, name);
        aliased ||= FS.isLink(node.mode);
        return node;
    };
    try {
        const { node } = FS.lookupPath(requested, { follow: true });
        stable &&= node?.mount?.type === MEMFS;
    } catch (error) {
        // A raw host filesystem can fail without traversing the MEMFS tree.
        stable &&= traversed && error instanceof FS.ErrnoError;
    } finally {
        FS.lookupNode = lookupNode;
    }
    return stable ? aliased ? 2 : 1 : 0;
});

EM_JS(int, wa_console_device, (int fd), {
    const stream = FS.getStream(fd);
    return stream?.isWrite && stream.stream_ops === TTY.stream_ops &&
        (stream.tty?.ops === TTY.default_tty_ops || stream.tty?.ops === TTY.default_tty1_ops) ? stream.node.rdev : 0;
});

EM_JS(void, wa_emit_console, (int fd, int device, const uint8_t* data, size_t count), {
    const tty = TTY.ttys[device];
    const stream = FS.getStream(fd);
    data >>>= 0;
    if (tty && stream?.tty === tty && stream.isWrite && stream.stream_ops === TTY.stream_ops) {
        FS.write(stream, HEAPU8, data, count >>> 0);
    } else if (tty?.ops.put_char) {
        // An accepted message still belongs to its original console after close.
        for (let i = 0; i < (count >>> 0); ++i) tty.ops.put_char(tty, HEAPU8[data + i]);
    }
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

PathAccessCache::Probe PathAccessCache::lookup(std::string_view path, unsigned mode, uint64_t scope) {
    std::lock_guard lock(mutex_);
    const auto found = paths_.find(path);
    return {generation_, found != paths_.end() && found->second.scope == scope ? found->second.errors[mode] : std::nullopt};
}

void PathAccessCache::remember(std::string_view path, unsigned mode, uint64_t generation, int error,
                               uint64_t scope, bool aliased) {
    std::lock_guard lock(mutex_);
    if (generation != generation_) return;
    auto found = paths_.find(path);
    if (found == paths_.end()) {
        if (paths_.size() >= 4096) return;
        try {
            found = paths_.try_emplace(std::string(path)).first;
        } catch (const std::bad_alloc&) {
            // A failed cache fill leaves the syscall result intact.
            return;
        }
    }
    auto& cached = found->second;
    if (cached.scope != scope) cached = {.scope = scope};
    cached.aliased = aliased;
    cached.errors[mode] = error;
}

void PathAccessCache::invalidate(std::string_view path, std::string_view destination) {
    std::lock_guard lock(mutex_);
    ++generation_;
    if (path.empty() || path == "/" || destination == "/") {
        paths_.clear();
        return;
    }
    const auto below = [](std::string_view cached, std::string_view changed) {
        return cached == changed || (cached.starts_with(changed) && cached[changed.size()] == '/');
    };
    std::erase_if(paths_, [&](const auto& entry) {
        const auto& [cached, result] = entry;
        return result.aliased || below(cached, path) || (!destination.empty() && below(cached, destination));
    });
}

#ifdef __EMSCRIPTEN__
PathAccessCache& posix_access_cache() {
    static PathAccessCache cache;
    return cache;
}

std::optional<bool> posix_access_path_alias(const char* path) {
    if (!emscripten_is_main_runtime_thread()) return std::nullopt;
    // The owner uses these two path buffers only during a synchronous mutation.
    constexpr int kPathBytes = 4096;
    static std::array<char, 2 * kPathBytes> paths;
    wa_observe_posix_access(paths.data(), kPathBytes);
    const auto kind = wa_posix_access_path_kind(path);
    if (!kind) return std::nullopt;
    return kind == 2;
}

std::optional<int64_t> forward_console_write(const DescriptorPtr& descriptor, const void* data, size_t count) {
    const auto* host = posix_fd(descriptor);
    if (!host || !host->console_device) return std::nullopt;
    if (descriptor->closed.load(std::memory_order_acquire)) return WA_ERR_BADF;
    if (!count) return 0;
    struct Message {
        DescriptorPtr descriptor;
        std::vector<uint8_t> bytes;
    };
    // Apply backpressure if the owner has not drained the log queue.
    constexpr size_t limit = 256 * 1024;
    static std::atomic<size_t> queued_bytes{0};
    if (count > limit) return std::nullopt;
    const auto* bytes = static_cast<const uint8_t*>(data);
    auto message = std::make_unique<Message>(Message{descriptor, {bytes, bytes + count}});
    if (queued_bytes.fetch_add(count, std::memory_order_relaxed) > limit - count) {
        queued_bytes.fetch_sub(count, std::memory_order_relaxed);
        return std::nullopt;
    }
    const auto print = +[](void* context) {
        const std::unique_ptr<Message> message(static_cast<Message*>(context));
        queued_bytes.fetch_sub(message->bytes.size(), std::memory_order_relaxed);
        const auto* host = posix_fd(message->descriptor);
        wa_emit_console(host->fd, host->console_device, message->bytes.data(), message->bytes.size());
    };
    // The owner retains Emscripten's TTY line buffering and output callbacks.
    // Pin the open description through the asynchronous output.
    if (!emscripten_proxy_async(emscripten_proxy_get_system_queue(), emscripten_main_runtime_thread_id(), print, message.get())) {
        queued_bytes.fetch_sub(count, std::memory_order_relaxed);
        return std::nullopt;
    }
    message.release();
    return count;
}
#endif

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
    if (emscripten_is_main_runtime_thread()) wa_enable_dynamic_posix_fds();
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
#ifdef __EMSCRIPTEN__
    if (has_stat && S_ISCHR(st.st_mode) && emscripten_is_main_runtime_thread())
        file->console_device = wa_console_device(raw);
#endif
    pending.owned = false;
    auto backend = kPosixBackend;
    backend.regular_file = has_stat && (S_ISREG(st.st_mode) || S_ISDIR(st.st_mode));
    backend.sample_poll = !backend.regular_file && !publishes_readiness;
    const auto result = register_external(table, backend, file.get(), flags, &kPosixBackend, replace, installed);
    if (result >= 0) file.release();
    return result;
}

}  // namespace wa::fd
