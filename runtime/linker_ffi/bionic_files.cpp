#include "bionic_internal.h"
#include "native_workers.h"
#include "elf_image.h"
#include "mounted_host_file.h"
#include "softmmu_internal.h"

#include <cerrno>
#include <climits>
#include <cstdlib>
#include <exception>
#include <fcntl.h>
#include <fnmatch.h>
#include <ftw.h>
#include <poll.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/uio.h>
#include <termios.h>
#include <unistd.h>
#include <utility>

#ifdef __EMSCRIPTEN__
#include <emscripten/emscripten.h>
#include <emscripten/threading.h>
#include <wasi/api.h>
#endif

#if !defined(__EMSCRIPTEN__)
#include <fts.h>
#endif

#if defined(__linux__) && !defined(__EMSCRIPTEN__)
#include <sys/inotify.h>
#endif

#if defined(__APPLE__)
#include <sys/mount.h>
#else
#include <sys/statfs.h>
#endif

namespace wa::dbt {

#ifdef __EMSCRIPTEN__
struct MemfsDirectory {
    struct Entry {
        uint64_t inode;
        int64_t offset;
        uint8_t type;
        std::string name;
    };
    std::vector<Entry> entries;
    fd::DescriptorPtr backing;
    uint32_t inode = 0, version = 0;
};
#endif

#if !defined(__EMSCRIPTEN__)
struct GuestFileTree {
    explicit GuestFileTree(wa_dbt& dbt) : handle(dbt, 1) {}
    ~GuestFileTree() { if (host) fts_close(host); }

    GuestBuffer handle;
    FTS* host = nullptr;
    FTSENT* current = nullptr;
    uint64_t entry = 0;
    int options = 0;
    std::vector<std::string> roots;
    std::vector<std::unique_ptr<GuestBuffer>> snapshot;
};
#endif

std::optional<GuestMountedFile> FindMountedFile(const wa_dbt& dbt, std::string_view path) {
    const auto& find = dbt.bionic->find_guest_file;
    return find && path.starts_with('/') ? find(path) : std::nullopt;
}

#ifdef __EMSCRIPTEN__
// Encode a new descriptor as fd + 1. A zero result requests the snapshot
// fallback for filesystems that do not expose an Emscripten file node.
EM_JS_DEPS(wa_reopen_mounted_file, "$FS,$MEMFS");
EM_JS(int, ReopenMountedFile, (int fd, int flags), {
    const node = FS.getStream(fd)?.node;
    if (node?.mount?.type !== MEMFS) return 0;
    try {
        return FS.open(node, flags).fd + 1;
    } catch (error) {
        if (!(error instanceof FS.ErrnoError)) throw error;
        return -error.errno;
    }
});
#endif

int OpenMountedFile(const GuestMountedFile& file, int flags) {
    if ((flags & O_ACCMODE) != O_RDONLY || (flags & (O_CREAT | O_TRUNC))) {
        errno = EROFS;
        return -1;
    }
    if (flags & O_DIRECTORY) {
        errno = file.directory ? ENOTSUP : ENOTDIR;
        return -1;
    }
    if (file.directory) {
        errno = EISDIR;
        return -1;
    }
#ifdef __EMSCRIPTEN__
    if (const auto* host = file.read.target<MountedHostFile>()) {
        // Reopen the pinned inode with its own cursor and stream operations.
        // A browser APK can serve reads directly from OPFS.
        const auto result = ReopenMountedFile(fileno(host->backing.get()), flags);
        if (result > 0) return result - 1;
        if (result < 0) {
            errno = -result;
            return -1;
        }
    }
#endif
    // Give Bionic's descriptor operations a private, seekable snapshot of data
    // from the VM filesystem. File-backed APK entries use the ELF reader.
    const auto* temp = std::getenv("TMPDIR");
    auto path = std::string(temp && *temp ? temp : "/tmp") + "/wa-native-file-XXXXXX";
    const int backing = mkstemp(path.data());
    if (backing < 0) return -1;
    struct CloseBacking {
        int fd;
        const char* path;
        ~CloseBacking() {
            const int error = errno;
            close(fd);
            unlink(path);
            errno = error;
        }
    } cleanup{backing, path.c_str()};
    std::array<uint8_t, 16 * 1024> bytes;
    for (uint64_t offset = 0; offset < file.size;) {
        const auto limit = std::min<uint64_t>(bytes.size(), file.size - offset);
        const auto count = file.read(bytes.data(), limit, offset);
        if (count <= 0 || static_cast<uint64_t>(count) > limit) {
            errno = EIO;
            return -1;
        }
        for (int64_t written = 0; written < count;) {
            const auto result = write(backing, bytes.data() + written, count - written);
            if (result < 0 && errno == EINTR) continue;
            if (result <= 0) {
                if (result == 0) errno = EIO;
                return -1;
            }
            written += result;
        }
        offset += count;
    }
    return open(path.c_str(), flags);
}

namespace {

constexpr int kAtCwd = -100;
constexpr size_t kMaxTransfer = INT32_MAX & ~(WA_PAGE_SIZE - 1u);
constexpr size_t kIovLimit = 1024;

#ifdef __EMSCRIPTEN__
// The JS filesystem stays on the owner. Workers read bounded snapshots and
// validate them in shared memory before using them.
constinit std::atomic<uint32_t> memfs_namespace_version{0};
constinit std::array<std::atomic<uint32_t>, 1024> memfs_directory_versions{};
constinit std::atomic<bool> memfs_metadata_enabled{false};
static_assert(sizeof(memfs_directory_versions) == 1024 * sizeof(uint32_t));

EM_JS_DEPS(wa_memfs_metadata, "$FS,$MEMFS,$SYSCALLS,$UTF8ToString");

EM_JS(bool, ObserveMemfsMetadata, (void* topology, void* versions, unsigned mask,
                                   void* directories, unsigned dir_mask), {
    if (FS['waTrackMemfsStat']) return true;
    if (!Module['waDbtNativeWorkerCount'] || FS.root?.mount?.type !== MEMFS || !MEMFS.ops_table) return false;
    const permissions = Object.getOwnPropertyDescriptor(FS, 'ignorePermissions');
    if (!permissions?.configurable || !permissions.set) return false;
    const index = inode => (versions >>> 2) + (inode & mask);
    const changeDirectory = node => Atomics.add(HEAPU32, (directories >>> 2) + (node.id & dir_mask), 1);
    const bump = () => Atomics.add(HEAPU32, topology >>> 2, 1);
    const observe = (object, name) => {
        const original = object[name];
        if (typeof original !== 'function') return;
        object[name] = function(...args) {
            bump();
            try { return original.apply(this, args); }
            finally { bump(); }
        };
    };
    Object.defineProperty(FS, 'ignorePermissions', { ...permissions, set(value) {
        if (value === permissions.get.call(this)) return;
        bump();
        try { permissions.set.call(this, value); }
        finally { bump(); }
    } });

    // Watch node operations as well as the FS API. AppData can call mknod
    // directly, and a change to one directory need not discard other walks.
    const dir_ops = MEMFS.ops_table.dir.node;
    for (const name of ['mknod', 'unlink', 'rmdir', 'symlink']) {
        const original = dir_ops[name];
        dir_ops[name] = function(parent, child, ...args) {
            const old = Object.hasOwn(parent.contents, child) ? parent.contents[child] : undefined;
            const invalidate = () => {
                changeDirectory(parent);
                if (old) {
                    // A cached path may have reached an unrelated directory
                    // through this link, whose inode version cannot help here.
                    if (FS.isLink(old.mode)) bump();
                    Atomics.add(HEAPU32, index(old.id), 1);
                    if (FS.isDir(old.mode)) changeDirectory(old);
                }
            };
            invalidate();
            try { return original.call(this, parent, child, ...args); }
            finally { invalidate(); }
        };
    }
    observe(dir_ops, 'rename');
    for (const name of ['mount', 'unmount', 'link', 'syncfs']) observe(FS, name);

    const watched = new WeakSet();
    const watch = node => {
        if (watched.has(node)) return index(node.id);
        // Observe fields at the node so open/truncate, writes and msync, and
        // AppData's in-place restore all invalidate metadata in the same turn.
        const fields = ['mode', 'atime', 'mtime', 'ctime'];
        if (FS.isFile(node.mode)) fields.push('usedBytes');
        if (FS.isLink(node.mode)) fields.push('link');
        const descriptors = fields.map(key => Object.getOwnPropertyDescriptor(node, key));
        if (descriptors.some(item => !item?.configurable || !item.writable)) return -1;
        const slot = index(node.id);
        const directory = FS.isDir(node.mode);
        for (let i = 0; i < fields.length; ++i) {
            const key = fields[i];
            let { value, enumerable } = descriptors[i];
            Object.defineProperty(node, key, {
                enumerable, configurable: true,
                get: () => value,
                set(next) {
                    if (next === value) return;
                    const changesLookup = (key === 'mode' && directory) || key === 'link';
                    if (changesLookup) bump();
                    else Atomics.add(HEAPU32, slot, 1);
                    value = next;
                },
            });
        }
        watched.add(node);
        return slot;
    };
    FS['waTrackMemfsStat'] = node => {
        const slot = watch(node);
        while (node.parent && node.parent !== node) {
            node = node.parent;
            if (node.mount?.type !== MEMFS || watch(node) < 0) return -1;
        }
        return slot;
    };
    return true;
});

EM_JS(bool, ReadMemfsStat, (int directory, const char* name, int follow, struct stat* info, uint32_t* version), {
    if (!FS['waTrackMemfsStat']) return false;
    try {
        const path = UTF8ToString(name);
        let node;
        if (directory < 0) node = FS.lookupPath(path, { follow: false }).node;
        else {
            const parent = FS.getStream(directory)?.node;
            if (!parent || FS.nodePermissions(parent, 'x')) return false;
            node = FS.lookupNode(parent, path);
            if (node.mounted) return false;
        }
        if (node?.mount?.type !== MEMFS || !node.node_ops.getattr || (follow && FS.isLink(node.mode))) return false;
        const slot = FS['waTrackMemfsStat'](node);
        if (slot < 0) return false;
        const stamp = Atomics.load(HEAPU32, slot);
        SYSCALLS.writeStat(info, node.node_ops.getattr(node));
        HEAPU32[version >>> 2] = stamp;
        return true;
    } catch (error) {
        if (!(error instanceof FS.ErrnoError)) throw error;
        return false;
    }
});

EM_JS(int, MemfsDirectoryInode, (int raw), {
    const node = FS.getStream(raw)?.node;
    return FS['waTrackMemfsStat'] && node?.mount?.type === MEMFS && FS.isDir(node.mode) &&
        FS['waTrackMemfsStat'](node) >= 0 ? node.id : -1;
});

EM_JS(int, CloneMemfsDirectory, (int raw, int bad_fd), {
    try {
        const stream = FS.getStream(raw);
        if (!stream) return -bad_fd;
        return FS.createStream({ ...stream, shared: { flags: stream.flags, position: 0 }, getdents: null }).fd;
    } catch (error) {
        if (!(error instanceof FS.ErrnoError)) throw error;
        return -error.errno;
    }
});

struct MemfsStat {
    struct stat info{};
    uint32_t version = 0;
};

class MemfsMetadataCache {
public:
    std::optional<struct stat> Stat(std::string_view path, bool follow) {
        std::lock_guard lock(mutex_);
        if (stats_.empty() || epoch_ != memfs_namespace_version.load()) return std::nullopt;
        const auto found = stats_.find(path);
        if (found == stats_.end()) return std::nullopt;
        const auto& record = found->second;
        if ((follow && S_ISLNK(record.info.st_mode)) || !Current(record)) return std::nullopt;
        return record.info;
    }

    std::shared_ptr<const MemfsDirectory> Directory(std::string_view path) {
        std::lock_guard lock(mutex_);
        if (directories_.empty() || epoch_ != memfs_namespace_version.load()) return {};
        const auto found = directories_.find(path);
        return found != directories_.end() && Current(*found->second) ? found->second : nullptr;
    }

    void RememberStat(const std::string& path, uint32_t epoch, const MemfsStat& record) {
        std::lock_guard lock(mutex_);
        if (ResetIfCurrent(epoch) && Current(record)) StoreStat(path, record);
    }

    void RememberDirectory(const std::string& path, uint32_t epoch,
                           const std::shared_ptr<const MemfsDirectory>& entries,
                           const std::vector<std::pair<std::string, MemfsStat>>& children) {
        std::lock_guard lock(mutex_);
        if (!ResetIfCurrent(epoch) || !Current(*entries)) return;
        if (const auto old = directories_.find(path); old != directories_.end()) {
            directory_entries_ -= old->second->entries.size();
            directories_.erase(old);
        }
        if (directories_.size() == 128 || directory_entries_ + entries->entries.size() > 3072) {
            directories_.clear();
            directory_entries_ = 0;
        }
        directories_.emplace(path, entries);
        directory_entries_ += entries->entries.size();
        for (const auto& [name, record] : children)
            if (Current(record)) StoreStat(name, record);
    }

    void Clear() {
        std::lock_guard lock(mutex_);
        Reset({});
    }

private:
    static bool Current(const MemfsStat& record) {
        return record.version == memfs_inode_versions[record.info.st_ino % kMemfsInodeVersions].load();
    }

    static bool Current(const MemfsDirectory& directory) {
        return directory.version == memfs_directory_versions[directory.inode % memfs_directory_versions.size()].load();
    }

    bool ResetIfCurrent(uint32_t epoch) {
        if (epoch != memfs_namespace_version.load()) return false;
        if (epoch != epoch_) Reset(epoch);
        return true;
    }

    void Reset(uint32_t epoch) {
        stats_.clear();
        directories_.clear();
        directory_entries_ = 0;
        epoch_ = epoch;
    }

    void StoreStat(const std::string& path, const MemfsStat& record) {
        if (stats_.size() == 2048 && !stats_.contains(path)) stats_.clear();
        stats_.insert_or_assign(path, record);
    }

    wa::FutexMutex mutex_;
    uint32_t epoch_ = 0;
    StringMap<MemfsStat> stats_;
    StringMap<std::shared_ptr<const MemfsDirectory>> directories_;
    size_t directory_entries_ = 0;
};

MemfsMetadataCache& MemfsMetadata() {
    static MemfsMetadataCache cache;
    return cache;
}

bool CacheableMemfsPath(std::string_view path) {
    return memfs_metadata_enabled.load(std::memory_order_relaxed) && path.starts_with('/') &&
           !path.ends_with("/.") && !path.ends_with("/..") &&
           path.find("/./") == path.npos && path.find("/../") == path.npos;
}
#endif

HostFdRef AtFd(const wa_host_call_ctx_t& ctx, uint64_t fd) {
    return static_cast<int32_t>(fd) == kAtCwd ? HostFdRef{{}, AT_FDCWD} : HostFd(*ctx.dbt, fd);
}

bool OnNativeWorker([[maybe_unused]] const wa_host_call_ctx_t& ctx) {
#ifdef __EMSCRIPTEN__
    return CurrentNativeWorker(*ctx.dbt) != nullptr;
#else
    return false;
#endif
}

void RequireFileOwner([[maybe_unused]] const wa_host_call_ctx_t& ctx) {
#ifdef __EMSCRIPTEN__
    if (OnNativeWorker(ctx)) throw FileHandoff{"filesystem"};
#endif
}

void RequireDescriptorOwner([[maybe_unused]] const wa_host_call_ctx_t& ctx,
                            [[maybe_unused]] const fd::DescriptorPtr& descriptor,
                            [[maybe_unused]] bool console_write = false) {
#ifdef __EMSCRIPTEN__
    if (OnNativeWorker(ctx)) {
        if (const auto reason = DescriptorHandoffReason(descriptor, console_write); !reason.empty())
            throw FileHandoff{reason};
    }
#endif
}

std::string GuestCwd(BionicState& state) {
    std::lock_guard lock(state.cwd_mutex);
    return state.cwd;
}

void SetGuestCwd(BionicState& state, std::string path) {
    std::lock_guard lock(state.cwd_mutex);
    state.cwd = std::move(path);
}

std::string MapAppDataPath([[maybe_unused]] const wa_host_call_ctx_t& ctx, std::string path) {
    const auto& map = ctx.dbt->bionic->map_app_data_path;
    if (map) return map(path);
    return path;
}

std::string UnmapAppDataPath([[maybe_unused]] const wa_host_call_ctx_t& ctx, std::string_view path) {
    const auto& unmap = ctx.dbt->bionic->unmap_app_data_path;
    if (unmap) return unmap(path);
    return std::string(path);
}

std::string Path(const wa_host_call_ctx_t& ctx, uint64_t address, int directory = AT_FDCWD) {
    auto path = GuestMemory(ctx).String(address);
    if (!path.empty() && path.front() != '/' && directory == AT_FDCWD) {
        if (const auto cwd = GuestCwd(*ctx.dbt->bionic); !cwd.empty()) path = cwd + "/" + path;
    }
    return MapAppDataPath(ctx, std::move(path));
}

bool WorkerMountedPath(std::string_view path) {
    if (path.ends_with("/..") || path.find("/../") != path.npos) return false;
    if (path.starts_with('/') && path.ends_with(".apk")) return true;
    for (const auto root : {"/system", "/apex", "/vendor", "/sys", "/data/app"}) {
        const std::string_view prefix(root);
        if (path == prefix || (path.starts_with(prefix) && path[prefix.size()] == '/')) return true;
    }
    // The proc maps generator walks the live VM. Look up only paths whose
    // metadata is available without that callback.
    if (path == "/proc" || path == "/proc/cpuinfo" || path == "/proc/meminfo") return true;
    for (const auto root : {"/proc/self", "/proc/1"}) {
        const std::string_view prefix(root);
        if (path == prefix) return true;
        if (!path.starts_with(prefix)) continue;
        const auto file = path.substr(prefix.size());
        if (file == "/cmdline" || file == "/cgroup" || file == "/stat" || file == "/status") return true;
    }
    return false;
}

std::optional<GuestMountedFile> FindFileForMetadata(const wa_host_call_ctx_t& ctx, std::string_view path) {
    if (OnNativeWorker(ctx) && !WorkerMountedPath(path)) return std::nullopt;
    return FindMountedFile(*ctx.dbt, path);
}

bool StatMountedFile(const wa_host_call_ctx_t& ctx, std::string_view path, struct stat& result) {
    const auto data = FindFileForMetadata(ctx, path);
    if (!data) return false;
    result.st_mode = data->directory ? S_IFDIR | 0555 : S_IFREG | 0444;
    result.st_nlink = 1;
    result.st_size = data->size;
    result.st_blksize = WA_PAGE_SIZE;
    result.st_blocks = (data->size + 511) / 512;
    return true;
}

#ifdef __EMSCRIPTEN__
enum class Device : unsigned { Null = 3, Random = 8, Urandom = 9 };

std::optional<Device> VirtualDevice(std::string_view path) {
    if (path == "/dev/null") return Device::Null;
    if (path == "/dev/random") return Device::Random;
    if (path == "/dev/urandom") return Device::Urandom;
    return std::nullopt;
}

struct OpenDevice {
    Device device;
    int mode;
};

int64_t ReadDevice(void* context, void* output, size_t count, int64_t) {
    const auto& device = *static_cast<const OpenDevice*>(context);
    if (device.mode == O_WRONLY) return WA_ERR_BADF;
    if (device.device == Device::Null) return 0;
    auto* bytes = static_cast<uint8_t*>(output);
    for (size_t offset = 0; offset < count;) {
        const auto size = std::min<size_t>(count - offset, 65536);
        // WASI random_get uses this worker's crypto provider, independently of FS.
        if (__wasi_random_get(bytes + offset, size)) return offset ? int64_t(offset) : -EIO;
        offset += size;
    }
    return count;
}

int64_t WriteDevice(void* context, const void*, size_t count, int64_t) {
    return static_cast<const OpenDevice*>(context)->mode == O_RDONLY ? WA_ERR_BADF : int64_t(count);
}

constexpr uint32_t kDeviceMode = S_IFCHR | 0666;
const wa_kern_fd_backend_t kDeviceBackend{
    .ops = {
        .read = [](void* c, void* bytes, size_t count) { return ReadDevice(c, bytes, count, 0); },
        .write = [](void* c, const void* bytes, size_t count) { return WriteDevice(c, bytes, count, 0); },
        .pread = ReadDevice,
        .pwrite = WriteDevice,
        .poll_mask = [](void*) -> uint32_t { return WA_EPOLLIN | WA_EPOLLOUT | 0x40 | 0x100; },
        .close = [](void* c) { delete static_cast<OpenDevice*>(c); },
    },
    .seek = [](void*, int64_t, int32_t whence) -> int64_t {
        return whence >= SEEK_SET && whence <= SEEK_END ? 0 : WA_ERR_INVALID;
    },
    .stat = [](void*, wa_stat_t* out) -> int32_t {
        *out = {.mode = kDeviceMode};
        return WA_OK;
    },
};

void WriteDeviceStat(Device device, struct stat& result) {
    result.st_mode = kDeviceMode;
    result.st_nlink = 1;
    result.st_rdev = 0x100 | static_cast<unsigned>(device);
    result.st_ino = result.st_rdev;
    result.st_blksize = WA_PAGE_SIZE;
}

void OpenVirtualDevice(wa_host_call_ctx_t& ctx, Device device, int host_flags) {
    if (host_flags & O_DIRECTORY) return Fail(ctx, ENOTDIR);
    if ((host_flags & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL)) return Fail(ctx, EEXIST);
    const auto mode = host_flags & O_ACCMODE;
    if (mode == O_ACCMODE) return Fail(ctx, EINVAL);
    auto context = std::unique_ptr<OpenDevice>(new (std::nothrow) OpenDevice{device, mode});
    if (!context) return KernelResult(ctx, WA_ERR_NOMEM);
    const auto flags = fd::linux_open_flags(host_flags & ~(O_CREAT | O_TRUNC | O_EXCL | O_NOCTTY));
    const auto result = fd::register_external(ctx.dbt->bionic->fds.get(), kDeviceBackend, context.get(),
                                               flags, &kDeviceBackend);
    if (result >= 0) context.release();
    KernelResult(ctx, result);
}
#endif

enum class Open { Plain, Checked, At, AtChecked, Create };
template <Open op> void OpenFile(wa_host_call_ctx_t& ctx) {
    constexpr bool at = op == Open::At || op == Open::AtChecked;
    constexpr bool checked = op == Open::Checked || op == Open::AtChecked;
    constexpr bool create = op == Open::Create;
    const auto fd = at ? AtFd(ctx, ctx.args[0]) : HostFdRef{{}, AT_FDCWD};
    const auto flags = create ? 0 : static_cast<int>(ctx.args[at ? 2 : 1]);
    if (checked && (flags & (00000100 | 020000000)))
        throw GuestFault{WA_ERR_FAULT};
    if (flags & 020000000)
        return Fail(ctx, ENOTSUP);
    const auto path = Path(ctx, ctx.args[at ? 1 : 0], fd);
    const auto mode = checked ? 0 : static_cast<mode_t>(ctx.args[create ? 1 : at ? 3 : 2]);
    const auto host_flags = create ? O_WRONLY | O_CREAT | O_TRUNC : fd::native_open_flags(flags);
#ifdef __EMSCRIPTEN__
    if (const auto device = VirtualDevice(path)) return OpenVirtualDevice(ctx, *device, host_flags);
#endif
    RequireFileOwner(ctx);
    const auto mounted = FindMountedFile(*ctx.dbt, path);
    const auto result = mounted ? OpenMountedFile(*mounted, host_flags) :
        openat(fd, path.c_str(), host_flags, mode);
    PosixResult(ctx, AdoptFd(*ctx.dbt, result, true, -1, flags));
}

int64_t TransferFd(wa_dbt& dbt, const fd::DescriptorPtr& descriptor, void* data,
                   size_t count, bool write, int64_t offset) {
    if (!descriptor) return WA_ERR_BADF;
    const auto host = fd::posix_fd(descriptor);
#ifdef __EMSCRIPTEN__
    if (host && CurrentNativeWorker(dbt)) {
        if (const auto cached = TransferMemfs(descriptor, data, count, write, offset)) return *cached;
        if (write && offset < 0 && host->console_device)
            if (const auto forwarded = fd::forward_console_write(descriptor, data, count)) return *forwarded;
        throw FileHandoff{host->publishes_readiness ? "network" : "platform-fd"};
    }
#endif
    if (offset >= 0) return fd::transfer(descriptor, data, count, write, offset, true);
    auto& thread = *CurrentThread(dbt);
    for (;;) {
        const auto observed = descriptor->epoch.load();
        int64_t next = -1;
        const auto done = fd::transfer(descriptor, data, count, write, -1, true, &next);
#ifdef __EMSCRIPTEN__
        if (done > 0 && write && !(host && descriptor->external->backend.regular_file))
            RefreshEpollNotifications(dbt);
#endif
        if (host && (host->socket || host->detach)) {
            if (RetrySocketIo(dbt, {descriptor, host->fd}, NativeFdResult(done), write)) continue;
            return done;
        }
        if (done != WA_ERR_AGAIN || (descriptor->flags.load(std::memory_order_acquire) & WA_O_NONBLOCK)) {
            FinishFdWait(thread);
            return done;
        }
        const auto kind = write ? WaitKind::EventWrite : WaitKind::EventRead;
        if (const auto error = ParkFd(dbt, kind, descriptor, observed, kNoDeadline, next)) {
            FinishFdWait(thread);
            return -error;
        }
    }
}

fd::DescriptorPtr TransferDescriptor(wa_dbt& dbt, int32_t number) {
    const auto& thread = *CurrentThread(dbt);
    if (thread.fd_wait && (thread.wait.kind == WaitKind::Io || thread.wait.kind == WaitKind::EventRead ||
                           thread.wait.kind == WaitKind::EventWrite)) return thread.fd_wait;
    return fd::get(dbt.bionic->fds.get(), number);
}

enum class Io { Read, Write, Pread, Pwrite, Pread64, Pwrite64 };
template <Io op, bool Checked = false, bool FromSyscall = false> void Transfer(wa_host_call_ctx_t& ctx) try {
    constexpr bool read = op == Io::Read || op == Io::Pread || op == Io::Pread64;
    constexpr bool positioned = op != Io::Read && op != Io::Write;
    constexpr bool wide = op == Io::Pread64 || op == Io::Pwrite64;
    const GuestMemory mem(ctx);
    CallReader args(ctx);
    const auto descriptor = TransferDescriptor(*ctx.dbt, args.Next());
    if (!descriptor) return KernelResult(ctx, WA_ERR_BADF);
#ifdef __EMSCRIPTEN__
    if (!fd::has_memfs_file(descriptor))
#endif
        RequireDescriptorOwner(ctx, descriptor, !read && !positioned);
    const auto address = args.Next(), count = args.Next();
    int64_t offset = -1;
    if constexpr (positioned) {
        if constexpr (FromSyscall) {
            offset = std::bit_cast<int64_t>(mem.width() == 4
                ? (ctx.args[5] << 32) | uint32_t(ctx.args[4]) : ctx.args[3]);
        } else {
            offset = wide ? static_cast<int64_t>(args.Next(ArgKind::Long)) : SignedWord(mem, args.Next());
        }
    }
    if (positioned && offset < 0) return KernelResult(ctx, WA_ERR_INVALID);
    if constexpr (Checked)
        if (count > args.Next() || count > (mem.width() == 8 ? INT64_MAX : INT32_MAX))
            throw GuestFault{WA_ERR_FAULT};
    auto size = std::min<uint64_t>(count, kMaxTransfer);
    if (descriptor->kind == fd::Kind::Event || descriptor->kind == fd::Kind::Timer)
        size = std::min<uint64_t>(size, sizeof(uint64_t));
    std::array<uint8_t, 512> local;
    std::unique_ptr<uint8_t[]> allocated;
    if (size > local.size()) allocated.reset(new uint8_t[size]);
    auto* bytes = allocated ? allocated.get() : local.data();
    if constexpr (!read) mem.Read(address, bytes, size);
    else if (size) CheckGuest(CheckMappedAccess(ctx.dbt, address, size, WA_PROT_WRITE));
    const auto result = TransferFd(*ctx.dbt, descriptor, bytes, size, !read, offset);
    KernelResult(ctx, result);
    if constexpr (read)
        if (result > 0) mem.Write(address, bytes, result);
} catch (const std::bad_alloc&) {
    KernelResult(ctx, WA_ERR_NOMEM);
}

template <bool Read> void VectorTransfer(wa_host_call_ctx_t& ctx) try {
    const GuestMemory mem(ctx);
    const auto count = static_cast<int32_t>(ctx.args[2]);
    if (count < 0 || count > int(kIovLimit)) return KernelResult(ctx, WA_ERR_INVALID);
    const auto descriptor = TransferDescriptor(*ctx.dbt, ctx.args[0]);
    if (!descriptor) return KernelResult(ctx, WA_ERR_BADF);
#ifdef __EMSCRIPTEN__
    if (!fd::has_memfs_file(descriptor))
#endif
        RequireDescriptorOwner(ctx, descriptor, !Read);
    struct Slice { uint64_t address; size_t size; };
    std::vector<Slice> vectors;
    vectors.reserve(count);
    size_t size = 0;
    uint64_t total = 0;
    const uint64_t ssize_max = mem.width() == 4 ? INT32_MAX : INT64_MAX;
    for (int i = 0; i < count; ++i) {
        const auto address = ctx.args[1] + i * 2 * mem.width();
        const auto data = mem.ReadWord(address);
        const auto length = mem.ReadWord(address + mem.width());
        if (length > ssize_max - total) return KernelResult(ctx, WA_ERR_INVALID);
        total += length;
        const auto available = std::min<uint64_t>(length, kMaxTransfer - size);
        if (available)
            CheckGuest(CheckMappedAccess(ctx.dbt, data, available, Read ? WA_PROT_WRITE : WA_PROT_READ));
        vectors.push_back({data, static_cast<size_t>(available)});
        size += available;
    }
    if (!size) return;
    // Gathering first keeps writes to a pipe and eventfd a single transaction.
    auto bytes = std::unique_ptr<uint8_t[]>(new uint8_t[size]);
    if constexpr (!Read) {
        size_t position = 0;
        for (const auto& vector : vectors) {
            mem.Read(vector.address, bytes.get() + position, vector.size);
            position += vector.size;
        }
    }
    const auto result = TransferFd(*ctx.dbt, descriptor, bytes.get(), size, !Read, -1);
    KernelResult(ctx, result);
    if constexpr (Read) {
        size_t position = 0;
        for (const auto& vector : vectors) {
            if (result <= static_cast<int64_t>(position)) break;
            const auto length = std::min<size_t>(vector.size, result - position);
            mem.Write(vector.address, bytes.get() + position, length);
            position += length;
        }
    }
} catch (const std::bad_alloc&) {
    KernelResult(ctx, WA_ERR_NOMEM);
}

template <auto Function> void FdCall(wa_host_call_ctx_t& ctx) {
    if constexpr (std::is_invocable_v<decltype(Function), int, int>)
        PosixResult(ctx, Function(HostFd(*ctx.dbt, ctx.args[0]), static_cast<int>(ctx.args[1])));
    else
        PosixResult(ctx, Function(HostFd(*ctx.dbt, ctx.args[0])));
}

template <bool Wide, bool Truncate> void OffsetCall(wa_host_call_ctx_t& ctx) {
    const GuestMemory mem(ctx);
    CallReader args(ctx);
    const auto descriptor = fd::get(ctx.dbt->bionic->fds.get(), args.Next());
    const auto offset =
        Wide ? static_cast<int64_t>(args.Next(ArgKind::Long)) : SignedWord(mem, args.Next());
    if constexpr (Truncate) {
        RequireDescriptorOwner(ctx, descriptor);
        KernelResult(ctx, fd::truncate(descriptor, offset));
    } else {
        const auto whence = static_cast<int>(args.Next());
        const auto result = [&] {
#ifdef __EMSCRIPTEN__
            if (const auto cached = fd::seek_memfs(descriptor, offset, whence)) return *cached;
#endif
            RequireDescriptorOwner(ctx, descriptor);
            return fd::seek(descriptor, offset, whence);
        }();
        if (!Wide && mem.width() == 4 && result > INT32_MAX)
            return Fail(ctx, EOVERFLOW);
        KernelResult(ctx, result);
        if constexpr (Wide)
            SetScalarResult(ctx, ArgKind::Long, ctx.ret0);
    }
}

void WriteStat(GuestMemory mem, uint64_t address, const struct stat& st) {
#if defined(__APPLE__)
    const timespec times[] = {st.st_atimespec, st.st_mtimespec, st.st_ctimespec};
#else
    const timespec times[] = {st.st_atim, st.st_mtim, st.st_ctim};
#endif
    const bool wide = mem.width() == 8;
    std::array<uint8_t, 128> bytes{};
    const auto write = [&]<class Type>(size_t offset, Type value) {
        std::memcpy(bytes.data() + offset, &value, sizeof(value));
    };
    write(0, static_cast<uint64_t>(st.st_dev));
    if (wide)
        write(8, static_cast<uint64_t>(st.st_ino));
    else {
        write(12, static_cast<uint32_t>(st.st_ino));
        write(96, static_cast<uint64_t>(st.st_ino));
    }
    write(16, static_cast<uint32_t>(st.st_mode));
    write(20, static_cast<uint32_t>(st.st_nlink));
    write(24, static_cast<uint32_t>(st.st_uid));
    write(28, static_cast<uint32_t>(st.st_gid));
    write(32, static_cast<uint64_t>(st.st_rdev));
    write(48, static_cast<int64_t>(st.st_size));
    write(56, static_cast<int32_t>(st.st_blksize));
    write(64, static_cast<int64_t>(st.st_blocks));
    for (size_t i = 0; i < 3; ++i) {
        const auto slot = 72 + 2 * mem.width() * i;
        if (wide) {
            write(slot, static_cast<int64_t>(times[i].tv_sec));
            write(slot + 8, static_cast<int64_t>(times[i].tv_nsec));
        } else {
            write(slot, static_cast<int32_t>(times[i].tv_sec));
            write(slot + 4, static_cast<int32_t>(times[i].tv_nsec));
        }
    }
    mem.Write(address, bytes.data(), wide ? 128 : 104);
}

#if !defined(__EMSCRIPTEN__)
uint64_t FileTreeEntry(wa_host_call_ctx_t& ctx, GuestFileTree& tree, const FTSENT& entry,
                       std::map<const FTSENT*, uint64_t>& ancestors) {
    const auto parent = entry.fts_parent && entry.fts_level >= 0
        ? FileTreeEntry(ctx, tree, *entry.fts_parent, ancestors) : 0;
    const GuestMemory mem(ctx);
    const auto word = mem.width();
    const auto numeric = 7 * word;
    const auto inode = numeric + 8 + 2 * word;
    const auto level = inode + 2 * word + 4;
    const auto stat_ptr = AlignUp(level + 4 * sizeof(uint16_t), word);
    const auto name = stat_ptr + word;
    const auto host_path = entry.fts_path ? std::string_view(entry.fts_path, entry.fts_pathlen) : std::string_view{};
    const auto guest_path = UnmapAppDataPath(ctx, host_path);
    const std::string_view guest_name = entry.fts_level == 0 && guest_path != host_path
        ? std::string_view(guest_path).substr(guest_path.rfind('/') + 1)
        : std::string_view(entry.fts_name, entry.fts_namelen);
    const auto path = name + guest_name.size() + 1;
    const auto stat = AlignUp(path + guest_path.size() + 1, 8);
    auto buffer = std::make_unique<GuestBuffer>(*ctx.dbt, stat + 128);
    const auto address = buffer->address;
    tree.snapshot.push_back(std::move(buffer));
    ancestors.emplace(&entry, address);
    const auto cycle = entry.fts_info == FTS_DC ? ancestors.find(entry.fts_cycle) : ancestors.end();
    mem.WriteWord(address, cycle == ancestors.end() ? 0 : cycle->second);
    mem.WriteWord(address + word, parent);
    mem.WriteWord(address + 3 * word, entry.fts_number);
    mem.WriteWord(address + 4 * word, reinterpret_cast<uintptr_t>(entry.fts_pointer));
    mem.WriteWord(address + 5 * word, address + path);
    mem.WriteWord(address + 6 * word, address + path);
    mem.Write<int32_t>(address + numeric, GuestErrno(entry.fts_errno));
    mem.Write<int32_t>(address + numeric + 4, -1);
    mem.WriteWord(address + numeric + 8, guest_path.size());
    mem.WriteWord(address + numeric + 8 + word, guest_name.size());
    mem.WriteWord(address + inode, entry.fts_ino);
    mem.WriteWord(address + inode + word, entry.fts_dev);
    mem.Write<uint32_t>(address + inode + 2 * word, entry.fts_nlink);
    mem.Write<int16_t>(address + level, entry.fts_level);
    mem.Write<uint16_t>(address + level + 2, entry.fts_info);
    mem.Write<uint16_t>(address + level + 4, entry.fts_flags);
    mem.Write<uint16_t>(address + level + 6, entry.fts_instr);
    mem.Write(address + name, guest_name.data(), guest_name.size());
    mem.Write<uint8_t>(address + name + guest_name.size(), 0);
    mem.Write(address + path, guest_path.c_str(), guest_path.size() + 1);
    if (entry.fts_level >= 0 && entry.fts_info != FTS_NS && entry.fts_statp && !(tree.options & FTS_NOSTAT)) {
        WriteStat(mem, address + stat, *entry.fts_statp);
        mem.WriteWord(address + stat_ptr, address + stat);
    }
    return address;
}

enum class Walk { Open, Read, Set, Close };
template<Walk operation> void FileTree(wa_host_call_ctx_t& ctx) {
    auto& dbt = *ctx.dbt;
    auto& trees = dbt.bionic->file_trees;
    const GuestMemory mem(ctx);
    if constexpr (operation == Walk::Open) {
        if (!ctx.args[0] || (ctx.args[1] & ~0x7fu) || ctx.args[2]) {
            SetErrno(dbt, GuestErrno(ctx.args[2] ? ENOTSUP : EINVAL));
            return;
        }
        auto tree = std::make_shared<GuestFileTree>(dbt);
        tree->options = static_cast<int>(ctx.args[1]) | FTS_NOCHDIR;
        for (auto slot = ctx.args[0];; slot += mem.width()) {
            const auto path = mem.ReadWord(slot);
            if (!path) break;
            tree->roots.push_back(Path(ctx, path));
        }
        std::vector<char*> roots;
        for (auto& path : tree->roots) roots.push_back(path.data());
        roots.push_back(nullptr);
        tree->host = fts_open(roots.data(), tree->options, nullptr);
        if (!tree->host) {
            SetErrno(dbt, GuestErrno(errno));
            return;
        }
        const auto handle = tree->handle.address;
        trees.emplace(handle, std::move(tree));
        ctx.ret0 = handle;
    } else {
        const auto found = trees.find(ctx.args[0]);
        if (found == trees.end()) {
            SetErrno(dbt, GuestErrno(EINVAL));
            if constexpr (operation != Walk::Read) ctx.ret0 = UINT64_MAX;
            return;
        }
        auto& tree = *found->second;
        if constexpr (operation == Walk::Close) {
            const auto result = fts_close(std::exchange(tree.host, nullptr));
            const auto error = errno;
            trees.erase(found);
            errno = error;
            PosixResult(ctx, result);
        } else if constexpr (operation == Walk::Set) {
            if (!tree.current || ctx.args[1] != tree.entry) return Fail(ctx, EINVAL);
            PosixResult(ctx, fts_set(tree.host, tree.current, static_cast<int>(ctx.args[2])));
        } else {
            if (tree.entry && tree.current) {
                tree.current->fts_number = SignedWord(mem, mem.ReadWord(tree.entry + 3 * mem.width()));
                tree.current->fts_pointer = reinterpret_cast<void*>(
                    static_cast<uintptr_t>(mem.ReadWord(tree.entry + 4 * mem.width())));
            }
            tree.snapshot.clear();
            tree.entry = 0;
            errno = 0;
            tree.current = fts_read(tree.host);
            if (!tree.current) {
                SetErrno(dbt, GuestErrno(errno));
                return;
            }
            std::map<const FTSENT*, uint64_t> ancestors;
            ctx.ret0 = tree.entry = FileTreeEntry(ctx, tree, *tree.current, ancestors);
        }
    }
}
#endif

void FilenameMatch(wa_host_call_ctx_t& ctx) {
    constexpr struct { int guest, host; } flags[] = {
        {0x01, FNM_NOESCAPE}, {0x02, FNM_PATHNAME}, {0x04, FNM_PERIOD},
        {0x08, FNM_LEADING_DIR}, {0x10, FNM_CASEFOLD},
    };
    int options = 0;
    for (const auto flag : flags)
        if (ctx.args[2] & flag.guest) options |= flag.host;
    const GuestMemory mem(ctx);
    const auto pattern = mem.String(ctx.args[0]);
    const auto path = mem.String(ctx.args[1]);
    ctx.ret0 = fnmatch(pattern.c_str(), path.c_str(), options) == 0 ? 0 : 1;
}

struct FileTreeWalk {
    wa_host_call_ctx_t& ctx;
    size_t prefix;
    std::exception_ptr error;
};

thread_local FileTreeWalk* current_walk = nullptr;

int VisitFile(const char* path, const struct stat* stat, int type, struct FTW* position) {
    auto& walk = *current_walk;
    try {
        int guest_type;
        switch (type) {
        case FTW_F: guest_type = 0; break;
        case FTW_D: guest_type = 1; break;
        case FTW_DNR: guest_type = 2; break;
        case FTW_DP: guest_type = 3; break;
        case FTW_NS: guest_type = 4; break;
        case FTW_SL: guest_type = 5; break;
        case FTW_SLN: guest_type = 6; break;
        default: return -1;
        }
        auto& dbt = *walk.ctx.dbt;
        const GuestMemory mem(walk.ctx);
        const auto guest = UnmapAppDataPath(walk.ctx, path);
        const std::string_view full_path(guest);
        const auto prefix = std::min(walk.prefix, full_path.size());
        const auto name = full_path.substr(prefix);
        GuestBuffer guest_path(dbt, name.size() + 1), guest_stat(dbt, 128), guest_position(dbt, 8);
        mem.Write(guest_path.address, name.data(), name.size() + 1);
        const struct stat empty{};
        WriteStat(mem, guest_stat.address, stat && type != FTW_NS ? *stat : empty);
        const auto base = name.rfind('/');
        mem.Write<int32_t>(guest_position.address, base == name.npos ? 0 : base + 1);
        mem.Write<int32_t>(guest_position.address + 4, position->level);
        const uint64_t args[] = {guest_path.address, guest_stat.address,
                                 static_cast<uint64_t>(guest_type), guest_position.address};
        uint64_t result;
        CheckGuest(wa_dbt_call(&dbt, walk.ctx.args[1], args, std::size(args), &result));
        return static_cast<int32_t>(result);
    } catch (...) {
        walk.error = std::current_exception();
        return -1;
    }
}

void WalkFiles(wa_host_call_ctx_t& ctx) {
    const auto flags = ctx.args[3];
    if (flags & ~0xfu || static_cast<int32_t>(ctx.args[2]) <= 0)
        return Fail(ctx, EINVAL);
    if (flags & 8) // FTW_CHDIR changes the process-wide working directory on the host.
        return Fail(ctx, ENOTSUP);
    const auto path = Path(ctx, ctx.args[0]);
    const auto requested = GuestMemory(ctx).String(ctx.args[0]);
    const auto cwd = GuestCwd(*ctx.dbt->bionic);
    const auto prefix = !requested.empty() && requested.front() != '/' && !cwd.empty() ? cwd.size() + 1 : 0;
    FileTreeWalk walk{ctx, prefix, {}};
    const auto previous = std::exchange(current_walk, &walk);
    const auto result = nftw(path.c_str(), VisitFile, static_cast<int32_t>(ctx.args[2]),
                            (flags & 1 ? FTW_PHYS : 0) | (flags & 2 ? FTW_MOUNT : 0) |
                            (flags & 4 ? FTW_DEPTH : 0));
    current_walk = previous;
    if (walk.error)
        std::rethrow_exception(walk.error);
    PosixResult(ctx, result);
}

enum class Stat { File, Link, Descriptor, At };

int StatDescriptor(const wa_host_call_ctx_t& ctx, uint64_t number, struct stat& result) {
    const auto descriptor = fd::get(ctx.dbt->bionic->fds.get(), number);
#ifdef __EMSCRIPTEN__
    if (const auto cached = fd::stat_memfs(descriptor, result)) return NativeFdResult(*cached);
#endif
    RequireDescriptorOwner(ctx, descriptor);
    if (const auto* host = fd::posix_fd(descriptor)) return fstat(host->fd, &result);
    wa_stat_t info{};
    const auto status = fd::stat(descriptor, &info);
    if (status < 0) return NativeFdResult(status);
#ifdef __EMSCRIPTEN__
    if (descriptor->external && descriptor->external->type == &kDeviceBackend) {
        WriteDeviceStat(static_cast<const OpenDevice*>(descriptor->external->context)->device, result);
        return 0;
    }
#endif
    result.st_mode = info.mode;
    result.st_nlink = 1;
    result.st_blksize = WA_PAGE_SIZE;
    result.st_ino = reinterpret_cast<uintptr_t>(descriptor.get());
#ifdef __EMSCRIPTEN__
    if (info.size > INT64_MAX) return NativeFdResult(WA_ERR_OVERFLOW);
    result.st_size = info.size;
    result.st_blocks = (info.size + 511) / 512;
    const auto remainder = info.mtime_ns % wa::kNsPerSecond;
    const timespec modified{static_cast<time_t>(info.mtime_ns / wa::kNsPerSecond - (remainder < 0)),
                            static_cast<long>((remainder + wa::kNsPerSecond) % wa::kNsPerSecond)};
    result.st_mtim = modified;
#endif
    return 0;
}

bool StatVirtualPath(const wa_host_call_ctx_t& ctx, std::string_view path, struct stat& result) {
#ifdef __EMSCRIPTEN__
    if (const auto device = VirtualDevice(path)) {
        WriteDeviceStat(*device, result);
        return true;
    }
#endif
    return StatMountedFile(ctx, path, result);
}

int StatPath(const wa_host_call_ctx_t& ctx, int directory, const std::string& path, bool follow,
             struct stat& result) {
#ifdef __EMSCRIPTEN__
    if (CacheableMemfsPath(path)) {
        if (const auto cached = MemfsMetadata().Stat(path, follow)) {
            result = *cached;
            return 0;
        }
        RequireFileOwner(ctx);
        if (fd::posix_access_path_alias(path.c_str())) {
            const auto epoch = memfs_namespace_version.load();
            MemfsStat record;
            if (ReadMemfsStat(-1, path.c_str(), follow, &record.info, &record.version)) {
                try {
                    MemfsMetadata().RememberStat(path, epoch, record);
                } catch (const std::bad_alloc&) {
                }
                result = record.info;
                return 0;
            }
        }
    }
#endif
    RequireFileOwner(ctx);
    return fstatat(directory, path.c_str(), &result, follow ? 0 : AT_SYMLINK_NOFOLLOW);
}

template <Stat op> void StatCall(wa_host_call_ctx_t& ctx) {
    const GuestMemory mem(ctx);
    struct stat result{};
    int status;
    if constexpr (op == Stat::Descriptor) {
        status = StatDescriptor(ctx, ctx.args[0], result);
    } else if constexpr (op == Stat::At) {
        const auto is_cwd = static_cast<int32_t>(ctx.args[0]) == kAtCwd;
        const auto path = Path(ctx, ctx.args[1], is_cwd ? AT_FDCWD : -1);
        const auto flags = ctx.args[3];
        if ((flags & 0x1000) && path.empty()) {
#ifdef __EMSCRIPTEN__
            if (is_cwd) return Fail(ctx, EBADF);
            status = StatDescriptor(ctx, ctx.args[0], result);
#else
            status = fstat(AtFd(ctx, ctx.args[0]), &result);
#endif
        } else if (StatVirtualPath(ctx, path, result)) {
            status = 0;
        } else {
            // Absolute names ignore dirfd. For a relative path the descriptor
            // still owns its namespace and stays on the filesystem owner.
            const auto directory = path.starts_with('/') || is_cwd ? HostFdRef{{}, AT_FDCWD} : AtFd(ctx, ctx.args[0]);
            status = StatPath(ctx, directory, path, !(flags & 0x100), result);
        }
    } else {
        const auto path = Path(ctx, ctx.args[0]);
        if (StatVirtualPath(ctx, path, result)) {
            status = 0;
        } else {
            status = StatPath(ctx, AT_FDCWD, path, op != Stat::Link, result);
        }
    }
    PosixResult(ctx, status);
    if (!status)
        WriteStat(mem, ctx.args[op == Stat::At ? 2 : 1], result);
}

void Statvfs(wa_host_call_ctx_t& ctx) {
    const GuestMemory mem(ctx);
    const auto path = Path(ctx, ctx.args[0]);
    struct statvfs info{};
    if (statvfs(path.c_str(), &info))
        return PosixResult(ctx, -1);
    const uint64_t values[] = {info.f_bsize,  info.f_frsize, info.f_blocks, info.f_bfree,
                               info.f_bavail, info.f_files,  info.f_ffree,  info.f_favail,
                               info.f_fsid,   info.f_flag,   info.f_namemax};
    const auto address = ctx.args[1];
    for (size_t i = 0; i < std::size(values); ++i)
        mem.WriteWord(address + i * mem.width(), values[i]);
    if (mem.width() == 8) {
        const std::array<uint32_t, 6> reserved{};
        mem.Write(address + std::size(values) * mem.width(), reserved.data(), sizeof(reserved));
    }
}

template<bool ByPath> void Statfs(wa_host_call_ctx_t& ctx) {
    const GuestMemory mem(ctx);
    struct statfs info{};
    const auto status = ByPath ? statfs(Path(ctx, ctx.args[0]).c_str(), &info)
                               : fstatfs(HostFd(*ctx.dbt, ctx.args[0]), &info);
    if (status)
        return PosixResult(ctx, -1);
    const auto width = mem.width();
    const auto address = ctx.args[1];
    std::array<uint8_t, 120> zeros{};
    mem.Write(address, zeros.data(), width == 8 ? 120 : 88);
    mem.WriteWord(address, info.f_type);
    mem.WriteWord(address + width, info.f_bsize);
    const uint64_t sizes[] = {info.f_blocks, info.f_bfree, info.f_bavail, info.f_files,
                              info.f_ffree};
    mem.Write(address + 2 * width, sizes, sizeof(sizes));
    const auto trailer = address + 2 * width + sizeof(sizes);
    mem.Write(trailer, &info.f_fsid, 8);
#if defined(__APPLE__)
    mem.WriteWord(trailer + 8, 255);
    mem.WriteWord(trailer + 8 + width, info.f_bsize);
    mem.WriteWord(trailer + 8 + 2 * width, info.f_flags & MNT_RDONLY ? 1 : 0);
#else
    mem.WriteWord(trailer + 8, info.f_namelen);
    mem.WriteWord(trailer + 8 + width, info.f_frsize);
    mem.WriteWord(trailer + 8 + 2 * width, info.f_flags);
#endif
}

enum class FilePath {
    Access,
    AccessAt,
    Unlink,
    Mkdir,
    MkdirAt,
    Mkfifo,
    Mknod,
    Rmdir,
    Remove,
    Rename,
    RenameAt,
    Link,
    Symlink,
    SymlinkAt,
    Chmod,
    UnlinkAt,
    ChmodAt,
    Truncate,
    Truncate64,
    Readlink,
    ReadlinkAt,
    Realpath,
    Chdir,
    Pathconf,
    Utime,
    Utimes,
    UtimensAt
};

bool AccessMountedFile(wa_host_call_ctx_t& ctx, std::string_view path, uint64_t mode) {
#ifdef __EMSCRIPTEN__
    if (VirtualDevice(path)) {
        if (mode & X_OK) Fail(ctx, EACCES);
        return true;
    }
#endif
    const auto mounted = FindFileForMetadata(ctx, path);
    if (!mounted) return false;
    if (mode & (mounted->directory ? W_OK : W_OK | X_OK)) Fail(ctx, EACCES);
    return true;
}

template <FilePath op, bool Checked = false> void PathCall(wa_host_call_ctx_t& ctx) {
    constexpr bool at = op == FilePath::AccessAt || op == FilePath::MkdirAt || op == FilePath::RenameAt ||
        op == FilePath::ReadlinkAt || op == FilePath::UnlinkAt || op == FilePath::ChmodAt || op == FilePath::UtimensAt;
    const GuestMemory mem(ctx);
    const auto fd = at ? AtFd(ctx, ctx.args[0]) : HostFdRef{{}, AT_FDCWD};
    const auto path = Path(ctx, ctx.args[at ? 1 : 0], fd);
    const auto p = path.c_str();
    int64_t result = 0;
    if constexpr (op == FilePath::Access || op == FilePath::AccessAt) {
        const auto mode = ctx.args[at ? 2 : 1];
        if (mode & ~(R_OK | W_OK | X_OK)) return Fail(ctx, EINVAL);
        const auto flags = at ? ctx.args[3] : 0;
        if (flags & ~0x300u) return Fail(ctx, EINVAL);
        if (AccessMountedFile(ctx, path, mode)) return;
#ifdef __EMSCRIPTEN__
        if (ctx.dbt->native_workers && !flags && path.starts_with('/')) {
            auto& cache = fd::posix_access_cache();
            const auto scope = ctx.dbt->sync_domain;
            const auto probe = cache.lookup(path, mode, scope);
            if (probe.error) {
                if (*probe.error) Fail(ctx, *probe.error);
                return;
            }
            RequireFileOwner(ctx);
            const auto error = access(p, mode) ? errno : 0;
            if (!error || error == ENOENT || error == ENOTDIR || error == EACCES || error == ELOOP) {
                if (const auto aliased = fd::posix_access_path_alias(p))
                    cache.remember(path, mode, probe.generation, error, scope, *aliased);
            }
            if (error) Fail(ctx, error);
            return;
        }
#endif
        RequireFileOwner(ctx);
        if constexpr (at) {
            result = faccessat(fd, p, mode, (flags & 0x100 ? AT_SYMLINK_NOFOLLOW : 0) |
                                             (flags & 0x200 ? AT_EACCESS : 0));
        } else {
            result = access(p, mode);
        }
    }
    if constexpr (op == FilePath::Unlink)
        result = unlink(p);
    if constexpr (op == FilePath::Mkdir)
        result = mkdir(p, ctx.args[1]);
    if constexpr (op == FilePath::MkdirAt)
        result = mkdirat(fd, p, ctx.args[2]);
    if constexpr (op == FilePath::Mkfifo || op == FilePath::Mknod) {
        const auto mode = static_cast<mode_t>(ctx.args[1]);
        if constexpr (op == FilePath::Mknod) {
            if (!S_ISFIFO(mode)) return Fail(ctx, EPERM);
        }
        if (FindMountedFile(*ctx.dbt, path)) return Fail(ctx, EROFS);
        result = mkfifo(p, mode & 07777);
    }
    if constexpr (op == FilePath::Rmdir)
        result = rmdir(p);
    if constexpr (op == FilePath::Remove)
        result = std::remove(p);
    if constexpr (op == FilePath::Rename)
        result = std::rename(p, Path(ctx, ctx.args[1]).c_str());
    if constexpr (op == FilePath::RenameAt) {
        const auto new_fd = AtFd(ctx, ctx.args[2]);
        result = renameat(fd, p, new_fd, Path(ctx, ctx.args[3], new_fd).c_str());
    }
    if constexpr (op == FilePath::Link)
        result = link(p, Path(ctx, ctx.args[1]).c_str());
    if constexpr (op == FilePath::Symlink)
        result = symlink(MapAppDataPath(ctx, mem.String(ctx.args[0])).c_str(), Path(ctx, ctx.args[1]).c_str());
    if constexpr (op == FilePath::SymlinkAt) {
        const auto new_fd = AtFd(ctx, ctx.args[1]);
        result = symlinkat(MapAppDataPath(ctx, mem.String(ctx.args[0])).c_str(), new_fd,
                           Path(ctx, ctx.args[2], new_fd).c_str());
    }
    if constexpr (op == FilePath::Chmod)
        result = chmod(p, ctx.args[1]);
    if constexpr (op == FilePath::UnlinkAt)
        result = unlinkat(fd, p, ctx.args[2] & 0x200 ? AT_REMOVEDIR : 0);
    if constexpr (op == FilePath::ChmodAt)
        result = fchmodat(fd, p, ctx.args[2], ctx.args[3] & 0x100 ? AT_SYMLINK_NOFOLLOW : 0);
    if constexpr (op == FilePath::Truncate)
        result = truncate(p, SignedWord(mem, ctx.args[1]));
    if constexpr (op == FilePath::Truncate64) {
        CallReader args(ctx);
        args.Next();
        result = truncate(p, static_cast<int64_t>(args.Next(ArgKind::Long)));
    }
    if constexpr (op == FilePath::Pathconf) {
        const auto command = ctx.args[1];
        if (command < 1 || command > 9)
            return Fail(ctx, EINVAL);
        const int options[] = {_PC_LINK_MAX,         _PC_MAX_CANON, _PC_MAX_INPUT,
                               _PC_NAME_MAX,         _PC_PATH_MAX,  _PC_PIPE_BUF,
                               _PC_CHOWN_RESTRICTED, _PC_NO_TRUNC,  _PC_VDISABLE};
        errno = 0;
        result = pathconf(p, options[command - 1]);
    }
    if constexpr (op == FilePath::Readlink || op == FilePath::ReadlinkAt) {
        if (FindMountedFile(*ctx.dbt, path)) return Fail(ctx, EINVAL);
        const auto count = ctx.args[at ? 3 : 2];
        if constexpr (Checked)
            if (count > ctx.args[at ? 4 : 3]) throw GuestFault{WA_ERR_FAULT};
        std::vector<char> bytes(std::min<uint64_t>(count, kMaxTransfer));
#ifndef __EMSCRIPTEN__
        if (count && ctx.dbt->bionic->unmap_app_data_path && bytes.size() < PATH_MAX) bytes.resize(PATH_MAX);
#endif
        result = readlinkat(fd, p, bytes.data(), bytes.size());
        if (result > 0) {
#ifndef __EMSCRIPTEN__
            if (ctx.dbt->bionic->unmap_app_data_path) {
                const auto target = UnmapAppDataPath(ctx, std::string_view(bytes.data(), result));
                result = std::min<uint64_t>(count, target.size());
                mem.Write(ctx.args[at ? 2 : 1], target.data(), result);
            } else
#endif
                mem.Write(ctx.args[at ? 2 : 1], bytes.data(), result);
        }
    }
    if constexpr (op == FilePath::Realpath || op == FilePath::Chdir) {
        if (const auto mounted = FindMountedFile(*ctx.dbt, path)) {
            if constexpr (op == FilePath::Chdir) {
                if (!mounted->directory) return Fail(ctx, ENOTDIR);
                SetGuestCwd(*ctx.dbt->bionic, path);
            } else if (ctx.args[1]) {
                mem.Write(ctx.args[1], path.c_str(), path.size() + 1);
                ctx.ret0 = ctx.args[1];
            } else {
                ctx.ret0 = CopyString(*ctx.dbt, path);
            }
            return;
        }
        std::unique_ptr<char, decltype(&std::free)> resolved(realpath(p, nullptr), std::free);
        if (!resolved) {
            SetErrno(*ctx.dbt, GuestErrno(errno));
            if constexpr (op == FilePath::Chdir)
                ctx.ret0 = UINT64_MAX;
            return;
        }
        if constexpr (op == FilePath::Chdir) {
            struct stat st{};
            if (stat(resolved.get(), &st))
                return PosixResult(ctx, -1);
            if (!S_ISDIR(st.st_mode))
                return Fail(ctx, ENOTDIR);
            SetGuestCwd(*ctx.dbt->bionic, UnmapAppDataPath(ctx, resolved.get()));
        } else if (ctx.args[1]) {
            const auto guest = UnmapAppDataPath(ctx, resolved.get());
            mem.Write(ctx.args[1], guest.c_str(), guest.size() + 1);
            ctx.ret0 = ctx.args[1];
        } else {
            ctx.ret0 = CopyString(*ctx.dbt, UnmapAppDataPath(ctx, resolved.get()));
        }
        return;
    }
    if constexpr (op == FilePath::Utime || op == FilePath::Utimes || op == FilePath::UtimensAt) {
        constexpr bool seconds_only = op == FilePath::Utime;
        const auto source = ctx.args[at ? 2 : 1];
        struct timespec times[2]{};
        if (source) {
            for (size_t i = 0; i < 2; ++i) {
                const auto address = source + i * mem.width() * (seconds_only ? 1 : 2);
                const auto fraction = seconds_only ? 0 : SignedWord(mem, mem.ReadWord(address + mem.width()));
                if (!at && (fraction < 0 || fraction >= 1000000))
                    return Fail(ctx, EINVAL);
                times[i].tv_sec = SignedWord(mem, mem.ReadWord(address));
                times[i].tv_nsec = at ? fraction : fraction * 1000;
                if (at && fraction == 0x3fffffff)
                    times[i].tv_nsec = UTIME_NOW;
                if (at && fraction == 0x3ffffffe)
                    times[i].tv_nsec = UTIME_OMIT;
            }
        }
        result = utimensat(fd, p, source ? times : nullptr,
                           at && (ctx.args[3] & 0x100) ? AT_SYMLINK_NOFOLLOW : 0);
    }
    if constexpr (op == FilePath::Pathconf) {
        if (result < 0 && !errno) {
            ctx.ret0 = UINT64_MAX;
            return;
        }
    }
    PosixResult(ctx, result);
}

void Getcwd(wa_host_call_ctx_t& ctx) {
    auto path = GuestCwd(*ctx.dbt->bionic);
    if (path.empty()) {
        std::unique_ptr<char, decltype(&std::free)> host(getcwd(nullptr, 0), std::free);
        if (!host) {
            SetErrno(*ctx.dbt, GuestErrno(errno));
            return;
        }
        path = host.get();
    }
    const auto destination = ctx.args[0], capacity = ctx.args[1];
    if ((!capacity && destination) || (capacity && capacity <= path.size())) {
        SetErrno(*ctx.dbt, GuestErrno(ERANGE));
        return;
    }
    ctx.ret0 =
        destination ? destination : AllocateGuest(*ctx.dbt, capacity ? capacity : path.size() + 1);
    if (ctx.ret0)
        GuestMemory(ctx).Write(ctx.ret0, path.c_str(), path.size() + 1);
    else
        SetErrno(*ctx.dbt, GuestErrno(ENOMEM));
}

template<bool Suffix> void Mkstemp(wa_host_call_ctx_t& ctx) {
    const GuestMemory mem(ctx);
    auto path = Path(ctx, ctx.args[0]);
    const auto length = mem.String(ctx.args[0]).size();
    const auto suffix = Suffix ? static_cast<int32_t>(ctx.args[1]) : 0;
    const auto fd = Suffix ? mkstemps(path.data(), suffix) : mkstemp(path.data());
    const auto guest = AdoptFd(*ctx.dbt, fd);
    PosixResult(ctx, guest);
    if (guest >= 0) {
        const size_t tail = 6 + suffix;
        mem.Write(ctx.args[0] + length - tail, path.data() + path.size() - tail, 6);
    }
}

void Mkdtemp(wa_host_call_ctx_t& ctx) {
    const GuestMemory mem(ctx);
    auto path = Path(ctx, ctx.args[0]);
    const auto length = mem.String(ctx.args[0]).size();
    if (!mkdtemp(path.data())) {
        SetErrno(*ctx.dbt, GuestErrno(errno));
        return;
    }
    mem.Write(ctx.args[0] + length - 6, path.data() + path.size() - 6, 6);
    ctx.ret0 = ctx.args[0];
}

template<bool Legacy> void Tempnam(wa_host_call_ctx_t& ctx) {
    auto& dbt = *ctx.dbt;
    const GuestMemory mem(ctx);
    const auto dir = !Legacy && ctx.args[0] ? Path(ctx, ctx.args[0]) : "/tmp";
    const auto prefix = !Legacy && ctx.args[1] ? mem.String(ctx.args[1], 255, true) : "";
    auto path = dir + "/" + prefix + "XXXXXX";
    const auto fd = mkstemp(path.data());
    if (fd < 0) {
        SetErrno(dbt, GuestErrno(errno));
        return;
    }
    close(fd);
    if (unlink(path.c_str())) {
        SetErrno(dbt, GuestErrno(errno));
        return;
    }
    path = UnmapAppDataPath(ctx, path);
    if constexpr (Legacy) {
        auto address = ctx.args[0];
        if (!address) {
            auto& buffer = dbt.bionic->tmpnam;
            if (!buffer) buffer = AllocateGuest(dbt, path.size() + 1);
            if (!buffer) {
                SetErrno(dbt, GuestErrno(ENOMEM));
                return;
            }
            address = buffer;
        }
        mem.Write(address, path.c_str(), path.size() + 1);
        ctx.ret0 = address;
    } else {
        ctx.ret0 = CopyString(dbt, path);
    }
}

enum class Directory { Open, FdOpen, Read, Reentrant, Close, Rewind, Descriptor };

constexpr size_t kDirectoryNameOffset = 19;

void WriteDirectoryEntry(const GuestMemory& mem, uint64_t address, uint64_t inode, int64_t offset, uint8_t type,
                         std::string_view name) {
    const auto length = name.size();
    if (length > 255) throw GuestFault{WA_ERR_OVERFLOW};
    std::array<uint8_t, 280> bytes;
    const auto record_length = static_cast<uint16_t>(AlignUp(20 + length, 8));
    std::memcpy(bytes.data(), &inode, sizeof(inode));
    std::memcpy(bytes.data() + 8, &offset, sizeof(offset));
    std::memcpy(bytes.data() + 16, &record_length, sizeof(record_length));
    bytes[18] = type;
    std::memcpy(bytes.data() + kDirectoryNameOffset, name.data(), length);
    bytes[kDirectoryNameOffset + length] = 0;
    mem.Write(address, bytes.data(), kDirectoryNameOffset + length + 1);
}

int64_t DirectoryOffset(const struct dirent& item) {
#if defined(__APPLE__)
    return item.d_seekoff;
#else
    return item.d_off;
#endif
}

void WriteDirectoryEntry(const GuestMemory& mem, uint64_t address, const struct dirent& item) {
    WriteDirectoryEntry(mem, address, item.d_ino, DirectoryOffset(item), item.d_type, item.d_name);
}

#ifdef __EMSCRIPTEN__
std::shared_ptr<const MemfsDirectory> SnapshotMemfsDirectory(wa_dbt& dbt, const std::string& path, DIR* dir,
                                                              fd::DescriptorPtr backing = {}) try {
    const auto raw = dirfd(dir);
    if (!CacheableMemfsPath(path) || !fd::posix_access_path_alias(path.c_str())) return {};
    const auto inode = MemfsDirectoryInode(raw);
    if (inode < 0) return {};
    const auto epoch = memfs_namespace_version.load();
    auto snapshot = std::make_shared<MemfsDirectory>();
    snapshot->inode = inode;
    snapshot->version = memfs_directory_versions[inode % memfs_directory_versions.size()].load();
    std::vector<std::pair<std::string, MemfsStat>> children;
    const auto prefix = path.ends_with('/') ? path : path + '/';
    struct Rewind {
        DIR* dir;
        ~Rewind() { rewinddir(dir); }
    } rewind{dir};
    for (;;) {
        errno = 0;
        const auto* item = readdir(dir);
        if (!item) {
            if (errno) return {};
            break;
        }
        if (snapshot->entries.size() == 1024) return {};
        const std::string_view name(item->d_name);
        snapshot->entries.push_back({item->d_ino, DirectoryOffset(*item), item->d_type, std::string(name)});
        if (name == "." || name == "..") continue;
        MemfsStat record;
        if (ReadMemfsStat(raw, item->d_name, 0, &record.info, &record.version))
            children.emplace_back(prefix + item->d_name, record);
    }
    if (!backing) {
        const auto copy = AdoptFd(dbt, dup(raw), true, -1, WA_O_CLOEXEC);
        if (copy < 0) return {};
        backing = fd::get(dbt.bionic->fds.get(), copy);
        CloseFd(dbt, copy);
    }
    snapshot->backing = std::move(backing);
    MemfsMetadata().RememberDirectory(path, epoch, snapshot, children);
    return snapshot;
} catch (const std::bad_alloc&) {
    return {};
}

int CloneMemfsDirectory(const MemfsDirectory& snapshot) {
    const auto raw = CloneMemfsDirectory(fd::posix_fd(snapshot.backing)->fd, EBADF);
    if (raw < 0) errno = -raw;
    return raw < 0 ? -1 : raw;
}
#endif

void AlphaSort(wa_host_call_ctx_t& ctx) {
    const GuestMemory mem(ctx);
    const auto left = mem.String(mem.ReadWord(ctx.args[0]) + kDirectoryNameOffset, 256);
    const auto right = mem.String(mem.ReadWord(ctx.args[1]) + kDirectoryNameOffset, 256);
    ctx.ret0 = left.compare(right);
}

template <Directory op> void DirectoryCall(wa_host_call_ctx_t& ctx) {
    auto& dbt = *ctx.dbt;
    const GuestMemory mem(ctx);
    auto& dirs = dbt.bionic->directories;
    const auto publish = [&](GuestDirectory directory) {
        GuestBuffer storage(dbt, 280);
        directory.entry = storage.address;
        std::lock_guard lock(dbt.bionic->directories_mutex);
        dirs.emplace(storage.address, std::move(directory));
        ctx.ret0 = std::exchange(storage.address, 0);
    };
    if constexpr (op == Directory::Open || op == Directory::FdOpen) {
        DIR* dir;
        std::string path;
        if constexpr (op == Directory::Open) {
            path = Path(ctx, ctx.args[0]);
#ifdef __EMSCRIPTEN__
            if (auto snapshot = MemfsMetadata().Directory(path)) {
                publish(GuestDirectory{nullptr, -1, 0, std::move(snapshot)});
                return;
            }
#endif
            RequireFileOwner(ctx);
            dir = opendir(path.c_str());
        } else {
            RequireFileOwner(ctx);
            const auto host = HostFd(dbt, ctx.args[0]);
            const int copy = host >= 0 ? dup(host) : -1;
            dir = copy >= 0 ? fdopendir(copy) : nullptr;
            if (!dir && copy >= 0) {
                const auto error = errno;
                close(copy);
                errno = error;
            }
        }
        if (!dir) {
            SetErrno(dbt, GuestErrno(errno));
            return;
        }
        int descriptor = -1;
        try {
            if constexpr (op == Directory::Open) {
                descriptor = AdoptFd(dbt, dup(dirfd(dir)), true, -1, WA_O_CLOEXEC);
                if (descriptor < 0) {
                    const auto error = errno;
                    closedir(dir);
                    SetErrno(dbt, GuestErrno(error));
                    return;
                }
            } else {
                descriptor = ctx.args[0];
            }
#ifdef __EMSCRIPTEN__
            if constexpr (op == Directory::Open) {
                if (auto snapshot = SnapshotMemfsDirectory(dbt, path, dir, fd::get(dbt.bionic->fds.get(), descriptor))) {
                    publish(GuestDirectory{nullptr, descriptor, 0, std::move(snapshot)});
                    closedir(dir);
                    return;
                }
            }
#endif
            publish(GuestDirectory{dir, descriptor});
        } catch (...) {
            closedir(dir);
            if constexpr (op == Directory::Open) {
                if (descriptor >= 0) CloseFd(dbt, descriptor);
            }
            throw;
        }
    } else {
        std::unique_lock lock(dbt.bionic->directories_mutex);
        auto it = dirs.find(ctx.args[0]);
        if (it == dirs.end()) {
            if constexpr (op == Directory::Read)
                SetErrno(dbt, GuestErrno(EBADF));
            else if constexpr (op == Directory::Reentrant)
                ctx.ret0 = GuestErrno(EBADF);
            else
                Fail(ctx, EBADF);
            return;
        }
        auto& directory = it->second;
        if constexpr (op == Directory::Close) {
            if (directory.host) RequireFileOwner(ctx);
            const auto closing = std::move(directory);
            dirs.erase(it);
            lock.unlock();
            if (closing.host) PosixResult(ctx, closedir(closing.host));
            if (closing.descriptor >= 0 && CloseFd(dbt, closing.descriptor) < 0 && !ctx.ret0) PosixResult(ctx, -1);
            FreeGuest(dbt, closing.entry);
        } else if constexpr (op == Directory::Rewind) {
            RequireFileOwner(ctx);
#ifdef __EMSCRIPTEN__
            if (directory.snapshot) {
                if (directory.descriptor < 0) {
                    directory.descriptor = AdoptFd(dbt, CloneMemfsDirectory(*directory.snapshot), true, -1, WA_O_CLOEXEC);
                    if (directory.descriptor < 0) return Fail(ctx, errno);
                }
                const auto raw = CloneMemfsDirectory(*directory.snapshot);
                if (raw < 0) return Fail(ctx, errno);
                directory.host = fdopendir(raw);
                if (!directory.host) {
                    const auto error = errno;
                    close(raw);
                    return Fail(ctx, error);
                }
                directory.snapshot.reset();
            }
#endif
            rewinddir(directory.host);
        } else if constexpr (op == Directory::Descriptor) {
#ifdef __EMSCRIPTEN__
            if (directory.snapshot && directory.descriptor < 0) {
                RequireFileOwner(ctx);
                directory.descriptor = AdoptFd(dbt, CloneMemfsDirectory(*directory.snapshot), true, -1, WA_O_CLOEXEC);
                if (directory.descriptor < 0) return Fail(ctx, errno);
            }
#endif
            ctx.ret0 = directory.descriptor;
        } else {
            const auto output = op == Directory::Reentrant ? ctx.args[1] : directory.entry;
            int error = 0;
            bool have_entry;
#ifdef __EMSCRIPTEN__
            if (directory.snapshot) {
                const auto& entries = directory.snapshot->entries;
                have_entry = directory.position < entries.size();
                if (have_entry) {
                    const auto& item = entries[directory.position++];
                    WriteDirectoryEntry(mem, output, item.inode, item.offset, item.type, item.name);
                }
            } else
#endif
            {
                RequireFileOwner(ctx);
                errno = 0;
                const auto* item = readdir(directory.host);
                error = errno;
                have_entry = item;
                if (item) WriteDirectoryEntry(mem, output, *item);
            }
            if constexpr (op == Directory::Reentrant) {
                mem.WriteWord(ctx.args[2], have_entry ? output : 0);
                if (!have_entry) ctx.ret0 = GuestErrno(error);
            } else {
                if (error && !have_entry) SetErrno(dbt, GuestErrno(error));
                ctx.ret0 = have_entry ? output : 0;
            }
        }
    }
}

template <bool At> void ScanDirectory(wa_host_call_ctx_t& ctx) {
    auto& dbt = *ctx.dbt;
    const GuestMemory mem(ctx);
    const auto fd = At ? AtFd(ctx, ctx.args[0]) : HostFdRef{{}, AT_FDCWD};
    const auto path = Path(ctx, ctx.args[At], fd);
    const auto output = ctx.args[1 + At];
    const auto filter = ctx.args[2 + At];
    const auto compare = ctx.args[3 + At];
    std::vector<std::unique_ptr<GuestBuffer>> entries;
    const auto append = [&](const auto& write) {
        auto entry = std::make_unique<GuestBuffer>(dbt, 280);
        write(entry->address);
        if (filter) {
            uint64_t selected;
            CheckGuest(wa_dbt_call(&dbt, filter, &entry->address, 1, &selected));
            if (!static_cast<int32_t>(selected)) return;
        }
        entries.push_back(std::move(entry));
    };
#ifdef __EMSCRIPTEN__
    if (filter || compare) RequireFileOwner(ctx);
    if (const auto snapshot = MemfsMetadata().Directory(path)) {
        for (const auto& item : snapshot->entries)
            append([&](uint64_t address) { WriteDirectoryEntry(mem, address, item.inode, item.offset, item.type, item.name); });
    } else
#endif
    {
        RequireFileOwner(ctx);
        const auto opened = openat(fd, path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (opened < 0) return PosixResult(ctx, -1);
        const std::unique_ptr<DIR, decltype(&closedir)> dir(fdopendir(opened), closedir);
        if (!dir) {
            const auto error = errno;
            close(opened);
            return Fail(ctx, error);
        }
#ifdef __EMSCRIPTEN__
        if (const auto snapshot = SnapshotMemfsDirectory(dbt, path, dir.get())) {
            for (const auto& item : snapshot->entries)
                append([&](uint64_t address) { WriteDirectoryEntry(mem, address, item.inode, item.offset, item.type, item.name); });
        } else
#endif
        for (;;) {
            errno = 0;
            const auto* item = readdir(dir.get());
            if (!item) {
                if (errno) return PosixResult(ctx, -1);
                break;
            }
            append([&](uint64_t address) { WriteDirectoryEntry(mem, address, *item); });
        }
    }
    if (compare) {
        GuestBuffer slots(dbt, 2 * mem.width());
        const uint64_t args[]{slots.address, slots.address + mem.width()};
        std::ranges::stable_sort(entries, [&](const auto& left, const auto& right) {
            mem.WriteWord(args[0], left->address);
            mem.WriteWord(args[1], right->address);
            uint64_t order;
            CheckGuest(wa_dbt_call(&dbt, compare, args, 2, &order));
            return static_cast<int32_t>(order) < 0;
        });
    }
    GuestBuffer list(dbt, std::max<size_t>(1, entries.size()) * mem.width());
    for (size_t i = 0; i < entries.size(); ++i)
        mem.WriteWord(list.address + i * mem.width(), entries[i]->address);
    mem.WriteWord(output, list.address);
    list.address = 0;
    for (auto& entry : entries) entry->address = 0;
    ctx.ret0 = entries.size();
}

#ifdef __EMSCRIPTEN__
template <typename Operation>
std::optional<int32_t> ChangeUnwatchedFd(const wa_host_call_ctx_t& ctx,
                                         const fd::DescriptorPtr& descriptor, Operation operation) {
    if (!OnNativeWorker(ctx)) return std::nullopt;
    std::unique_lock<FutexMutex> file_lock;
    if (const auto* host = fd::posix_fd(descriptor); host && host->memfs) {
        file_lock = std::unique_lock(host->memfs->mutex);
        if (host->memfs->dirty()) return std::nullopt;
    }
    auto& dbt = *ctx.dbt;
    // Serialize with ALooper_addFd while a slot becomes available for reuse.
    std::lock_guard lock(dbt.runtime_meta_mutex);
    if (!dbt.bionic->loopers.empty()) return std::nullopt;
    return operation();
}
#endif

void Close(wa_host_call_ctx_t& ctx) {
    auto& dbt = *ctx.dbt;
    const auto number = static_cast<int32_t>(ctx.args[0]);
#ifdef __EMSCRIPTEN__
    const auto table = dbt.bionic->fds.get();
    const auto descriptor = fd::get(table, number);
    if (!descriptor) return KernelResult(ctx, WA_ERR_BADF);
    if (const auto result = ChangeUnwatchedFd(ctx, descriptor, [&] { return fd::close(table, number, descriptor); }))
        return KernelResult(ctx, *result);
    RequireDescriptorOwner(ctx, descriptor);
    if (fd::has_memfs_file(descriptor))
        fd::flush_memfs_file(fd::posix_fd(descriptor)->fd);
    const auto result = fd::close(table, number, descriptor);
    if (result == WA_OK) DropDescriptorFromLoopers(dbt, number);
    KernelResult(ctx, result);
#else
    PosixResult(ctx, CloseFd(dbt, number));
#endif
}

template <int Arguments> void Dup(wa_host_call_ctx_t& ctx) {
    auto& dbt = *ctx.dbt;
    const auto table = dbt.bionic->fds.get();
    const int32_t source = ctx.args[0], target = ctx.args[1];
    if constexpr (Arguments == 1) {
        KernelResult(ctx, wa_kern_fd_table_dup(table, source));
    } else {
        const auto duplicate = [&] {
            return Arguments == 2 ? wa_kern_fd_table_dup2(table, source, target) :
                                    wa_kern_fd_table_dup3(table, source, target, ctx.args[2]);
        };
#ifdef __EMSCRIPTEN__
        if (source != target) {
            const auto replaced = fd::get(table, target);
            if (const auto result = ChangeUnwatchedFd(ctx, replaced, duplicate)) return KernelResult(ctx, *result);
            RequireDescriptorOwner(ctx, replaced);
            if (fd::has_memfs_file(replaced))
                fd::flush_memfs_file(fd::posix_fd(replaced)->fd);
        }
#endif
        const auto result = duplicate();
        if (result >= 0 && source != target) DropDescriptorFromLoopers(dbt, target);
        KernelResult(ctx, result);
    }
}

void FcntlLock(wa_host_call_ctx_t& ctx, [[maybe_unused]] int fd, int operation, bool wide) {
    const GuestMemory mem(ctx);
    const auto pointer = ctx.args[2];
    wide = wide || mem.width() == 8;
    const auto start = wide ? 8 : 4;
    const auto length = wide ? 8 : 4;
    const auto read = [&](uint64_t offset) {
        return wide ? mem.Read<int64_t>(pointer + offset) : mem.Read<int32_t>(pointer + offset);
    };
    const auto type = mem.Read<int16_t>(pointer);
    const auto whence = mem.Read<int16_t>(pointer + 2);
    const short types[] = {F_RDLCK, F_WRLCK, F_UNLCK};
    if (type < 0 || type > 2 || whence < 0 || whence > 2)
        return Fail(ctx, EINVAL);
    struct flock lock{};
    lock.l_type = types[type];
    lock.l_whence = whence;
    lock.l_start = read(start);
    lock.l_len = read(start + length);
#ifdef __EMSCRIPTEN__
    // Emscripten has one process and implements record locking as a no-op.
    // Answer the same query for a valid descriptor without entering JS FS.
    lock.l_type = F_UNLCK;
#else
    PosixResult(ctx, fcntl(fd, operation, &lock));
#endif
    if (!ctx.ret0 && operation == F_GETLK) {
        const auto result_type = lock.l_type == F_RDLCK ? 0 : lock.l_type == F_WRLCK ? 1 : 2;
        mem.Write<int16_t>(pointer, result_type);
        if (result_type != 2) {
            mem.Write<int16_t>(pointer + 2, lock.l_whence);
            if (wide) {
                mem.Write<int64_t>(pointer + start, lock.l_start);
                mem.Write<int64_t>(pointer + start + length, lock.l_len);
            } else {
                if (lock.l_start > INT32_MAX || lock.l_len > INT32_MAX)
                    return Fail(ctx, EOVERFLOW);
                mem.Write<int32_t>(pointer + start, lock.l_start);
                mem.Write<int32_t>(pointer + start + length, lock.l_len);
            }
            mem.Write<int32_t>(pointer + start + 2 * length, lock.l_pid);
        }
    }
}

void Fcntl(wa_host_call_ctx_t& ctx) {
    auto& dbt = *ctx.dbt;
    const auto table = dbt.bionic->fds.get();
    const auto command = static_cast<int32_t>(ctx.args[1]);
    switch (command) {
    case WA_F_DUPFD:
    case WA_F_DUPFD_CLOEXEC:
    case WA_F_GETFD:
    case WA_F_SETFD:
    case WA_F_GETFL:
        return KernelResult(ctx, wa_kern_fd_table_fcntl(table, ctx.args[0], command, ctx.args[2]));
    case WA_F_SETFL: {
        const auto descriptor = fd::get(table, ctx.args[0]);
        RequireDescriptorOwner(ctx, descriptor);
        return KernelResult(ctx, fd::set_status_flags(descriptor, ctx.args[2]));
    }
    default:
        break;
    }
    const auto fd = HostFd(dbt, ctx.args[0]);
    if (fd < 0) return PosixResult(ctx, -1);
    switch (command) {
    case 5:
    case 12:
        return FcntlLock(ctx, fd, F_GETLK, command == 12);
    case 6:
    case 13:
        return FcntlLock(ctx, fd, F_SETLK, command == 13);
    case 7:
    case 14:
        return FcntlLock(ctx, fd, F_SETLKW, command == 14);
    default:
        return Fail(ctx, EINVAL);
    }
}

void Ioctl(wa_host_call_ctx_t& ctx) {
    const GuestMemory mem(ctx);
    const auto table = ctx.dbt->bionic->fds.get();
    switch (ctx.args[1]) {
    case 0x541b: { // FIONREAD
        int value = 0;
        const auto host = HostFd(*ctx.dbt, ctx.args[0]);
        RequireDescriptorOwner(ctx, host.descriptor);
        if (host >= 0) {
            if (ioctl(host, FIONREAD, &value)) return PosixResult(ctx, -1);
        } else {
            const auto result = wa_kern_fd_table_ioctl(table, ctx.args[0], 0x541b,
                                                      reinterpret_cast<uintptr_t>(&value));
            if (result < 0) return KernelResult(ctx, result);
        }
        mem.Write<int32_t>(ctx.args[2], value);
        break;
    }
    case 0x5421: { // FIONBIO
        const auto value = mem.Read<int32_t>(ctx.args[2]);
        const auto descriptor = fd::get(table, ctx.args[0]);
        RequireDescriptorOwner(ctx, descriptor);
        return KernelResult(ctx, fd::set_status_flags(descriptor, value ? WA_O_NONBLOCK : 0, WA_O_NONBLOCK));
    }
    case 0x5413: { // TIOCGWINSZ
        const auto host = HostFd(*ctx.dbt, ctx.args[0]);
        RequireDescriptorOwner(ctx, host.descriptor);
        winsize size{};
        if (ioctl(host, TIOCGWINSZ, &size)) return PosixResult(ctx, -1);
        const uint16_t layout[]{size.ws_row, size.ws_col, size.ws_xpixel, size.ws_ypixel};
        mem.Write(ctx.args[2], layout, sizeof(layout));
        break;
    }
    default:
        Fail(ctx, ENOTTY);
        break;
    }
}

template <bool Flags> void Pipe(wa_host_call_ctx_t& ctx) {
    const auto table = ctx.dbt->bionic->fds.get();
    int32_t ends[2];
    const auto result = wa_kern_fd_table_pipe2(table, ends, Flags ? ctx.args[1] : 0);
    if (result < 0) return KernelResult(ctx, result);
    try {
        GuestMemory(ctx).Write(ctx.args[0], ends, sizeof(ends));
    } catch (...) {
        for (const auto fd : ends) wa_kern_fd_table_close(table, fd);
        throw;
    }
}

template<bool Flags> void EpollCreate(wa_host_call_ctx_t& ctx) {
    if (!Flags && static_cast<int32_t>(ctx.args[0]) <= 0) return KernelResult(ctx, WA_ERR_INVALID);
    KernelResult(ctx, wa_kern_fd_table_epoll_create(ctx.dbt->bionic->fds.get(), Flags ? ctx.args[0] : 0));
}

void EpollControl(wa_host_call_ctx_t& ctx) {
    const auto op = static_cast<int32_t>(ctx.args[1]);
    wa_epoll_event_t event{};
    const auto input = ctx.args[3];
    if (op != WA_EPOLL_CTL_DEL && input) event = GuestMemory(ctx).Read<wa_epoll_event_t>(input);
    KernelResult(ctx, wa_kern_fd_table_epoll_ctl(ctx.dbt->bionic->fds.get(), ctx.args[0], op,
                                               ctx.args[2], input ? &event : nullptr));
}

Deadline IoDeadline(int64_t ns, GuestThread& thread) {
    if (thread.io_deadline == Deadline{}) thread.io_deadline = FdDeadline(wa::deadline_ns(ns));
    return thread.io_deadline;
}

std::optional<int64_t> ReadDuration(const GuestMemory& mem, uint64_t address, bool microseconds,
                                    bool time64 = false) {
    const auto sec = time64 ? mem.Read<int64_t>(address) : SignedWord(mem, mem.ReadWord(address));
    const auto next = address + (time64 ? sizeof(int64_t) : mem.width());
    const auto fraction = time64 ? mem.Read<int64_t>(next) : SignedWord(mem, mem.ReadWord(next));
    const int64_t units = microseconds ? 1'000'000 : wa::kNsPerSecond;
    if (sec < 0 || fraction < 0 || fraction >= units) return std::nullopt;
    const int64_t nanos = fraction * (wa::kNsPerSecond / units);
    return std::min(sec, (INT64_MAX - nanos) / wa::kNsPerSecond) * wa::kNsPerSecond + nanos;
}

struct SignalMask {
    GuestThread& thread;
    uint64_t previous;
    SignalMask(wa_host_call_ctx_t& ctx, uint64_t address, bool full = false)
        : thread(*CurrentThread(*ctx.dbt)), previous(thread.signal_mask) {
        constexpr uint64_t unblocked = (uint64_t{1} << 8) | (uint64_t{1} << 18); // SIGKILL, SIGSTOP.
        if (address) {
            const GuestMemory mem(ctx);
            thread.signal_mask = (full ? mem.Read<uint64_t>(address) : mem.ReadWord(address)) & ~unblocked;
        }
    }
    ~SignalMask() { thread.signal_mask = previous; }
};

void EpollWaitNs(wa_host_call_ctx_t& ctx, int64_t timeout) try {
    auto& dbt = *ctx.dbt;
    auto& thread = *CurrentThread(dbt);
    const auto maximum = static_cast<int32_t>(ctx.args[2]);
    if (maximum <= 0 || maximum > INT32_MAX / int32_t(sizeof(wa_epoll_event_t)))
        return KernelResult(ctx, WA_ERR_INVALID);
    if (!ctx.args[1]) return KernelResult(ctx, WA_ERR_FAULT);
    const auto poller = thread.wait.kind == WaitKind::Epoll ? thread.fd_wait :
        fd::get(dbt.bionic->fds.get(), ctx.args[0]);
    if (!poller || !poller->epoll) return KernelResult(ctx, poller ? WA_ERR_INVALID : WA_ERR_BADF);
    size_t capacity;
    {
        std::lock_guard lock(poller->mutex);
        capacity = std::max<size_t>(1, std::min<size_t>(maximum, poller->epoll->watches.size()));
    }
#ifdef __EMSCRIPTEN__
    // A browser reactor processes the returned callbacks serially even when
    // its guest thread runs on the pool. Bound the batch so a posted local
    // wake can get a turn between socket callbacks.
    constexpr size_t kBrowserCallbackBatch = 4;
    if (dbt.bionic->browser_network)
        capacity = std::min(capacity, kBrowserCallbackBatch);
#endif
    std::vector<wa_epoll_event_t> output(capacity);
    const auto deadline = IoDeadline(timeout, thread);
    bool prefer_local = false;
#ifdef __EMSCRIPTEN__
    if (dbt.bionic->browser_network) {
        if (thread.epoll_wait_set.lock() != poller) {
            thread.epoll_wait_set = poller;
            thread.epoll_local_epoch = poller->local_epoch.load(std::memory_order_acquire);
        }
        prefer_local = true;
    }
#endif
    for (;;) {
#ifdef __EMSCRIPTEN__
        if (dbt.bionic->browser_network && !CurrentNativeWorker(dbt)) PumpBrowserSocketReadiness();
#endif
        const auto epoch = poller->epoch.load();
        int64_t next = -1;
#ifdef __EMSCRIPTEN__
        if (prefer_local && dbt.native_workers)
            thread.epoll_local_epoch = poller->local_epoch.load(std::memory_order_acquire);
        // Pool workers can run both kinds of callbacks. Give local posts the
        // first slots without suppressing readable sockets for the whole turn.
        const bool local_handoff = prefer_local && !dbt.native_workers &&
                                   thread.notification_deadline != kNoDeadline &&
                                   thread.notification_deadline > Clock::now();
#else
        constexpr bool local_handoff = false;
#endif
        const auto result = fd::epoll_scan(poller, output, next, prefer_local, local_handoff);
        if ((result != 0 && result != WA_ERR_AGAIN) || Clock::now() >= deadline) {
#ifdef __EMSCRIPTEN__
            thread.epoll_notified = false;
            if (result > 0 && dbt.bionic->browser_network) thread.last_epoll_activity = Clock::now();
#endif
            FinishFdWait(thread);
            if (result > 0) GuestMemory(ctx).Write(ctx.args[1], output.data(), result * sizeof(output[0]));
            return KernelResult(ctx, result == WA_ERR_AGAIN ? 0 : result);
        }
        if (const auto error = ParkFd(dbt, WaitKind::Epoll, poller, epoch, deadline, next);
            error && error != GuestErrno(ETIMEDOUT)) {
            FinishFdWait(thread);
            return KernelResult(ctx, -error);
        }
    }
} catch (const std::bad_alloc&) {
    FinishFdWait(*CurrentThread(*ctx.dbt));
    KernelResult(ctx, WA_ERR_NOMEM);
}

void EpollWait(wa_host_call_ctx_t& ctx) {
    EpollWaitNs(ctx, static_cast<int32_t>(ctx.args[3]) * 1'000'000LL);
}

template <bool Pwait2 = false, bool FromSyscall = false> void EpollPwait(wa_host_call_ctx_t& ctx) {
    if constexpr (FromSyscall) {
        if (ctx.args[4] && ctx.args[5] != sizeof(uint64_t)) return KernelResult(ctx, WA_ERR_INVALID);
    }
    SignalMask mask(ctx, ctx.args[4], FromSyscall);
    if constexpr (!Pwait2) return EpollWait(ctx);
    const auto time = ctx.args[3] ? ReadDuration(GuestMemory(ctx), ctx.args[3], false, true)
                                  : std::optional<int64_t>{-1};
    if (!time) return KernelResult(ctx, WA_ERR_INVALID);
    EpollWaitNs(ctx, *time);
}

void PollNs(wa_host_call_ctx_t& ctx, int64_t timeout) try {
    const GuestMemory mem(ctx);
    if (ctx.args[1] > INT32_MAX) return KernelResult(ctx, WA_ERR_INVALID);
    std::vector<wa_kern_pollfd_t> fds(ctx.args[1]);
    for (size_t i = 0; i < fds.size(); ++i) {
        const auto address = ctx.args[0] + i * 8;
        fds[i] = {mem.Read<int32_t>(address), mem.Read<uint16_t>(address + 4), 0};
    }
    auto& dbt = *ctx.dbt;
    const auto result = PollFds(dbt, fds, IoDeadline(timeout, *CurrentThread(dbt)));
    if (result >= 0) {
        for (size_t i = 0; i < fds.size(); ++i) mem.Write<uint16_t>(ctx.args[0] + i * 8 + 6, fds[i].revents);
    }
    KernelResult(ctx, result);
} catch (const std::bad_alloc&) {
    FinishFdWait(*CurrentThread(*ctx.dbt));
    KernelResult(ctx, WA_ERR_NOMEM);
}

void Poll(wa_host_call_ctx_t& ctx) {
    PollNs(ctx, static_cast<int32_t>(ctx.args[2]) * 1'000'000LL);
}

template <bool Time64 = false, bool FromSyscall = false> void Ppoll(wa_host_call_ctx_t& ctx) {
    if constexpr (FromSyscall) {
        if (ctx.args[3] && ctx.args[4] != sizeof(uint64_t)) return KernelResult(ctx, WA_ERR_INVALID);
    }
    SignalMask mask(ctx, ctx.args[3], FromSyscall);
    const auto time = ctx.args[2] ? ReadDuration(GuestMemory(ctx), ctx.args[2], false, Time64)
                                  : std::optional<int64_t>{-1};
    if (!time) return KernelResult(ctx, WA_ERR_INVALID);
    PollNs(ctx, *time);
}

template <int Operation> void FdSet(wa_host_call_ctx_t& ctx) {
    const GuestMemory mem(ctx);
    const auto fd = ctx.args[0];
    if (fd >= 1024 || ctx.args[2] < 128)
        throw GuestFault{WA_ERR_FAULT};
    const auto address = ctx.args[1] + (fd / 32) * 4;
    const auto bit = uint32_t{1} << (fd % 32);
    const auto value = mem.Read<uint32_t>(address);
    if constexpr (Operation == 0)
        ctx.ret0 = (value & bit) != 0;
    else
        mem.Write<uint32_t>(address, Operation == 1 ? value | bit : value & ~bit);
}

template <bool Pselect = false, bool Syscall = false, bool Time64 = false>
void Select(wa_host_call_ctx_t& ctx) try {
    const GuestMemory mem(ctx);
    CallReader args(ctx);
    const auto read = [&](size_t i) { return Syscall ? ctx.args[i] : args.Next(); };
    const auto nfds = static_cast<int32_t>(read(0));
    const uint64_t output[3]{read(1), read(2), read(3)};
    const auto timeout = read(4);
    auto signal = Pselect ? read(5) : 0;
    if constexpr (Pselect && Syscall) {
        if (signal) {
            const auto size = mem.ReadWord(signal + mem.width());
            signal = mem.ReadWord(signal);
            if (signal && size != sizeof(uint64_t)) return KernelResult(ctx, WA_ERR_INVALID);
        }
    }
    SignalMask mask(ctx, signal, Syscall);
    if (nfds < 0) return KernelResult(ctx, WA_ERR_INVALID);
    const auto size = AlignUp(static_cast<uint32_t>(nfds), 8 * mem.width()) / 8;
    std::array<std::vector<uint32_t>, 3> bits;
    for (size_t i = 0; i < 3; ++i) {
        if (!output[i]) continue;
        bits[i].resize(size / sizeof(uint32_t));
        mem.Read(output[i], bits[i].data(), size);
    }
    std::vector<wa_kern_pollfd_t> descriptors;
    constexpr uint32_t events[]{WA_EPOLLIN | 0x040, WA_EPOLLOUT | 0x100, WA_EPOLLPRI};
    constexpr uint32_t reported[]{events[0] | WA_EPOLLHUP | WA_EPOLLERR, events[1] | WA_EPOLLERR, events[2]};
    for (int32_t fd = 0; fd < nfds; ++fd) {
        uint32_t interest = 0;
        for (size_t i = 0; i < 3; ++i) {
            if (output[i] && (bits[i][fd / 32] & (1u << (fd % 32)))) interest |= events[i];
        }
        if (interest) descriptors.push_back({fd, interest, 0});
    }
    const auto time = timeout ? ReadDuration(mem, timeout, !Pselect, Time64) : std::optional<int64_t>{-1};
    if (!time) return KernelResult(ctx, WA_ERR_INVALID);
    auto& dbt = *ctx.dbt;
    const auto deadline = IoDeadline(*time, *CurrentThread(dbt));
    const auto result = PollFds(dbt, descriptors, deadline);
    if (result < 0) return KernelResult(ctx, result);
    for (auto& set : bits) std::ranges::fill(set, 0);
    for (const auto& fd : descriptors) {
        if (fd.revents & WA_POLLNVAL) return KernelResult(ctx, WA_ERR_BADF);
        for (size_t i = 0; i < 3; ++i) {
            if (output[i] && (fd.events & events[i]) && (fd.revents & reported[i])) {
                bits[i][fd.fd / 32] |= 1u << (fd.fd % 32);
                ++ctx.ret0;
            }
        }
    }
    for (size_t i = 0; i < 3; ++i)
        if (output[i]) mem.Write(output[i], bits[i].data(), size);
    if constexpr (!Pselect) {
        if (timeout) {
            using namespace std::chrono;
            const auto left = duration_cast<microseconds>(std::max(Clock::duration::zero(), deadline - Clock::now()));
            mem.WriteWord(timeout, left.count() / 1'000'000);
            mem.WriteWord(timeout + mem.width(), left.count() % 1'000'000);
        }
    }
} catch (const std::bad_alloc&) {
    FinishFdWait(*CurrentThread(*ctx.dbt));
    KernelResult(ctx, WA_ERR_NOMEM);
}

void Fchmod(wa_host_call_ctx_t& ctx) {
    PosixResult(ctx, fchmod(HostFd(*ctx.dbt, ctx.args[0]), ctx.args[1]));
}
void Fchown(wa_host_call_ctx_t& ctx) {
    PosixResult(ctx, fchown(HostFd(*ctx.dbt, ctx.args[0]), ctx.args[1], ctx.args[2]));
}

template<bool Follow> void ChangeOwner(wa_host_call_ctx_t& ctx) {
    const auto path = Path(ctx, ctx.args[0]);
    if (FindMountedFile(*ctx.dbt, path)) return Fail(ctx, EROFS);
    struct stat current{};
    if ((Follow ? stat : lstat)(path.c_str(), &current)) return PosixResult(ctx, -1);
    const auto uid = static_cast<uint32_t>(ctx.args[1]);
    const auto gid = static_cast<uint32_t>(ctx.args[2]);
    // Guest applications have no privilege to change backing-file ownership.
    if (current.st_uid != geteuid() || (uid != UINT32_MAX && uid != current.st_uid) ||
        (gid != UINT32_MAX && gid != current.st_gid)) return Fail(ctx, EPERM);
}

void Futimens(wa_host_call_ctx_t& ctx) {
    const auto fd = HostFd(*ctx.dbt, ctx.args[0]);
    const auto source = ctx.args[1];
    const GuestMemory mem(ctx);
    struct timespec times[2]{};
    if (source) {
        for (size_t i = 0; i < 2; ++i) {
            const auto address = source + i * 2 * mem.width();
            times[i].tv_sec = SignedWord(mem, mem.ReadWord(address));
            const auto fraction = SignedWord(mem, mem.ReadWord(address + mem.width()));
            switch (fraction) {
            case 0x3fffffff: times[i].tv_nsec = UTIME_NOW; break;
            case 0x3ffffffe: times[i].tv_nsec = UTIME_OMIT; break;
            default: times[i].tv_nsec = fraction; break;
            }
        }
    }
    PosixResult(ctx, futimens(fd, source ? times : nullptr));
}

void TtyName(wa_host_call_ctx_t& ctx) {
    const auto fd = HostFd(*ctx.dbt, ctx.args[0]);
    if (fd < 0) {
        ctx.ret0 = GuestErrno(EBADF);
        return;
    }
    std::array<char, PATH_MAX> buffer;
    const auto size = std::min<uint64_t>(buffer.size(), ctx.args[2]);
    ctx.ret0 = GuestErrno(ttyname_r(fd, buffer.data(), size));
    if (!ctx.ret0) GuestMemory(ctx).Write(ctx.args[1], buffer.data(), std::strlen(buffer.data()) + 1);
}

template <bool DataOnly> void SyncFile(wa_host_call_ctx_t& ctx) {
    const auto descriptor = fd::get(ctx.dbt->bionic->fds.get(), ctx.args[0]);
    RequireDescriptorOwner(ctx, descriptor);
    const auto* host = fd::posix_fd(descriptor);
    if (!host) {
#ifdef __EMSCRIPTEN__
        return KernelResult(ctx, fd::sync(descriptor));
#else
        return Fail(ctx, EBADF);
#endif
    }
    const auto fd = host->fd;
    // MAP_SHARED pages live in guest memory until they are copied back.
    // Resolve aliases by inode so a separately opened fd syncs them too.
    if (const auto error = ctx.dbt->bionic->FlushSharedFile(fd)) return Fail(ctx, error);
#ifdef __EMSCRIPTEN__
    fd::flush_memfs_file(fd);
#endif
#if !defined(__APPLE__)
    if constexpr (DataOnly) return PosixResult(ctx, fdatasync(fd));
#endif
    PosixResult(ctx, fsync(fd));
}

int AllocateFileRange(int fd, int64_t offset, int64_t length) {
#if defined(__APPLE__)
    struct stat info{};
    if (fstat(fd, &info)) return errno;
    const auto end = offset + length;
    if (end > info.st_size) {
        fstore_t request{F_ALLOCATEALL, F_PEOFPOSMODE, 0, end - info.st_size, 0};
        if (fcntl(fd, F_PREALLOCATE, &request) || ftruncate(fd, end)) return errno;
    }
    return 0;
#else
    return posix_fallocate(fd, offset, length);
#endif
}

template <bool Wide> void Fallocate(wa_host_call_ctx_t& ctx) {
    CallReader args(ctx);
    const auto fd = HostFd(*ctx.dbt, args.Next());
    const auto mode = static_cast<int>(args.Next());
    const GuestMemory mem(ctx);
    const auto offset = Wide ? static_cast<int64_t>(args.Next(ArgKind::Long)) : SignedWord(mem, args.Next());
    const auto length = Wide ? static_cast<int64_t>(args.Next(ArgKind::Long)) : SignedWord(mem, args.Next());
    if (fd < 0) return Fail(ctx, EBADF);
    if (offset < 0 || length <= 0 || length > INT64_MAX - offset) return Fail(ctx, EINVAL);
#if defined(__linux__) && !defined(__EMSCRIPTEN__)
    PosixResult(ctx, fallocate(fd, mode, offset, length));
#else
    if (mode != 0) return Fail(ctx, EOPNOTSUPP);
    if (const auto error = AllocateFileRange(fd, offset, length)) Fail(ctx, error);
#endif
}

template <bool Allocate, bool Wide = false> void PosixAllocation(wa_host_call_ctx_t& ctx) {
    CallReader args(ctx);
    const auto fd = HostFd(*ctx.dbt, args.Next());
    const GuestMemory mem(ctx);
    const auto offset =
        Wide ? static_cast<int64_t>(args.Next(ArgKind::Long)) : SignedWord(mem, args.Next());
    const auto length =
        Wide ? static_cast<int64_t>(args.Next(ArgKind::Long)) : SignedWord(mem, args.Next());
    if (offset < 0 || length < 0 || length > INT64_MAX - offset || (Allocate && !length)) {
        ctx.ret0 = GuestErrno(EINVAL);
        return;
    }
    if constexpr (Allocate) {
        ctx.ret0 = GuestErrno(AllocateFileRange(fd, offset, length));
    } else {
#if defined(__APPLE__)
        const auto advice = args.Next();
        if (advice > 5)
            ctx.ret0 = GuestErrno(EINVAL);
        else if (fcntl(fd, F_GETFD) < 0)
            ctx.ret0 = GuestErrno(errno);
#else
        ctx.ret0 = GuestErrno(posix_fadvise(fd, offset, length, args.Next()));
#endif
    }
}

template <bool Wide> void Sendfile(wa_host_call_ctx_t& ctx) {
    const GuestMemory mem(ctx);
    const auto out = HostFd(*ctx.dbt, ctx.args[0]), in = HostFd(*ctx.dbt, ctx.args[1]);
    if (out < 0 || in < 0)
        return PosixResult(ctx, -1);
    const auto offset_address = ctx.args[2];
    const auto limit = std::min<uint64_t>(ctx.args[3], kMaxTransfer);
    std::vector<char> bytes(limit);
    const auto offset = !offset_address ? 0 : Wide ? mem.Read<int64_t>(offset_address)
                                                  : SignedWord(mem, mem.ReadWord(offset_address));
    const auto count = offset_address ? pread(in, bytes.data(), bytes.size(), offset)
                                      : read(in, bytes.data(), bytes.size());
    if (count <= 0)
        return PosixResult(ctx, count);
    const auto result = write(out, bytes.data(), count);
    PosixResult(ctx, result);
    if (offset_address && result > 0) {
        if constexpr (Wide) mem.Write<int64_t>(offset_address, offset + result);
        else mem.WriteWord(offset_address, offset + result);
    }
    if (!offset_address && result != count)
        lseek(in, std::max<ssize_t>(result, 0) - count, SEEK_CUR);
}

void MountTable(wa_host_call_ctx_t& ctx) {
    const GuestMemory mem(ctx);
    // /proc/mounts is not a host ABI. Provide the guest's own root entry.
    const auto path = mem.String(ctx.args[0]);
    if (path != "/proc/mounts" && path != "/proc/self/mounts" && path != "/etc/mtab") {
        SetErrno(*ctx.dbt, GuestErrno(ENOENT));
        return;
    }
    uint64_t result = 0;
    const auto tmpfile = FindVirtualSymbol(*ctx.dbt, "libc.so", "tmpfile");
    CheckGuest(wa_dbt_call(ctx.dbt, tmpfile, nullptr, 0, &result));
    if (!result)
        return;
    auto& file = ctx.dbt->bionic->files.at(result);
    std::fputs("wasmandroid / tmpfs rw 0 0\n", file.host);
    std::rewind(file.host);
    ctx.ret0 = result;
}

void ReadMount(wa_host_call_ctx_t& ctx) {
    const GuestMemory mem(ctx);
    const auto it = ctx.dbt->bionic->files.find(ctx.args[0]);
    if (it == ctx.dbt->bionic->files.end()) {
        SetErrno(*ctx.dbt, GuestErrno(EBADF));
        return;
    }
    constexpr char fields[] = "wasmandroid\0/\0tmpfs\0rw";
    if (ctx.args[3] < sizeof(fields)) {
        SetErrno(*ctx.dbt, GuestErrno(ERANGE));
        return;
    }
    if (std::fgetc(it->second.host) == EOF)
        return;
    while (const auto c = std::fgetc(it->second.host))
        if (c == '\n' || c == EOF)
            break;
    mem.Write(ctx.args[2], fields, sizeof(fields));
    size_t offset = 0;
    for (size_t i = 0; i < 4; ++i) {
        mem.WriteWord(ctx.args[1] + i * mem.width(), ctx.args[2] + offset);
        offset += std::strlen(fields + offset) + 1;
    }
    mem.Write<uint64_t>(ctx.args[1] + 4 * mem.width(), 0);
    ctx.ret0 = ctx.args[1];
}

void CloseMount(wa_host_call_ctx_t& ctx) {
    const auto fclose = FindVirtualSymbol(*ctx.dbt, "libc.so", "fclose");
    uint64_t result;
    CheckGuest(wa_dbt_call(ctx.dbt, fclose, ctx.args, 1, &result));
    ctx.ret0 = 1;
}

template <bool Timer, bool Flags = true> void Eventfd(wa_host_call_ctx_t& ctx) {
    const auto table = ctx.dbt->bionic->fds.get();
    KernelResult(ctx, Timer ? wa_kern_fd_table_timerfd_create(table, ctx.args[0], ctx.args[1]) :
        wa_kern_fd_table_eventfd(table, static_cast<uint32_t>(ctx.args[0]), Flags ? ctx.args[1] : 0));
}

template <bool Set, bool Time64 = false> void TimerTime(wa_host_call_ctx_t& ctx) {
    const GuestMemory mem(ctx);
    const auto table = ctx.dbt->bionic->fds.get();
    const auto width = Time64 ? sizeof(int64_t) : mem.width();
    const auto output = ctx.args[Set ? 3 : 1];
    wa_timerfd_time_t time{}, previous{};
    int32_t result;
    if constexpr (Set) {
        if (ctx.args[1] & 2u) return Fail(ctx, ENOTSUP); // TFD_TIMER_CANCEL_ON_SET.
        if (!ctx.args[2]) return KernelResult(ctx, WA_ERR_FAULT);
        const auto interval = ReadDuration(mem, ctx.args[2], false, Time64);
        const auto value = ReadDuration(mem, ctx.args[2] + 2 * width, false, Time64);
        if (!interval || !value) return KernelResult(ctx, WA_ERR_INVALID);
        time = {*interval, *value};
        result = wa_kern_fd_table_timerfd_settime(table, ctx.args[0], ctx.args[1], &time,
                                                 output ? &previous : nullptr);
    } else {
        if (!output) return KernelResult(ctx, WA_ERR_FAULT);
        result = wa_kern_fd_table_timerfd_gettime(table, ctx.args[0], &previous);
    }
    if (result >= 0 && output) {
        const auto write = [&](uint64_t address, int64_t duration) {
            const auto sec = duration / wa::kNsPerSecond;
            const auto ns = duration % wa::kNsPerSecond;
            if constexpr (Time64) {
                mem.Write<int64_t>(address, sec);
                mem.Write<int64_t>(address + width, ns);
            } else {
                mem.WriteWord(address, sec);
                mem.WriteWord(address + width, ns);
            }
        };
        write(output, previous.interval_ns);
        write(output + 2 * width, previous.value_ns);
    }
    KernelResult(ctx, result);
}

void Isatty(wa_host_call_ctx_t& ctx) {
    ctx.ret0 = isatty(HostFd(*ctx.dbt, ctx.args[0]));
    if (!ctx.ret0)
        SetErrno(*ctx.dbt, GuestErrno(errno));
}

void TerminalAttributes(wa_host_call_ctx_t& ctx) {
    if (HostFd(*ctx.dbt, ctx.args[0]) < 0) return PosixResult(ctx, -1);
    // Guest application descriptors have no terminal line discipline.
    Fail(ctx, ENOTTY);
}

enum class NotifyWatch { Create, Add, Remove };
template <NotifyWatch operation> void Inotify(wa_host_call_ctx_t& ctx) {
#if defined(__linux__) && !defined(__EMSCRIPTEN__)
    auto& dbt = *ctx.dbt;
    if constexpr (operation == NotifyWatch::Create) {
        if (ctx.args[0] & ~0x80800u) return Fail(ctx, EINVAL);
        const auto flags = (ctx.args[0] & 0x80000 ? IN_CLOEXEC : 0) |
                           (ctx.args[0] & 0x800 ? IN_NONBLOCK : 0);
        return PosixResult(ctx, AdoptFd(dbt, inotify_init1(flags), true, -1, ctx.args[0]));
    } else if constexpr (operation == NotifyWatch::Add) {
        const auto fd = HostFd(dbt, ctx.args[0]);
        return PosixResult(ctx, inotify_add_watch(fd, Path(ctx, ctx.args[1]).c_str(), ctx.args[2]));
    } else {
        const auto fd = HostFd(dbt, ctx.args[0]);
        return PosixResult(ctx, inotify_rm_watch(fd, ctx.args[1]));
    }
#else
    Fail(ctx, ENOSYS);
#endif
}

} // namespace

bool HandleFdSyscall(wa_host_call_ctx_t& ctx, uint64_t number) {
    if (number >= UINT32_MAX) return false;
    constexpr struct {
        uint32_t arm64, arm32;
        size_t argc;
        void (*operation)(wa_host_call_ctx_t&);
    } calls[] = {
        {63, 3, 3, Transfer<Io::Read>},
        {64, 4, 3, Transfer<Io::Write>},
        {65, 145, 3, VectorTransfer<true>},
        {66, 146, 3, VectorTransfer<false>},
        {67, 180, 4, Transfer<Io::Pread64, false, true>},
        {68, 181, 4, Transfer<Io::Pwrite64, false, true>},
#ifdef __EMSCRIPTEN__
        {48, 334, 3, PathCall<FilePath::AccessAt>},
        {439, 439, 4, PathCall<FilePath::AccessAt>},
        {62, 19, 3, OffsetCall<false, false>},
        {79, 327, 4, StatCall<Stat::At>},
        {80, 197, 2, StatCall<Stat::Descriptor>},
#endif
        {56, 322, 4, OpenFile<Open::At>},
        {57, 6, 1, Close},
        {59, 359, 2, Pipe<true>},
        {UINT32_MAX, 42, 1, Pipe<false>},
        {19, 356, 2, Eventfd<false>},
        {UINT32_MAX, 351, 1, Eventfd<false, false>},
        {85, 350, 2, Eventfd<true>},
        {86, 353, 4, TimerTime<true>},
        {87, 354, 2, TimerTime<false>},
        {UINT32_MAX, 411, 4, TimerTime<true, true>},
        {UINT32_MAX, 410, 2, TimerTime<false, true>},
        {20, 357, 1, EpollCreate<true>},
        {UINT32_MAX, 250, 1, EpollCreate<false>},
        {21, 251, 4, EpollControl},
        {22, 346, 6, EpollPwait<false, true>},
        {441, 441, 6, EpollPwait<true, true>},
        {UINT32_MAX, 252, 4, EpollWait},
        {23, 41, 1, Dup<1>},
        {UINT32_MAX, 63, 2, Dup<2>},
        {24, 358, 3, Dup<3>},
        {25, 55, 3, Fcntl},
        {UINT32_MAX, 221, 3, Fcntl},
        {29, 54, 3, Ioctl},
        {UINT32_MAX, 168, 3, Poll},
        {73, 336, 5, Ppoll<false, true>},
        {UINT32_MAX, 414, 5, Ppoll<true, true>},
        {72, 335, 6, Select<true, true>},
        {UINT32_MAX, 413, 6, Select<true, true, true>},
        {UINT32_MAX, 142, 5, Select<false, true>},
    };
    for (const auto& call : calls) {
        if (number != (ctx.arch == WA_ARCH_ARM32 ? call.arm32 : call.arm64)) continue;
        CallReader arguments(ctx);
        arguments.Next(); // syscall number
        // syscall() takes machine words. Keep the ARM EABI offset alignment
        // used by the direct prctl/syscall trap ABI.
        if (ctx.arch == WA_ARCH_ARM32 && (number == 180 || number == 181)) {
            for (size_t i = 0; i < 6; ++i) ctx.args[i] = arguments.Next();
        } else {
            for (size_t i = 0; i < call.argc; ++i) ctx.args[i] = arguments.Next();
        }
#ifdef __EMSCRIPTEN__
        if (call.arm64 == 48) ctx.args[3] = 0; // Linux faccessat has no flags argument.
        try {
            call.operation(ctx);
        } catch (FileHandoff& handoff) {
            handoff.syscall = number;
            throw;
        }
#else
        call.operation(ctx);
#endif
        return true;
    }
    return false;
}

std::string GuestPath(const wa_host_call_ctx_t& ctx, uint64_t address) {
    return Path(ctx, address);
}

#ifdef __EMSCRIPTEN__
void ClearMemfsMetadata() { MemfsMetadata().Clear(); }
#endif

void RegisterFiles(wa_dbt& dbt) {
#ifdef __EMSCRIPTEN__
    if (emscripten_is_main_runtime_thread() && fd::posix_access_path_alias("/")) {
        memfs_metadata_enabled.store(ObserveMemfsMetadata(&memfs_namespace_version, memfs_inode_versions.data(),
            kMemfsInodeVersions - 1, memfs_directory_versions.data(), memfs_directory_versions.size() - 1));
    }
#endif
#define PATH(name, op) {#name, Dispatch<PathCall<FilePath::op>>}
#define DIR(name, op) {#name, Dispatch<DirectoryCall<Directory::op>>}
#define FD(name)                                                                                   \
    {                                                                                              \
        #name, Dispatch<FdCall<::name>>                                                            \
    }
    const Builtin c[] = {
        {"open", Dispatch<OpenFile<Open::Plain>>},
        {"open64", Dispatch<OpenFile<Open::Plain>>},
        {"creat", Dispatch<OpenFile<Open::Create>>},
        {"creat64", Dispatch<OpenFile<Open::Create>>},
        {"__open_2", Dispatch<OpenFile<Open::Checked>>},
        {"openat", Dispatch<OpenFile<Open::At>>},
        {"openat64", Dispatch<OpenFile<Open::At>>},
        {"__openat_2", Dispatch<OpenFile<Open::AtChecked>>},
        {"close", Dispatch<Close>},
        {"dup", Dispatch<Dup<1>>},
        {"dup2", Dispatch<Dup<2>>},
        {"dup3", Dispatch<Dup<3>>},
        {"fsync", Dispatch<SyncFile<false>>},
        FD(flock),
        {"isatty", Dispatch<Isatty>},
        {"tcgetattr", Dispatch<TerminalAttributes>},
        {"tcsetattr", Dispatch<TerminalAttributes>},
        {"read", Dispatch<Transfer<Io::Read>>},
        {"__read_chk", Dispatch<Transfer<Io::Read, true>>},
        {"write", Dispatch<Transfer<Io::Write>>},
        {"__write_chk", Dispatch<Transfer<Io::Write, true>>},
        {"pread", Dispatch<Transfer<Io::Pread>>},
        {"pread64", Dispatch<Transfer<Io::Pread64>>},
        {"__pread_chk", Dispatch<Transfer<Io::Pread, true>>},
        {"__pread64_chk", Dispatch<Transfer<Io::Pread64, true>>},
        {"pwrite", Dispatch<Transfer<Io::Pwrite>>},
        {"pwrite64", Dispatch<Transfer<Io::Pwrite64>>},
        {"__pwrite_chk", Dispatch<Transfer<Io::Pwrite, true>>},
        {"__pwrite64_chk", Dispatch<Transfer<Io::Pwrite64, true>>},
        {"readv", Dispatch<VectorTransfer<true>>},
        {"writev", Dispatch<VectorTransfer<false>>},
        {"lseek", Dispatch<OffsetCall<false, false>>},
        {"lseek64", Dispatch<OffsetCall<true, false>>},
        {"ftruncate", Dispatch<OffsetCall<false, true>>},
        {"ftruncate64", Dispatch<OffsetCall<true, true>>},
        {"fstat", Dispatch<StatCall<Stat::Descriptor>>},
        {"fstat64", Dispatch<StatCall<Stat::Descriptor>>},
        {"stat", Dispatch<StatCall<Stat::File>>},
        {"stat64", Dispatch<StatCall<Stat::File>>},
        {"lstat", Dispatch<StatCall<Stat::Link>>},
        {"lstat64", Dispatch<StatCall<Stat::Link>>},
        {"fstatat", Dispatch<StatCall<Stat::At>>},
        {"fstatat64", Dispatch<StatCall<Stat::At>>},
        {"statvfs", Dispatch<Statvfs>},
        {"fstatfs", Dispatch<Statfs<false>>},
        {"statfs", Dispatch<Statfs<true>>},
        PATH(access, Access),
        PATH(faccessat, AccessAt),
#ifdef __EMSCRIPTEN__
        PATH(faccessat2, AccessAt),
#endif
        PATH(unlink, Unlink),
        PATH(mkdir, Mkdir),
        PATH(mkdirat, MkdirAt),
        PATH(mkfifo, Mkfifo),
        PATH(mknod, Mknod),
        PATH(rmdir, Rmdir),
        PATH(rename, Rename),
        PATH(renameat, RenameAt),
        PATH(remove, Remove),
        PATH(link, Link),
        PATH(symlink, Symlink),
        PATH(symlinkat, SymlinkAt),
        PATH(chmod, Chmod),
        PATH(fchmodat, ChmodAt),
        PATH(unlinkat, UnlinkAt),
        PATH(truncate, Truncate),
        PATH(truncate64, Truncate64),
        PATH(readlink, Readlink),
        {"__readlink_chk", Dispatch<PathCall<FilePath::Readlink, true>>},
        PATH(readlinkat, ReadlinkAt),
        PATH(realpath, Realpath),
        PATH(chdir, Chdir),
        PATH(pathconf, Pathconf),
        PATH(utime, Utime),
        PATH(utimes, Utimes),
        PATH(utimensat, UtimensAt),
        {"getcwd", Dispatch<Getcwd>},
        {"mkstemp", Dispatch<Mkstemp<false>>},
        {"mkstemp64", Dispatch<Mkstemp<false>>},
        {"mkstemps", Dispatch<Mkstemp<true>>},
        {"mkdtemp", Dispatch<Mkdtemp>},
        {"nftw", Dispatch<WalkFiles>},
        {"fnmatch", Dispatch<FilenameMatch>},
#if !defined(__EMSCRIPTEN__)
        {"fts_open", Dispatch<FileTree<Walk::Open>>},
        {"fts_read", Dispatch<FileTree<Walk::Read>>},
        {"fts_set", Dispatch<FileTree<Walk::Set>>},
        {"fts_close", Dispatch<FileTree<Walk::Close>>},
#endif
        {"tempnam", Dispatch<Tempnam<false>>},
        {"tmpnam", Dispatch<Tempnam<true>>},
        DIR(opendir, Open),
        DIR(fdopendir, FdOpen),
        DIR(readdir, Read),
        {"scandir", Dispatch<ScanDirectory<false>>},
        {"scandir64", Dispatch<ScanDirectory<false>>},
        {"scandirat", Dispatch<ScanDirectory<true>>},
        {"scandirat64", Dispatch<ScanDirectory<true>>},
        {"alphasort", Dispatch<AlphaSort>},
        {"alphasort64", Dispatch<AlphaSort>},
        DIR(readdir64, Read),
        DIR(readdir_r, Reentrant),
        DIR(closedir, Close),
        DIR(rewinddir, Rewind),
        DIR(dirfd, Descriptor),
        {"fcntl", Dispatch<Fcntl>},
#ifdef __EMSCRIPTEN__
        {"fcntl64", Dispatch<Fcntl>},
#endif
        {"ioctl", Dispatch<Ioctl>},
        {"pipe", Dispatch<Pipe<false>>},
        {"pipe2", Dispatch<Pipe<true>>},
        {"poll", Dispatch<Poll>},
        {"ppoll", Dispatch<Ppoll<>>},
        {"epoll_create", Dispatch<EpollCreate<false>>},
        {"epoll_create1", Dispatch<EpollCreate<true>>},
        {"epoll_ctl", Dispatch<EpollControl>},
        {"epoll_wait", Dispatch<EpollWait>},
        {"epoll_pwait", Dispatch<EpollPwait<>>},
        {"epoll_pwait2", Dispatch<EpollPwait<true>>},
        {"select", Dispatch<Select<>>},
        {"pselect", Dispatch<Select<true>>},
        {"__FD_ISSET_chk", Dispatch<FdSet<0>>},
        {"__FD_SET_chk", Dispatch<FdSet<1>>},
        {"__FD_CLR_chk", Dispatch<FdSet<2>>},
        {"fchmod", Dispatch<Fchmod>},
        {"fchown", Dispatch<Fchown>},
        {"chown", Dispatch<ChangeOwner<true>>},
        {"lchown", Dispatch<ChangeOwner<false>>},
        {"futimens", Dispatch<Futimens>},
        {"ttyname_r", Dispatch<TtyName>},
        {"fdatasync", Dispatch<SyncFile<true>>},
        {"posix_fallocate", Dispatch<PosixAllocation<true>>},
        {"fallocate", Dispatch<Fallocate<false>>},
        {"fallocate64", Dispatch<Fallocate<true>>},
        {"posix_fadvise", Dispatch<PosixAllocation<false>>},
        {"posix_fadvise64", Dispatch<PosixAllocation<false, true>>},
        {"posix_fallocate64", Dispatch<PosixAllocation<true, true>>},
        {"sendfile", Dispatch<Sendfile<false>>},
        {"sendfile64", Dispatch<Sendfile<true>>},
        {"setmntent", Dispatch<MountTable>},
        {"getmntent_r", Dispatch<ReadMount>},
        {"endmntent", Dispatch<CloseMount>},
        {"eventfd", Dispatch<Eventfd<false>>},
        {"eventfd2", Dispatch<Eventfd<false>>},
        {"timerfd_create", Dispatch<Eventfd<true>>},
        {"timerfd_gettime", Dispatch<TimerTime<false>>},
        {"timerfd_settime", Dispatch<TimerTime<true>>},
        {"inotify_init1", Dispatch<Inotify<NotifyWatch::Create>>},
        {"inotify_add_watch", Dispatch<Inotify<NotifyWatch::Add>>},
        {"inotify_rm_watch", Dispatch<Inotify<NotifyWatch::Remove>>},
    };
#undef FD
#undef DIR
#undef PATH
    Register(dbt, "libc.so", c);
    RegisterMappings(dbt);
}

} // namespace wa::dbt
