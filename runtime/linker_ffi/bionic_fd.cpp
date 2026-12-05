#include "bionic_internal.h"
#include "native_workers.h"

#include <cerrno>
#include <fcntl.h>
#include <unistd.h>

namespace wa::dbt {
namespace {

int AdoptHost(wa_kern_fd_table_t* table, int host, bool owned, int replace, uint32_t open_flags) {
    if (host < 0) return -1;
    const auto status = fcntl(host, F_GETFL);
    const auto fd_flags = fcntl(host, F_GETFD);
    const auto flags = (status < 0 ? 0u : fd::linux_open_flags(status)) |
                       (fd_flags >= 0 && (fd_flags & FD_CLOEXEC) ? WA_O_CLOEXEC : 0) |
                       (open_flags & (WA_O_CLOEXEC | WA_O_NONBLOCK));
#ifdef __EMSCRIPTEN__
    if (IsBrowserHostFd(host)) {
        fd::DescriptorPtr descriptor;
        const auto guest = fd::adopt_posix(table, host, flags, owned, replace, true, &descriptor);
        if (guest >= 0) BindBrowserFd(descriptor);
        return NativeFdResult(guest);
    }
#endif
    return NativeFdResult(fd::adopt_posix(table, host, flags, owned, replace));
}

} // namespace

BionicState::BionicState() : fds(fd::create_posix_table()) {}

#ifdef __EMSCRIPTEN__
constinit std::array<std::atomic<uint32_t>, kMemfsInodeVersions> memfs_inode_versions{};
static_assert(sizeof(memfs_inode_versions) == kMemfsInodeVersions * sizeof(uint32_t));

std::optional<int64_t> TransferMemfs(const fd::DescriptorPtr& descriptor, void* data, size_t count,
                                    bool write, int64_t offset) {
    const auto* host = fd::posix_fd(descriptor);
    if (!host || !host->memfs) return std::nullopt;
    if (!write || !count) return fd::transfer_memfs(descriptor, data, count, write, offset);

    // Size and timestamps change before a buffered write reaches the JS owner.
    // The inode is immutable even if the directory entry is renamed or removed.
    auto& version = memfs_inode_versions[host->memfs->info.st_ino % kMemfsInodeVersions];
    version.fetch_add(1);
    const auto result = fd::transfer_memfs(descriptor, data, count, write, offset);
    version.fetch_add(1);
    return result;
}
#endif

int AdoptHostedFd(wa_kern_fd_table_t* table, int fd) {
    return AdoptHost(table, fd, true, -1, WA_O_CLOEXEC | WA_O_NONBLOCK);
}

HostFdRef HostFd(const wa_dbt& dbt, uint64_t descriptor) {
    auto entry = fd::get(dbt.bionic->fds.get(), static_cast<int32_t>(descriptor));
    if (const auto* host = fd::posix_fd(entry)) return {std::move(entry), host->fd};
    errno = EBADF;
    return {};
}

int AdoptFd(wa_dbt& dbt, int host, bool owned, int replace, uint32_t open_flags) {
    return AdoptHost(dbt.bionic->fds.get(), host, owned, replace, open_flags);
}

int CloseFd(wa_dbt& dbt, int descriptor) {
    const auto result = wa_kern_fd_table_close(dbt.bionic->fds.get(), descriptor);
    if (result == WA_OK) DropDescriptorFromLoopers(dbt, descriptor);
    return NativeFdResult(result);
}

Deadline FdDeadline(int64_t ns) {
    if (ns < 0) return kNoDeadline;
    // Clock::now() and libkern's platform clock need only agree on elapsed time.
    return Clock::now() + std::chrono::nanoseconds(wa::remaining_ns(ns));
}

int ParkFd(wa_dbt& dbt, WaitKind kind, const fd::DescriptorPtr& descriptor, uint32_t epoch,
           Deadline deadline, int64_t next_probe) {
    auto& thread = *CurrentThread(dbt);
    thread.fd_wait = descriptor;
    thread.fd_epoch = epoch;
    thread.fd_probe = FdDeadline(next_probe);
    return Park(dbt, kind, reinterpret_cast<uintptr_t>(descriptor.get()), deadline);
}

void FinishFdWait(GuestThread& thread) {
    if (thread.wait.kind == WaitKind::Io || thread.wait.kind == WaitKind::Epoll ||
        thread.wait.kind == WaitKind::Connect || thread.wait.kind == WaitKind::EventRead ||
        thread.wait.kind == WaitKind::EventWrite) thread.wait = {};
    thread.fd_wait.reset();
    thread.poll_wait.clear();
    thread.fd_probe = kNoDeadline;
    thread.io_deadline = {};
}

int32_t PollFds(wa_dbt& dbt, std::span<wa_kern_pollfd_t> fds, Deadline deadline, uint64_t key) {
    auto& thread = *CurrentThread(dbt);
    const auto table = dbt.bionic->fds.get();
    for (;;) {
#ifdef __EMSCRIPTEN__
        if (dbt.bionic->browser_network && !CurrentNativeWorker(dbt)) PumpBrowserSocketReadiness();
#endif
        const auto observed = fd::table_epoch(table);
        int64_t next = -1;
        const auto ready = fd::poll(table, fds, next);
        if (ready || Clock::now() >= deadline) {
            FinishFdWait(thread);
            return ready;
        }
        thread.fd_wait.reset();
        thread.poll_wait.assign(fds.begin(), fds.end());
        thread.fd_epoch = observed;
        thread.fd_probe = FdDeadline(next);
        const auto error = Park(dbt, WaitKind::Io, key, deadline);
        if (error && error != GuestErrno(ETIMEDOUT)) {
            FinishFdWait(thread);
            return -error;
        }
    }
}

void StorePipe(wa_host_call_ctx_t& ctx, int read_end, int write_end, uint64_t destination, uint32_t flags) {
    auto& dbt = *ctx.dbt;
    const int first = AdoptFd(dbt, read_end, true, -1, flags);
    if (first < 0) {
        const int error = errno;
        close(write_end);
        return Fail(ctx, error);
    }
    const int second = AdoptFd(dbt, write_end, true, -1, flags);
    if (second < 0) {
        const int error = errno;
        CloseFd(dbt, first);
        return Fail(ctx, error);
    }
    try {
        const int32_t result[] = {first, second};
        GuestMemory(ctx).Write(destination, result, sizeof(result));
    } catch (...) {
        CloseFd(dbt, first);
        CloseFd(dbt, second);
        throw;
    }
}

} // namespace wa::dbt
