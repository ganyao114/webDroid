#include "posix_fd.h"
#include "linux_errno.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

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

EM_JS(void, wa_init_memfs_io, (size_t cacheLimit, int noSpace, int tooBig, int overflow), {
    if (FS.waMemfsBind || !Module['waDbtNativeWorkerCount'] || !MEMFS.ops_table) return;
    const files = new Map();
    const nodes = new WeakMap();
    const cursors = new WeakMap();
    const bindings = new Map();
    const readWindowBytes = 1024 * 1024;
    const withFile = (record, operation) => {
        if (record.active) return operation();
        _wa_memfs_lock(record.file);
        record.active = true;
        try {
            _wa_memfs_publish(record.file);
            return operation();
        } finally {
            record.active = false;
            _wa_memfs_unlock(record.file);
        }
    };
    const cacheBytes = (record, start, capacity, writable) => {
        const { file, node } = record;
        const address = _wa_memfs_reserve(file, capacity, writable, start) >>> 0;
        record.windowStart = start;
        record.windowEnd = address ? Math.min(start + capacity, node.usedBytes) : start;
        if (record.windowEnd > start) HEAPU8.set(node.contents.subarray(start, record.windowEnd), address);
    };
    const refresh = (record, changedBytes, opening = false, writeStart, writeEnd) => {
        const { file, node } = record;
        const size = node.usedBytes;
        _wa_memfs_refresh(file, size, node.mode, node.atime, node.mtime, node.ctime);
        if (!changedBytes) return;
        const wasLarge = record.large;
        record.large = size > cacheLimit;
        if (node.contents !== record.reserved) record.reserved = undefined;
        if (record.large) {
            // Keep a read window across disjoint writes, such as a download
            // appending to a file while its reader consumes an earlier range.
            if (opening) cacheBytes(record, 0, readWindowBytes, false);
            else if (!wasLarge || writeStart === undefined ||
                     (writeStart < record.windowEnd && writeEnd > record.windowStart))
                cacheBytes(record, 0, 0, false);
            return;
        }
        if (record.writable && !record.reserved) {
            try {
                // Detach archive views and reserve growth in the destination
                // before workers can acknowledge a write into that space.
                const space = Math.min(cacheLimit, size + 64 * 1024);
                const bytes = new Uint8Array(space);
                bytes.set(node.contents.subarray(0, size));
                node.contents = record.reserved = bytes;
            } catch (error) {
                if (!(error instanceof RangeError)) throw error;
            }
        }
        const writable = node.contents === record.reserved;
        cacheBytes(record, 0, writable ? node.contents.length : size, writable);
    };

    FS.waMemfsBind = (raw, entry, stat) => {
        const stream = FS.getStream(raw);
        const node = stream?.node;
        if (node?.mount?.type !== MEMFS || stream.stream_ops !== MEMFS.ops_table.file.stream ||
            !stream.seekable || !Number.isSafeInteger(stream.position) || stream.position < 0 ||
            !(node.contents instanceof Uint8Array) ||
            node.contents.buffer instanceof SharedArrayBuffer || cursors.has(stream.shared)) return;
        let record = nodes.get(node);
        if (!record) {
            if (files.size >= 256) return;
            const file = _wa_memfs_create(stat);
            if (!file) return;
            const ops = node.node_ops;
            record = { file, node, ops, refs: 0, active: false, writable: false, large: false, reserved: undefined };
            files.set(file, record);
            nodes.set(node, record);
            node.node_ops = {
                ...ops,
                getattr: node => withFile(record, () => ops.getattr(node)),
                setattr: (node, attr) => withFile(record, () => {
                    try { ops.setattr(node, attr); }
                    finally { refresh(record, attr.size !== undefined); }
                }),
            };
        }
        const { shared } = stream;
        const binding = { entry, stream, record };
        withFile(record, () => {
            if (!record.refs++ || stream.isWrite && !record.writable) {
                record.writable ||= stream.isWrite;
                refresh(record, true, stream.isRead);
            }
            let flags = shared.flags;
            _wa_memfs_attach(entry, record.file, shared.position, flags);
            cursors.set(shared, binding);
            bindings.set(entry, binding);
            Object.defineProperties(shared, {
                position: {
                    configurable: true, enumerable: true,
                    get: () => withFile(record, () => _wa_memfs_position(entry, NaN)),
                    set: value => {
                        if (!Number.isSafeInteger(value)) throw new FS.ErrnoError(overflow);
                        withFile(record, () => _wa_memfs_position(entry, value));
                    },
                },
                flags: {
                    configurable: true, enumerable: true, get: () => flags,
                    set: value => withFile(record, () => {
                        _wa_memfs_flags(entry, value);
                        flags = value;
                    }),
                },
            });
        });
    };

    FS.waMemfsUnbind = (raw, entry) => {
        const stream = FS.getStream(raw);
        // Keep an independent binding even if a host caller closed the stream.
        const binding = bindings.get(entry);
        const { record, stream: original } = binding;
        withFile(record, () => {
            const { shared } = original;
            Object.defineProperties(shared, {
                position: { value: shared.position, writable: true, configurable: true, enumerable: true },
                flags: { value: shared.flags, writable: true, configurable: true, enumerable: true },
            });
            cursors.delete(shared);
        });
        bindings.delete(entry);
        if (!--record.refs) {
            const { node } = record;
            if (node.contents === record.reserved && node.usedBytes < node.contents.length) {
                try { node.contents = node.contents.slice(0, node.usedBytes); }
                catch (error) { if (!(error instanceof RangeError)) throw error; }
            }
            node.node_ops = record.ops;
            nodes.delete(node);
            files.delete(record.file);
            _wa_memfs_destroy(record.file);
        }
        return stream === original;
    };

    FS.waMemfsPublish = (file, data, offset, count, size, mtime) => {
        const { node } = files.get(file);
        node.contents.set(HEAPU8.subarray(data, data + count), offset);
        node.usedBytes = size;
        // Notify the same metadata observers used by normal MEMFS changes,
        // including the AppData tracker, even for an overwrite of equal size.
        FS.doSetAttr(null, node, { mtime, ctime: mtime });
    };
    const flushNode = node => {
        const record = nodes.get(node);
        if (record) withFile(record, () => {});
    };
    FS.waMemfsFlushFd = raw => flushNode(FS.getStream(raw)?.node);
    const streamOps = MEMFS.ops_table.file.stream;
    const fsync = streamOps.fsync;
    streamOps.fsync = stream => {
        flushNode(stream.node);
        return fsync?.(stream) ?? 0;
    };
    const flush = Module['waFlushMemfsWrites'] = () => {
        for (const record of files.values()) {
            if (_wa_memfs_dirty(record.file)) withFile(record, () => {});
        }
    };

    const read = FS.read;
    FS.read = function(stream, buffer, offset, length, position) {
        const record = nodes.get(stream.node);
        if (!record) return read.call(this, stream, buffer, offset, length, position);
        return withFile(record, () => {
            const size = stream.node.usedBytes;
            const at = size > cacheLimit ? position ?? stream.position : 0;
            const count = read.call(this, stream, buffer, offset, length, position);
            if (size > cacheLimit && count > 0 && count <= readWindowBytes &&
                (at < record.windowStart || at + count > record.windowEnd)) {
                cacheBytes(record, Math.min(at, size - readWindowBytes), readWindowBytes, false);
            }
            return count;
        });
    };
    for (const name of ['llseek', 'mmap', 'close']) {
        const original = FS[name];
        FS[name] = function(stream, ...args) {
            const record = nodes.get(stream.node);
            if (!record) return original.call(this, stream, ...args);
            return withFile(record, () => {
                const result = original.call(this, stream, ...args);
                if (name === 'close') {
                    const binding = cursors.get(stream.shared);
                    if (binding?.stream === stream) _wa_memfs_close(binding.entry);
                }
                return result;
            });
        };
    }
    const write = FS.write;
    FS.write = function(stream, buffer, offset, length, position, canOwn) {
        const record = nodes.get(stream.node);
        if (!record) return write.call(this, stream, buffer, offset, length, position, canOwn);
        return withFile(record, () => {
            const before = stream.position;
            const at = position ?? (stream.isAppend ? stream.node.usedBytes : before);
            const { mtime, ctime } = stream.node;
            let count;
            try { count = write.call(this, stream, buffer, offset, length, position, false); }
            catch (error) {
                stream.position = before;
                if (!(error instanceof RangeError)) throw error;
                stream.node.mtime = mtime;
                stream.node.ctime = ctime;
                throw new FS.ErrnoError(at + length > 0xffffffff ? tooBig : noSpace);
            }
            if (position !== undefined || !count) stream.position = before;
            if (count) refresh(record, true, false, at, at + count);
            return count;
        });
    };
    const msync = FS.msync;
    FS.msync = function(stream, ...args) {
        const record = nodes.get(stream.node);
        if (!record) return msync.call(this, stream, ...args);
        return withFile(record, () => {
            const result = msync.call(this, stream, ...args);
            refresh(record, true);
            return result;
        });
    };
    for (const name of ['rename', 'unlink']) {
        const original = FS[name];
        FS[name] = function(...args) {
            flush();
            return original.apply(this, args);
        };
    }
    const readFile = FS.readFile;
    FS.readFile = function(path, options) {
        const { node } = FS.lookupPath(path, { follow: true, noent_okay: true });
        const record = nodes.get(node);
        return record ? withFile(record, () => readFile.call(this, path, options)) : readFile.call(this, path, options);
    };
});

EM_JS(void, wa_bind_memfs, (int fd, wa::fd::PosixFd* entry, const struct stat* info), {
    FS.waMemfsBind?.(fd, entry, info);
});
EM_JS(int, wa_unbind_memfs, (int fd, wa::fd::PosixFd* entry), { return FS.waMemfsUnbind(fd, entry); });
EM_JS(void, wa_publish_memfs, (wa::fd::MemfsFile* file, const uint8_t* data, size_t offset,
                              size_t count, double size, double modified), {
    FS.waMemfsPublish(file, data >>> 0, offset, count, size, modified);
});
EM_JS(void, wa_flush_posix_memfs, (), { Module['waFlushMemfsWrites']?.(); });
EM_JS(void, wa_flush_posix_memfs_fd, (int fd), { FS.waMemfsFlushFd?.(fd); });
#endif

namespace wa::fd {
namespace {

constexpr size_t kMemfsCacheBudget = 16 * 1024 * 1024;
std::atomic<size_t> memfs_cache_bytes{0};
constexpr int64_t kMaxMemfsOffset = (int64_t{1} << 53) - 1;

timespec file_time(int64_t millis) {
    const auto remainder = millis % 1'000;
    return {static_cast<time_t>(millis / 1'000 - (remainder < 0)),
            static_cast<long>((remainder + 1'000) % 1'000 * 1'000'000)};
}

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

MemfsFile::~MemfsFile() {
    reserve(0, false);
}

std::span<uint8_t> MemfsFile::reserve(size_t capacity, bool writable, int64_t start) {
    capacity = std::min(capacity, max_cached_bytes);
    if (capacity != capacity_) {
        bytes_.reset();
        memfs_cache_bytes.fetch_sub(std::exchange(capacity_, 0), std::memory_order_relaxed);
        if (capacity) {
            const auto allocated = memfs_cache_bytes.fetch_add(capacity, std::memory_order_relaxed);
            if (allocated <= kMemfsCacheBudget - capacity) bytes_.reset(new (std::nothrow) uint8_t[capacity]);
            if (bytes_) capacity_ = capacity;
            else memfs_cache_bytes.fetch_sub(capacity, std::memory_order_relaxed);
        }
    }
    start_ = start;
    writable_ = writable && capacity_ != 0 && start == 0;
    return {bytes_.get(), capacity_};
}

void MemfsFile::refresh(int64_t size, mode_t mode, double atime, double mtime, double ctime) {
    info.st_size = size;
    info.st_blocks = size / info.st_blksize + (size % info.st_blksize != 0);
    info.st_mode = mode;
#ifdef __APPLE__
    info.st_atimespec = file_time(atime);
    info.st_mtimespec = file_time(mtime);
    info.st_ctimespec = file_time(ctime);
#else
    info.st_atim = file_time(atime);
    info.st_mtim = file_time(mtime);
    info.st_ctim = file_time(ctime);
#endif
}

std::optional<int64_t> MemfsFile::transfer(Cursor& cursor, void* data, size_t count, bool write, int64_t offset) {
    std::lock_guard lock(mutex);
    const auto access = cursor.flags & O_ACCMODE;
    if (cursor.closed || access == (write ? O_RDONLY : O_WRONLY)) return WA_ERR_BADF;
    if (!count) return 0;

    const bool positioned = offset >= 0;
    auto at = positioned ? offset : cursor.offset;
    if (!write) {
        if (at >= info.st_size) return 0;
        const auto length = static_cast<size_t>(std::min<uint64_t>(count, info.st_size - at));
        if (at < start_ || static_cast<uint64_t>(at - start_) + length > capacity_) return std::nullopt;
        std::memcpy(data, bytes_.get() + (at - start_), length);
        if (!positioned) cursor.offset += length;
        return length;
    }

    // Allocation and synchronous writes still run through the owner. The
    // reserved range below needs no allocation or I/O after write returns.
    if (!writable_ || (cursor.flags & (O_SYNC | O_DSYNC))) return std::nullopt;
    if (!positioned && (cursor.flags & O_APPEND)) at = info.st_size;
    if (static_cast<uint64_t>(at) > capacity_ || count > capacity_ - at) return std::nullopt;
    const auto start = std::min(at, static_cast<int64_t>(info.st_size));
    const auto end = static_cast<size_t>(at) + count;
    if (at > info.st_size) std::memset(bytes_.get() + info.st_size, 0, at - info.st_size);
    std::memcpy(bytes_.get() + at, data, count);
    if (!positioned) cursor.offset = end;
    if (end > static_cast<uint64_t>(info.st_size)) {
        info.st_size = end;
        info.st_blocks = end / info.st_blksize + (end % info.st_blksize != 0);
    }
    const auto time = file_time(clock_ns(0) / 1'000'000);
#ifdef __APPLE__
    info.st_mtimespec = info.st_ctimespec = time;
#else
    info.st_mtim = info.st_ctim = time;
#endif
    dirty_begin_ = dirty_end_ ? std::min(dirty_begin_, static_cast<size_t>(start)) : start;
    dirty_end_ = std::max(dirty_end_, end);
    dirty_.store(true, std::memory_order_release);
    return count;
}

int64_t MemfsFile::seek(Cursor& cursor, int64_t offset, int whence) {
    std::lock_guard lock(mutex);
    if (cursor.closed) return WA_ERR_BADF;
    if (whence != SEEK_SET && whence != SEEK_CUR && whence != SEEK_END) return WA_ERR_INVALID;
    const auto base = whence == SEEK_CUR ? cursor.offset : whence == SEEK_END ? info.st_size : 0;
    int64_t position;
    if (__builtin_add_overflow(base, offset, &position) || position > kMaxMemfsOffset) return WA_ERR_OVERFLOW;
    if (position < 0) return WA_ERR_INVALID;
    return cursor.offset = position;
}

int32_t MemfsFile::stat(const Cursor& cursor, struct stat& out) {
    std::lock_guard lock(mutex);
    if (cursor.closed) return WA_ERR_BADF;
    out = info;
    return WA_OK;
}

MemfsFile::PendingWrite MemfsFile::pending() const {
    if (!dirty_end_) return {};
    return {dirty_begin_, {bytes_.get() + dirty_begin_, dirty_end_ - dirty_begin_}};
}

void MemfsFile::published() {
    dirty_end_ = 0;
    dirty_.store(false, std::memory_order_release);
}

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
extern "C" {
EMSCRIPTEN_KEEPALIVE MemfsFile* wa_memfs_create(const struct stat* info) {
    return new (std::nothrow) MemfsFile(*info);
}

EMSCRIPTEN_KEEPALIVE void wa_memfs_destroy(MemfsFile* file) { delete file; }
EMSCRIPTEN_KEEPALIVE void wa_memfs_lock(MemfsFile* file) { file->mutex.lock(); }
EMSCRIPTEN_KEEPALIVE void wa_memfs_unlock(MemfsFile* file) { file->mutex.unlock(); }
EMSCRIPTEN_KEEPALIVE int wa_memfs_dirty(MemfsFile* file) { return file->dirty(); }

EMSCRIPTEN_KEEPALIVE uint8_t* wa_memfs_reserve(MemfsFile* file, size_t capacity, int writable, double start) {
    return file->reserve(capacity, writable, start).data();
}

EMSCRIPTEN_KEEPALIVE void wa_memfs_refresh(MemfsFile* file, double size, int mode, double atime, double mtime,
                                           double ctime) {
    file->refresh(size, mode, atime, mtime, ctime);
}

EMSCRIPTEN_KEEPALIVE void wa_memfs_attach(PosixFd* entry, MemfsFile* file, double position, int flags) {
    entry->memfs = file;
    entry->cursor = {static_cast<int64_t>(position), flags};
}

EMSCRIPTEN_KEEPALIVE double wa_memfs_position(PosixFd* entry, double position) {
    if (!std::isnan(position)) entry->cursor.offset = position;
    return entry->cursor.offset;
}

EMSCRIPTEN_KEEPALIVE void wa_memfs_flags(PosixFd* entry, int flags) { entry->cursor.flags = flags; }
EMSCRIPTEN_KEEPALIVE void wa_memfs_close(PosixFd* entry) { entry->cursor.closed = true; }

EMSCRIPTEN_KEEPALIVE void wa_memfs_publish(MemfsFile* file) {
    const auto writes = file->pending();
    if (writes.bytes.empty()) return;
    const auto& modified = file->info.st_mtim;
    wa_publish_memfs(file, writes.bytes.data(), writes.offset, writes.bytes.size(), file->info.st_size,
                     modified.tv_sec * 1'000.0 + modified.tv_nsec / 1'000'000);
    file->published();
}
}  // extern "C"

std::optional<int64_t> transfer_memfs(const DescriptorPtr& descriptor, void* data, size_t count,
                                      bool write, int64_t offset) {
    auto* host = posix_fd(descriptor);
    if (!host || !host->memfs) return std::nullopt;
    if (descriptor->closed.load(std::memory_order_acquire)) return WA_ERR_BADF;
    const auto done = host->memfs->transfer(host->cursor, data, count, write, offset);
    if (write && done && *done > 0) {
        // One pending callback drains every file with buffered writes. Clear
        // the flag before scanning so a racing write can request another turn.
        static std::atomic<bool> scheduled{false};
        if (!scheduled.exchange(true, std::memory_order_acq_rel)) {
            const auto drain = +[](void*) {
                scheduled.exchange(false, std::memory_order_acq_rel);
                wa_flush_posix_memfs();
            };
            if (!emscripten_proxy_async(emscripten_proxy_get_system_queue(), emscripten_main_runtime_thread_id(),
                                        drain, nullptr)) scheduled.store(false, std::memory_order_release);
        }
    }
    return done;
}

std::optional<int64_t> seek_memfs(const DescriptorPtr& descriptor, int64_t offset, int whence) {
    auto* host = posix_fd(descriptor);
    if (!host || !host->memfs) return std::nullopt;
    if (descriptor->closed.load(std::memory_order_acquire)) return WA_ERR_BADF;
    if (host->memfs->dirty() && emscripten_is_main_runtime_thread()) wa_flush_posix_memfs_fd(host->fd);
    return host->memfs->seek(host->cursor, offset, whence);
}

std::optional<int32_t> stat_memfs(const DescriptorPtr& descriptor, struct stat& out) {
    const auto* host = posix_fd(descriptor);
    if (!host || !host->memfs) return std::nullopt;
    if (descriptor->closed.load(std::memory_order_acquire)) return WA_ERR_BADF;
    if (host->memfs->dirty() && emscripten_is_main_runtime_thread()) wa_flush_posix_memfs_fd(host->fd);
    return host->memfs->stat(host->cursor, out);
}

bool has_memfs_file(const DescriptorPtr& descriptor) {
    const auto* host = posix_fd(descriptor);
    return host && host->memfs;
}

void flush_memfs_file(int raw) { wa_flush_posix_memfs_fd(raw); }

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
#ifdef __EMSCRIPTEN__
    if (memfs && !wa_unbind_memfs(fd, this)) owned = false;
#endif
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
    if (has_stat && emscripten_is_main_runtime_thread()) {
        if (S_ISCHR(st.st_mode)) file->console_device = wa_console_device(raw);
        if (owned && S_ISREG(st.st_mode)) {
            wa_init_memfs_io(MemfsFile::max_cached_bytes, ENOSPC, EFBIG, EOVERFLOW);
            wa_bind_memfs(raw, file.get(), &st);
        }
    }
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
