#pragma once

#include "fd_table.h"

#include <optional>
#include <string>
#include <string_view>
#include <sys/stat.h>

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

// A bounded write-back buffer for one inode. The owner reserves the backing
// storage before enabling writes. Duplicated descriptors share a Cursor, while
// independent opens share only the inode. The JS adapter also takes this lock
// around MEMFS operations that access the raw stream or node.
class MemfsFile {
public:
    struct Cursor {
        int64_t offset = 0;
        int flags = 0;
        bool closed = false;
    };
    struct PendingWrite {
        size_t offset;
        std::span<const uint8_t> bytes;
    };

    static constexpr size_t max_cached_bytes = 2 * 1024 * 1024;

    explicit MemfsFile(const struct stat& info) : info(info) {}
    ~MemfsFile();

    std::optional<int64_t> transfer(Cursor& cursor, void* data, size_t count, bool write, int64_t offset);
    int64_t seek(Cursor& cursor, int64_t offset, int whence);
    int32_t stat(const Cursor& cursor, struct stat& out);
    bool dirty() const { return dirty_.load(std::memory_order_acquire); }

    // The owner holds mutex while publishing or refreshing the backing store.
    std::span<uint8_t> reserve(size_t capacity, bool writable, int64_t start = 0);
    void refresh(int64_t size, mode_t mode, double atime, double mtime, double ctime);
    PendingWrite pending() const;
    void published();

    FutexMutex mutex;
    struct stat info;

private:
    std::unique_ptr<uint8_t[]> bytes_;
    size_t capacity_ = 0;
    int64_t start_ = 0;
    bool writable_ = false;
    size_t dirty_begin_ = 0;
    size_t dirty_end_ = 0;
    std::atomic<bool> dirty_{false};
};

#ifdef __EMSCRIPTEN__
PathAccessCache& posix_access_cache();
std::optional<bool> posix_access_path_alias(const char* path);
std::optional<int64_t> forward_console_write(const DescriptorPtr& descriptor, const void* data, size_t count);
std::optional<int64_t> transfer_memfs(const DescriptorPtr& descriptor, void* data, size_t count,
                                      bool write, int64_t offset);
std::optional<int64_t> seek_memfs(const DescriptorPtr& descriptor, int64_t offset, int whence);
std::optional<int32_t> stat_memfs(const DescriptorPtr& descriptor, struct stat& out);
bool has_memfs_file(const DescriptorPtr& descriptor);
void flush_memfs_file(int raw);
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
    MemfsFile* memfs = nullptr;
    MemfsFile::Cursor cursor;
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
