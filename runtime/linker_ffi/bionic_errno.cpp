#include "linux_errno.h"
#include "bionic_internal.h"

namespace wa::dbt {

int GuestErrno(int error) { return wa::linux_errno(error); }
int HostErrno(int error) { return wa::host_errno(error); }

int64_t NativeFdResult(int64_t result) {
    if (result >= 0) return result;
    errno = HostErrno(-result);
    return -1;
}

void KernelResult(wa_host_call_ctx_t& ctx, int64_t result) {
    if (result < 0) SetErrno(*ctx.dbt, -result);
    ctx.ret0 = result < 0 ? UINT64_MAX : result;
}

uint64_t ErrnoAddress(wa_dbt& dbt) {
    auto& address = CurrentThread(dbt)->errno_address;
    if (!address) {
        address = AllocateGuest(dbt, sizeof(int32_t));
        if (!address)
            throw GuestFault{WA_ERR_NOMEM};
    }
    return address;
}

void SetErrno(wa_dbt& dbt, int error) {
    GuestMemory(dbt.mmu, dbt.arch).Write<int32_t>(ErrnoAddress(dbt), error);
}

void PosixResult(wa_host_call_ctx_t& ctx, int64_t result) {
    if (result == -1)
        SetErrno(*ctx.dbt, GuestErrno(errno));
    ctx.ret0 = result;
}

void Fail(wa_host_call_ctx_t& ctx, int error) {
    SetErrno(*ctx.dbt, GuestErrno(error));
    ctx.ret0 = UINT64_MAX;
}

} // namespace wa::dbt
