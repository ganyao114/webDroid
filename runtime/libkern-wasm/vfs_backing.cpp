#include "kernel_internal.h"
#include "linux_errno.h"
#include "platform.h"

#ifdef __EMSCRIPTEN__
extern "C" WA_IMPORT(vfs_read) int64_t host_read(int32_t fd, void* out, size_t count, int64_t offset);
#else
#include <unistd.h>
#endif

int64_t wa::vfs_pread_backing(int32_t fd, void* out, size_t count, int64_t offset) {
#ifdef __EMSCRIPTEN__
    return host_read(fd, out, count, offset);
#else
    const auto result = offset < 0 ? ::read(fd, out, count) : ::pread(fd, out, count, offset);
    return result < 0 ? -linux_errno(errno) : result;
#endif
}
