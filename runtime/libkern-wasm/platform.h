#pragma once

#include "wasmandroid/abi.h"

#ifdef __cplusplus
extern "C" {
#endif

// Select the Linux syscall numbering for the current guest. The default is ARM64.
// A Wasm vproc configures its guest architecture before running any syscalls.
int32_t wa_syscall_set_arch(wa_guest_arch_t arch);

#ifdef __cplusplus
}
#endif

#ifdef __cplusplus
namespace wa {
// The embedding page reader receives a physical backing handle from the host.
int64_t vfs_pread_backing(int32_t fd, void* buffer, size_t count, int64_t offset);
}
#endif
