#pragma once

#include "fd_table.h"

namespace wa::fd {

struct PosixFd {
    int fd;
    bool owned;
    bool socket;
    const bool publishes_readiness;
    bool force_nonblock;
    std::weak_ptr<Descriptor> descriptor;
    void (*detach)(int, void*) = nullptr;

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
