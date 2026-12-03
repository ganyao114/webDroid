#pragma once

#include "fd_table.h"

#include <optional>
#include <string>
#include <string_view>

namespace wa::fd {

class PathAccessCache {
public:
    struct Probe {
        uint64_t generation;
        std::optional<int> error;
    };

    Probe lookup(std::string_view path, unsigned mode, uint64_t scope = 0);
    void remember(std::string_view path, unsigned mode, uint64_t generation, int error,
                  uint64_t scope = 0, bool aliased = false);
    void invalidate(std::string_view path = {}, std::string_view destination = {});

private:
    struct Path {
        std::array<std::optional<int>, 8> errors{};
        uint64_t scope = 0;
        bool aliased = false;
    };
    FutexMutex mutex_;
    uint64_t generation_ = 0;
    std::map<std::string, Path, std::less<>> paths_;
};

#ifdef __EMSCRIPTEN__
PathAccessCache& posix_access_cache();
std::optional<bool> posix_access_path_alias(const char* path);
std::optional<int64_t> forward_console_write(const DescriptorPtr& descriptor, const void* data, size_t count);
#endif

struct PosixFd {
    int fd;
    bool owned;
    bool socket;
    const bool publishes_readiness;
    bool force_nonblock;
    std::weak_ptr<Descriptor> descriptor;
    void (*detach)(int, void*) = nullptr;
#ifdef __EMSCRIPTEN__
    int console_device = 0;
#endif

    ~PosixFd();
};

// Takes ownership of an owned raw fd even on failure. A successful adoption
// can return a pin so that the caller can bind an external readiness source.
int32_t adopt_posix(wa_kern_fd_table_t* table, int raw, uint32_t flags, bool owned = true,
                    int32_t replace = -1, bool publishes_readiness = false,
                    DescriptorPtr* installed = nullptr);
std::shared_ptr<wa_kern_fd_table_t> create_posix_table();
PosixFd* posix_fd(const DescriptorPtr& descriptor);

int native_open_flags(uint32_t linux_flags);
uint32_t linux_open_flags(int native_flags);

}  // namespace wa::fd
