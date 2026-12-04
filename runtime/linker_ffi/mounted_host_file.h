#pragma once

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <unistd.h>

namespace wa::dbt {

struct MountedHostFile {
    std::shared_ptr<std::FILE> backing;
    uint64_t size;

    int64_t operator()(void* output, size_t count, uint64_t offset) const {
        if (offset >= size || count == 0) return 0;
        const auto length = std::min<uint64_t>(count, size - offset);
        ssize_t result;
        do {
            result = pread(fileno(backing.get()), output, length, static_cast<off_t>(offset));
        } while (result < 0 && errno == EINTR);
        return result;
    }
};

} // namespace wa::dbt
