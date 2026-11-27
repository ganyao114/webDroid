#include "bionic_internal.h"

#include <cerrno>
#include <fcntl.h>
#include <unistd.h>

namespace wa::dbt {

GuestEvent::~GuestEvent() {
    if (notification >= 0)
        close(notification);
}

int HostFd(const wa_dbt& dbt, uint64_t descriptor) {
    const auto found = dbt.bionic->descriptors.find(static_cast<int32_t>(descriptor));
    if (found != dbt.bionic->descriptors.end())
        return found->second.host;
    errno = EBADF;
    return -1;
}

int AdoptFd(wa_dbt& dbt, int host, bool owned, int minimum) {
    if (host < 0)
        return -1;
    auto& descriptors = dbt.bionic->descriptors;
    auto candidate = descriptors.lower_bound(minimum);
    while (candidate != descriptors.end() && candidate->first == minimum) {
        if (minimum == INT32_MAX) {
            if (owned)
                close(host);
            errno = EMFILE;
            return -1;
        }
        ++minimum;
        ++candidate;
    }
    try {
        descriptors.emplace_hint(candidate, minimum, GuestDescriptor{host, owned, {}});
    } catch (...) {
        if (owned)
            close(host);
        throw;
    }
    return minimum;
}

int CloseFd(wa_dbt& dbt, int descriptor) {
    auto& descriptors = dbt.bionic->descriptors;
    auto found = descriptors.find(descriptor);
    if (found == descriptors.end()) {
        errno = EBADF;
        return -1;
    }
    const auto result = found->second.owned ? close(found->second.host) : 0;
    descriptors.erase(found);
    RemoveEpollInterests(dbt, descriptor);
    DropDescriptorFromLoopers(dbt, descriptor);
    return result;
}

void StorePipe(wa_host_call_ctx_t& ctx, int read_end, int write_end, uint64_t destination) {
    auto& dbt = *ctx.dbt;
    int first = -1, second = -1;
    try {
        first = AdoptFd(dbt, read_end);
        if (first >= 0)
            second = AdoptFd(dbt, write_end);
        else
            close(write_end);
        if (first >= 0 && second >= 0) {
#ifdef __EMSCRIPTEN__
            if (dbt.bionic->browser_network) {
                const auto id = dbt.bionic->next_event++;
                dbt.bionic->descriptors.at(first).pipe_id = id;
                auto& peer = dbt.bionic->descriptors.at(second);
                peer.pipe_id = id;
                peer.second_endpoint = true;
            }
#endif
            const int32_t result[] = {first, second};
            GuestMemory(ctx).Write(destination, result, sizeof(result));
            return;
        }
    } catch (...) {
        if (first < 0)
            close(write_end);
        if (first >= 0)
            CloseFd(dbt, first);
        if (second >= 0)
            CloseFd(dbt, second);
        throw;
    }
    const int error = errno;
    if (first >= 0)
        CloseFd(dbt, first);
    Fail(ctx, error);
}

#ifdef __EMSCRIPTEN__
void WakeLocalReaders(wa_dbt& dbt, int descriptor) {
    const auto& descriptors = dbt.bionic->descriptors;
    const auto source = descriptors.find(descriptor);
    if (source == descriptors.end() || !source->second.pipe_id) return;
    constexpr uint32_t input = 0x001; // EPOLLIN.
    for (const auto& [fd, entry] : descriptors) {
        if (!entry.epoll) continue;
        for (const auto& [watched, interest] : entry.epoll->interests) {
            if (!interest.enabled || !(interest.events & input)) continue;
            const auto peer = descriptors.find(watched);
            if (peer != descriptors.end() && peer->second.pipe_id == source->second.pipe_id &&
                peer->second.second_endpoint != source->second.second_endpoint) {
                entry.epoll->local_notification = {watched, interest.revision};
                Wake(dbt, WaitKind::Epoll, entry.epoll->id);
                break;
            }
        }
    }
}
#endif

std::shared_ptr<GuestEvent> EventFor(const wa_dbt& dbt, int descriptor) {
    const auto found = dbt.bionic->descriptors.find(descriptor);
    return found == dbt.bionic->descriptors.end() ? nullptr : found->second.event;
}

std::shared_ptr<GuestEpoll> EpollFor(const wa_dbt& dbt, int descriptor) {
    const auto found = dbt.bionic->descriptors.find(descriptor);
    return found == dbt.bionic->descriptors.end() ? nullptr : found->second.epoll;
}

void RemoveEpollInterests(wa_dbt& dbt, int descriptor) {
    for (const auto& [id, entry] : dbt.bionic->descriptors) {
        if (entry.epoll && entry.epoll->interests.erase(descriptor)) {
            ++entry.epoll->revision;
#ifdef __EMSCRIPTEN__
            if (dbt.bionic->browser_network) Wake(dbt, WaitKind::Epoll, entry.epoll->id);
#endif
        }
    }
}

} // namespace wa::dbt
