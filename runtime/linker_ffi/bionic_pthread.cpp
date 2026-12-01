#include "bionic_internal.h"
#include "guest_callback.h"
#include "softmmu_internal.h"
#include "native_workers.h"

#include <cerrno>
#include <climits>
#include <utility>

#ifdef __EMSCRIPTEN__
// The standalone reactor imports its clock. Emscripten DBT executables can
// use their libc clock directly, including the unshared Node test modules.
extern "C" __attribute__((weak)) int64_t host_clock_ns(int32_t realtime) {
    timespec now{};
    clock_gettime(realtime ? CLOCK_REALTIME : CLOCK_MONOTONIC, &now);
    return int64_t{now.tv_sec} * 1'000'000'000 + now.tv_nsec;
}
#endif

namespace wa::dbt {
namespace {

using namespace std::chrono;
constexpr uint64_t kDefaultStack = 1 << 20;
constexpr uint64_t kMaxOwnedStack = 32 << 20;
constexpr uint32_t kDestroyed = UINT32_MAX;

int Error(int error) {
    return GuestErrno(error);
}

void ErrorResult(wa_host_call_ctx_t& ctx, int error) {
    ctx.ret0 = Error(error);
}

// Kernel status codes use Android's negative errno values.
uint64_t PthreadResult(int32_t status) {
    return static_cast<uint64_t>(-status);
}

int64_t KernTimeout(Deadline deadline) {
    if (deadline == kNoDeadline) return -1;
    const auto now = Clock::now();
    return deadline > now ? duration_cast<nanoseconds>(deadline - now).count() : 0;
}

int32_t DiscardKernWait(wa_kern_wait_t& wait, uint64_t* mutex = nullptr) {
    while (wait._state) {
        const auto status = wa_kern_wait_cancel(&wait);
        if (status == WA_ERR_AGAIN) continue;
        if (status == WA_ERR_BUSY) {
            if (mutex) wa_kern_wait_poll(&wait, mutex, 0);
            return wa_kern_wait_resume(&wait);
        }
        break;
    }
    return WA_ERR_CANCELED;
}

int32_t AwaitKernWait(wa_dbt& dbt, WaitKind kind, uint64_t address, Deadline deadline) {
    auto& thread = *CurrentThread(dbt);
    if (thread.wait.kind != WaitKind::None &&
        (thread.wait.kind != kind || thread.wait.address != address)) return WA_ERR_DEADLK;
    const auto error = Park(dbt, kind, address, deadline);
    const auto status = wa_kern_wait_resume(&thread.kern_wait);
    if (status != WA_ERR_AGAIN) return status;
    // The cooperative scheduler can detect a deadlock without a kernel wake.
    const auto discarded = DiscardKernWait(thread.kern_wait);
    return discarded == WA_ERR_CANCELED && error ? -error : discarded;
}

Deadline TimespecDeadline(int64_t sec, int64_t ns, bool monotonic, bool relative = false) {
    if (ns < 0 || ns >= 1'000'000'000 || (relative && sec < 0))
        throw std::invalid_argument("timespec");
    if (sec < 0) return Deadline::min();
    if (sec > (nanoseconds::max().count() - ns) / 1'000'000'000) return kNoDeadline;
    const auto requested = seconds(sec) + nanoseconds(ns);
    if (monotonic && !relative) return Deadline(duration_cast<Clock::duration>(requested));
    const auto delay = relative ? requested : requested - system_clock::now().time_since_epoch();
    const auto now = Clock::now();
    if (delay <= nanoseconds::zero()) return now;
    return now + std::min(duration_cast<Clock::duration>(delay), kNoDeadline - now);
}

void RefreshKernWaits(wa_dbt& dbt, WaitKind kind, std::optional<uint64_t> address = std::nullopt) {
#ifdef __EMSCRIPTEN__
    if (dbt.native_workers) return;
#endif
    const auto refresh = [&](GuestThread& thread) {
        if (thread.wait.kind == kind && (!address || thread.wait.address == *address))
            RefreshKernWait(dbt, thread, true);
    };
    refresh(dbt.bionic->main);
    for (auto& [id, thread] : dbt.bionic->threads) refresh(thread);
}

void RefreshMutexHandoff(wa_dbt& dbt, uint64_t owner) {
#ifdef __EMSCRIPTEN__
    if (dbt.native_workers) return;
#endif
    if (owner && owner != CurrentThread(dbt)->id) {
        if (auto* thread = FindThread(dbt, owner)) RefreshKernWait(dbt, *thread, true);
    }
}

void SyscallError(wa_host_call_ctx_t& ctx, int32_t status) {
    SetErrno(*ctx.dbt, -status);
    ctx.ret0 = UINT64_MAX;
}

int32_t LoadFutexWord(void* context, uint64_t, uint32_t* value) {
    *value = __atomic_load_n(static_cast<const uint32_t*>(context), __ATOMIC_ACQUIRE);
    return WA_OK;
}

void Reset(GuestMemory mem, uint64_t address, size_t size) {
    const std::array<uint8_t, 64> zeros{};
    mem.Write(address, zeros.data(), size);
}

size_t AttrStack(const GuestMemory& mem) {
    return 2 * mem.width();
}

bool ValidStackSize(const GuestMemory& mem, uint64_t size, bool owned) {
    return size >= (mem.width() == 8 ? 16384 : 8192) && (!owned || size <= kMaxOwnedStack);
}

void GetAttributes(wa_host_call_ctx_t& ctx) {
    std::lock_guard lock(ctx.dbt->scheduler_mutex);
    const auto* thread = FindThread(*ctx.dbt, ctx.args[0]);
    if (!thread || thread->exited)
        return ErrorResult(ctx, ESRCH);
    const GuestMemory mem(ctx);
    const auto address = ctx.args[1];
    Reset(mem, address, mem.width() == 8 ? 56 : 24);
    mem.Write<uint32_t>(address, thread->detached ? 1 : 0);
    mem.WriteWord(address + mem.width(), thread->stack_base);
    mem.WriteWord(address + AttrStack(mem), thread->stack_size);
    mem.WriteWord(address + 3 * mem.width(), thread->owns_stack ? WA_PAGE_SIZE : 0);
    mem.Write<int32_t>(address + 4 * mem.width(), thread->policy);
    mem.Write<int32_t>(address + 4 * mem.width() + sizeof(int32_t), thread->priority);
}

void GetStackBounds(wa_host_call_ctx_t& ctx) {
    const GuestMemory mem(ctx);
    const auto attr = ctx.args[0];
    mem.WriteWord(ctx.args[1], mem.ReadWord(attr + mem.width()));
    mem.WriteWord(ctx.args[2], mem.ReadWord(attr + AttrStack(mem)));
}

void SetStackBounds(wa_host_call_ctx_t& ctx) {
    const GuestMemory mem(ctx);
    const auto attr = ctx.args[0], base = ctx.args[1], size = ctx.args[2];
    if (!base || base % 16 || !ValidStackSize(mem, size, false) ||
        CheckMappedAccess(ctx.dbt, base, size, WA_PROT_READ | WA_PROT_WRITE) != WA_OK)
        return ErrorResult(ctx, EINVAL);
    mem.WriteWord(attr + mem.width(), base);
    mem.WriteWord(attr + AttrStack(mem), size);
}

void GetThreadId(wa_host_call_ctx_t& ctx) {
    std::lock_guard lock(ctx.dbt->scheduler_mutex);
    const auto* thread = FindThread(*ctx.dbt, ctx.args[0]);
    if (!thread || thread->exited)
        return Fail(ctx, ESRCH);
    ctx.ret0 = thread->id;
}

void ThreadCpuClock(wa_host_call_ctx_t& ctx) {
    std::lock_guard lock(ctx.dbt->scheduler_mutex);
    const auto* thread = FindThread(*ctx.dbt, ctx.args[0]);
    if (!thread || thread->exited) return ErrorResult(ctx, ESRCH);
    // Guest pthreads share a host thread. Its CPU clock is available to the current caller.
    if (thread != CurrentThread(*ctx.dbt)) return ErrorResult(ctx, ENOTSUP);
    GuestMemory(ctx).Write<int32_t>(ctx.args[1], 3); // Bionic CLOCK_THREAD_CPUTIME_ID.
}

enum class Attr { Init, Destroy, SetDetach, GetDetach, SetStack, GetStack, GetPolicy, GetPriority };
template <Attr op> void Attributes(wa_host_call_ctx_t& ctx) {
    const GuestMemory mem(ctx);
    const auto address = ctx.args[0], value = ctx.args[1];
    if constexpr (op == Attr::Init || op == Attr::Destroy) {
        Reset(mem, address, mem.width() == 8 ? 56 : 24);
        if constexpr (op == Attr::Init) {
            mem.WriteWord(address + AttrStack(mem), kDefaultStack);
            mem.WriteWord(address + AttrStack(mem) + mem.width(), WA_PAGE_SIZE);
        }
    } else if constexpr (op == Attr::SetDetach) {
        if (value > 1)
            return ErrorResult(ctx, EINVAL);
        auto flags = mem.Read<uint32_t>(address);
        mem.Write<uint32_t>(address, (flags & ~1u) | value);
    } else if constexpr (op == Attr::GetDetach) {
        mem.Write<int32_t>(value, mem.Read<uint32_t>(address) & 1);
    } else if constexpr (op == Attr::SetStack) {
        const bool owned = !mem.ReadWord(address + mem.width());
        if (!ValidStackSize(mem, value, owned))
            return ErrorResult(ctx, EINVAL);
        mem.WriteWord(address + AttrStack(mem), value);
    } else if constexpr (op == Attr::GetStack) {
        mem.WriteWord(value, mem.ReadWord(address + AttrStack(mem)));
    } else {
        const auto field = address + 4 * mem.width() + (op == Attr::GetPriority ? sizeof(int32_t) : 0);
        mem.Write<int32_t>(value, mem.Read<int32_t>(field));
    }
}

void Create(wa_host_call_ctx_t& ctx) {
    auto& dbt = *ctx.dbt;
    auto& state = *dbt.bionic;
    const GuestMemory mem(ctx);
    const auto attr = ctx.args[1];
    const auto stack = attr ? mem.ReadWord(attr + AttrStack(mem)) : kDefaultStack;
    const auto stack_base = attr ? mem.ReadWord(attr + mem.width()) : 0;
    const bool detached = attr && (mem.Read<uint32_t>(attr) & 1);
    if (!ctx.args[0] || !ValidStackSize(mem, stack, !stack_base) ||
        (stack_base && (stack_base % 16 ||
            CheckMappedAccess(&dbt, stack_base, stack, WA_PROT_READ | WA_PROT_WRITE) != WA_OK)) ||
        !IsExecutable(dbt, ctx.args[2]))
        return ErrorResult(ctx, EINVAL);
    uint64_t id;
    {
        std::lock_guard lock(dbt.scheduler_mutex);
        if (state.next_thread > UINT32_MAX) return ErrorResult(ctx, EAGAIN);
        id = state.next_thread++;
    }
    std::map<uint64_t, GuestThread> pending;
    auto& worker = pending.try_emplace(id).first->second;
    worker.id = id;
    worker.owns_stack = !stack_base;
    worker.stack_base = stack_base;
    worker.stack_size = stack_base ? stack : AlignUp(stack, WA_PAGE_SIZE);
    worker.detached = detached;
    worker.signal_mask.store(CurrentThread(dbt)->signal_mask.load());
    bool started = false;
    try {
        started = StartThread(dbt, worker, ctx.args[2], ctx.args[3]) == WA_OK;
        if (started)
            mem.WriteWord(ctx.args[0], id);
    } catch (const GuestFault& fault) {
        ReleaseThread(dbt, worker);
        if (fault.status == WA_ERR_NOMEM)
            return ErrorResult(ctx, EAGAIN);
        throw;
    } catch (...) {
        ReleaseThread(dbt, worker);
        throw;
    }
    if (started) {
        PublishThread(dbt, pending.extract(id));
#ifdef __EMSCRIPTEN__
        if (dbt.native_workers) return;
#endif
        Yield(dbt);
    } else {
        ReleaseThread(dbt, worker);
        ErrorResult(ctx, EAGAIN);
    }
}

void Join(wa_host_call_ctx_t& ctx) {
    auto& dbt = *ctx.dbt;
    const auto id = ctx.args[0];
    auto& caller = *CurrentThread(dbt);
    if (id == caller.id) return ErrorResult(ctx, EDEADLK);
    for (;;) {
        {
            std::lock_guard lock(dbt.scheduler_mutex);
            auto* worker = FindThread(dbt, id);
            if (!worker) return ErrorResult(ctx, ESRCH);
            if (worker->detached || (worker->joiner && worker->joiner != caller.id))
                return ErrorResult(ctx, EINVAL);
            if (worker->exited) {
                caller.wait = {};
#ifdef __EMSCRIPTEN__
                caller.wake_kind = WaitKind::None;
#endif
                if (ctx.args[1]) GuestMemory(ctx).WriteWord(ctx.args[1], worker->result);
                const auto status = worker->status;
                dbt.bionic->threads.erase(id);
                CheckGuest(status);
                return;
            }
            worker->joiner = caller.id;
#ifdef __EMSCRIPTEN__
            if (dbt.native_workers && caller.wait.kind == WaitKind::None) {
                caller.wait = {WaitKind::Join, id};
                dbt.native_workers->Arm(caller);
            }
#endif
        }
        if (const auto error = Park(dbt, WaitKind::Join, id)) {
            std::lock_guard lock(dbt.scheduler_mutex);
            if (auto* worker = FindThread(dbt, id)) worker->joiner = 0;
            ctx.ret0 = error;
            return;
        }
    }
}

void Detach(wa_host_call_ctx_t& ctx) {
    auto& dbt = *ctx.dbt;
    std::lock_guard lock(dbt.scheduler_mutex);
    const auto id = ctx.args[0];
    auto* thread = FindThread(dbt, id);
    if (!thread) return ErrorResult(ctx, ESRCH);
    if (thread->detached || thread->joiner) return ErrorResult(ctx, EINVAL);
    thread->detached = true;
    if (thread->exited) dbt.bionic->threads.erase(id);
}

void Self(wa_host_call_ctx_t& ctx) {
    ctx.ret0 = CurrentThread(*ctx.dbt)->id;
}
void Equal(wa_host_call_ctx_t& ctx) {
    ctx.ret0 = ctx.args[0] == ctx.args[1];
}
void Exit(wa_host_call_ctx_t& ctx) {
    CurrentThread(*ctx.dbt)->result = ctx.args[0];
    throw GuestFault{kThreadExited};
}

enum class Mutex { Init, Destroy, Lock, Timed, Try, Unlock };

uint32_t MutexType(uint32_t flags) {
    return (flags >> 14) & 3;
}

int32_t TryMutex(wa_dbt& dbt, uint64_t key, uint32_t type) {
    // The Bionic mutex word reserves 11 bits for recursive acquisitions.
    constexpr uint32_t depth_limit = 0x800;
    uint32_t depth = 0;
    const auto status = wa_kern_mutex_trylock_depth(key, CurrentThread(dbt)->id, type, depth_limit, &depth);
    if (status == WA_OK && depth == 1) ++CurrentThread(dbt)->owned_mutexes;
    if (status == WA_ERR_AGAIN) return WA_ERR_BUSY;
    return status == WA_ERR_OVERFLOW ? WA_ERR_AGAIN : status;
}

int32_t LockMutex(wa_dbt& dbt, GuestMemory mem, uint64_t address, uint64_t timeout, bool try_only) {
    auto& thread = *CurrentThread(dbt);
    if (thread.kern_wait._state) {
        const auto status = AwaitKernWait(dbt, WaitKind::Mutex, address, thread.wait.deadline);
        if (status == WA_OK) ++thread.owned_mutexes;
        return status;
    }
    const auto flags = mem.Read<uint32_t>(address);
    if (flags == kDestroyed) return WA_ERR_INVALID;
    const auto key = SyncKey(dbt, address);
    const auto type = MutexType(flags);
    const auto immediate = TryMutex(dbt, key, type);
    if (immediate != WA_ERR_BUSY || try_only) return immediate;
    if (wa_kern_mutex_owner(key) == thread.id) return WA_ERR_DEADLK;
    auto deadline = kNoDeadline;
    if (timeout) {
        try {
            deadline = GuestDeadline(mem, timeout, false);
        } catch (const std::invalid_argument&) {
            return WA_ERR_INVALID;
        }
    }
    auto result = wa_kern_mutex_lock(key, thread.id, type, KernTimeout(deadline), &thread.kern_wait);
    if (thread.kern_wait._state) result = AwaitKernWait(dbt, WaitKind::Mutex, address, deadline);
    if (result == WA_OK) ++thread.owned_mutexes;
    return result;
}

int32_t UnlockMutex(wa_dbt& dbt, uint64_t address) {
    const auto self = CurrentThread(dbt)->id;
    uint64_t next_owner = 0;
    const auto status = wa_kern_mutex_unlock_owner(SyncKey(dbt, address), self, &next_owner);
    if (status != WA_OK) return status;
    if (next_owner != self) {
        --CurrentThread(dbt)->owned_mutexes;
        RefreshMutexHandoff(dbt, next_owner);
    }
    return WA_OK;
}

#ifdef __EMSCRIPTEN__
template <bool TryOnly> bool FastLockMutex(FastHostCall& call) {
    uint32_t flags;
    if (!call.ReadU32(call.args[0], flags)) return false;
    const auto status = flags == kDestroyed ? WA_ERR_INVALID :
        TryMutex(call.dbt, SyncKey(call.dbt, call.args[0]), MutexType(flags));
    if (status == WA_ERR_BUSY && !TryOnly) return false;
    call.result = PthreadResult(status);
    return true;
}

bool FastUnlockMutex(FastHostCall& call) {
    const auto status = UnlockMutex(call.dbt, call.args[0]);
    if (status == WA_ERR_AGAIN || status == WA_ERR_INVALID) return false;
    call.result = PthreadResult(status);
    return true;
}

bool FastSelf(FastHostCall& call) {
    call.result = CurrentThread(call.dbt)->id;
    return true;
}
#endif

template <Mutex op> void MutexCall(wa_host_call_ctx_t& ctx) {
    auto& dbt = *ctx.dbt;
    const GuestMemory mem(ctx);
    const auto address = ctx.args[0], key = SyncKey(dbt, address);
    if constexpr (op == Mutex::Lock || op == Mutex::Timed || op == Mutex::Try) {
        ctx.ret0 = PthreadResult(LockMutex(dbt, mem, address, op == Mutex::Timed ? ctx.args[1] : 0,
                                           op == Mutex::Try));
    } else if constexpr (op == Mutex::Unlock) {
        auto status = UnlockMutex(dbt, address);
        if (status == WA_ERR_INVALID && mem.Read<uint32_t>(address) != kDestroyed) status = WA_ERR_PERM;
        ctx.ret0 = PthreadResult(status);
    } else {
        if constexpr (op == Mutex::Destroy) {
            if (mem.Read<uint32_t>(address) == kDestroyed) return ErrorResult(ctx, EINVAL);
        }
        const auto status = wa_kern_mutex_destroy(key);
        if (status != WA_OK) {
            ctx.ret0 = PthreadResult(status);
            return;
        }
        if constexpr (op == Mutex::Init) {
            const auto attr = ctx.args[1] ? mem.Read<uint32_t>(ctx.args[1]) : 0;
            Reset(mem, address, mem.width() == 8 ? 40 : 4);
            mem.Write<uint32_t>(address, (attr & 3) << 14);
        } else if (!dbt.bionic->finalizing_process) {
            // Other DSOs can still use static mutexes during process finalization.
            mem.Write<uint32_t>(address, kDestroyed);
        }
    }
}

enum class SmallAttr { Init, Destroy, SetType, SetClock };
template <SmallAttr op> void SmallAttributes(wa_host_call_ctx_t& ctx) {
    const GuestMemory mem(ctx);
    const auto address = ctx.args[0];
    if constexpr (op == SmallAttr::Init || op == SmallAttr::Destroy)
        mem.Write<uint32_t>(address, op == SmallAttr::Init ? 0 : kDestroyed);
    else {
        const auto value = ctx.args[1];
        if (value > (op == SmallAttr::SetType ? 2 : 1))
            return ErrorResult(ctx, EINVAL);
        mem.Write<uint32_t>(address, op == SmallAttr::SetClock ? value << 1 : value);
    }
}

enum class Cond { Init, Destroy, Wait, Timed, Signal, Broadcast };
template <Cond op> void Condition(wa_host_call_ctx_t& ctx) {
    auto& dbt = *ctx.dbt;
    auto& thread = *CurrentThread(dbt);
    const GuestMemory mem(ctx);
    const auto address = ctx.args[0], key = SyncKey(dbt, address);
    if constexpr (op == Cond::Init) {
        const auto status = wa_kern_cond_destroy(key);
        if (status != WA_OK) {
            ctx.ret0 = PthreadResult(status);
            return;
        }
        const auto flags = ctx.args[1] ? mem.Read<uint32_t>(ctx.args[1]) : 0;
        Reset(mem, address, mem.width() == 8 ? 48 : 4);
        mem.Write<uint32_t>(address, flags);
    } else {
        if constexpr (op == Cond::Wait || op == Cond::Timed) {
            if (thread.kern_wait._state) {
                const auto status = AwaitKernWait(dbt, WaitKind::Cond, address, thread.wait.deadline);
                if (status == WA_OK || status == WA_ERR_TIMEDOUT) ++thread.owned_mutexes;
                ctx.ret0 = PthreadResult(status);
                return;
            }
        }
        const auto flags = mem.Read<uint32_t>(address);
        if (flags == kDestroyed) return ErrorResult(ctx, EINVAL);
        if constexpr (op == Cond::Destroy) {
            const auto status = wa_kern_cond_destroy(key);
            if (status == WA_OK) mem.Write<uint32_t>(address, kDestroyed);
            ctx.ret0 = PthreadResult(status);
        } else if constexpr (op == Cond::Signal || op == Cond::Broadcast) {
            const auto status = op == Cond::Signal ? wa_kern_cond_signal(key) : wa_kern_cond_broadcast(key);
            if (status > 0) RefreshKernWaits(dbt, WaitKind::Cond, address);
            if (status < 0) ctx.ret0 = PthreadResult(status);
        } else {
            auto deadline = kNoDeadline;
            if constexpr (op == Cond::Timed) {
                try {
                    deadline = GuestDeadline(mem, ctx.args[2], flags & 2);
                } catch (const std::invalid_argument&) {
                    return ErrorResult(ctx, EINVAL);
                }
            }
            const auto mutex = SyncKey(dbt, ctx.args[1]);
            auto status = wa_kern_cond_wait(key, mutex, thread.id, KernTimeout(deadline), &thread.kern_wait);
            if (thread.kern_wait._state) {
                --thread.owned_mutexes;
                RefreshMutexHandoff(dbt, wa_kern_mutex_owner(mutex));
                status = AwaitKernWait(dbt, WaitKind::Cond, address, deadline);
                if (status == WA_OK || status == WA_ERR_TIMEDOUT) ++thread.owned_mutexes;
            }
            ctx.ret0 = PthreadResult(status);
        }
    }
}

enum class Rw { Init, Destroy, Read, TryRead, TimedRead, Write, TryWrite, TimedWrite, Unlock };
template <Rw op> void ReadWriteLock(wa_host_call_ctx_t& ctx) {
    auto& dbt = *ctx.dbt;
    auto& thread = *CurrentThread(dbt);
    const GuestMemory mem(ctx);
    const auto address = ctx.args[0], key = SyncKey(dbt, address);
    if constexpr (op == Rw::Init) {
        const auto status = wa_kern_rwlock_destroy(key);
        if (status == WA_OK) Reset(mem, address, mem.width() == 8 ? 56 : 40);
        ctx.ret0 = PthreadResult(status);
    } else {
        if (thread.kern_wait._state && thread.wait.kind == WaitKind::Rwlock) {
            ctx.ret0 = PthreadResult(AwaitKernWait(dbt, WaitKind::Rwlock, address, thread.wait.deadline));
            return;
        }
        if (mem.Read<uint32_t>(address) == kDestroyed) return ErrorResult(ctx, EINVAL);
        if constexpr (op == Rw::Destroy) {
            const auto status = wa_kern_rwlock_destroy(key);
            if (status == WA_OK) mem.Write<uint32_t>(address, kDestroyed);
            ctx.ret0 = PthreadResult(status);
        } else if constexpr (op == Rw::Unlock) {
            auto status = wa_kern_rwlock_unlock(key, thread.id);
            if (status == WA_OK) RefreshKernWaits(dbt, WaitKind::Rwlock, address);
            if (status == WA_ERR_INVALID) status = WA_ERR_PERM;
            ctx.ret0 = PthreadResult(status);
        } else {
            constexpr bool write = op == Rw::Write || op == Rw::TryWrite || op == Rw::TimedWrite;
            if constexpr (op == Rw::TryRead || op == Rw::TryWrite) {
                const auto status = write ? wa_kern_rwlock_trywrlock(key, thread.id) :
                                            wa_kern_rwlock_tryrdlock_owned(key, thread.id);
                ctx.ret0 = PthreadResult(status == WA_ERR_AGAIN ? WA_ERR_BUSY : status);
            } else {
                auto deadline = kNoDeadline;
                if constexpr (op == Rw::TimedRead || op == Rw::TimedWrite) {
                    const auto status = write ? wa_kern_rwlock_trywrlock(key, thread.id) :
                                                wa_kern_rwlock_tryrdlock_owned(key, thread.id);
                    if (status == WA_OK) return;
                    if (status != WA_ERR_AGAIN) {
                        ctx.ret0 = PthreadResult(status);
                        return;
                    }
                    try {
                        deadline = GuestDeadline(mem, ctx.args[1], false);
                    } catch (const std::invalid_argument&) {
                        return ErrorResult(ctx, EINVAL);
                    }
                }
                auto status = write ? wa_kern_rwlock_wrlock(key, thread.id, KernTimeout(deadline), &thread.kern_wait)
                                    : wa_kern_rwlock_rdlock_owned(key, thread.id, KernTimeout(deadline), &thread.kern_wait);
                if (thread.kern_wait._state) status = AwaitKernWait(dbt, WaitKind::Rwlock, address, deadline);
                ctx.ret0 = PthreadResult(status);
            }
        }
    }
}

GuestCallback InitializeOnce(wa_host_call_ctx_t ctx) {
    auto& dbt = *ctx.dbt;
    auto& thread = *CurrentThread(dbt);
    const GuestMemory mem(ctx);
    const auto address = ctx.args[0];
    for (;;) {
        {
            std::lock_guard lock(dbt.runtime_meta_mutex);
            const auto flags = mem.Read<uint32_t>(address);
            if (flags == 2) {
                thread.wait = {};
                co_return 0;
            }
            if (!flags) {
                dbt.bionic->once_owners[address] = thread.id;
                mem.Write<uint32_t>(address, 1);
                thread.wait = {};
                break;
            }
            const auto owner = dbt.bionic->once_owners.find(address);
            if (owner == dbt.bionic->once_owners.end() || owner->second == thread.id)
                co_return Error(EDEADLK);
            ArmWait(dbt, WaitKind::Once, address);
        }
        if (const auto error = Park(dbt, WaitKind::Once, address)) co_return error;
    }
    int32_t status = WA_OK;
    try {
        co_await GuestCallback::Call{ctx.args[1]};
    } catch (const GuestFault& fault) {
        status = fault.status;
    }
    {
        std::lock_guard lock(dbt.runtime_meta_mutex);
        mem.Write<uint32_t>(address, status == WA_OK ? 2 : 0);
        dbt.bionic->once_owners.erase(address);
        Wake(dbt, WaitKind::Once, address);
    }
    CheckGuest(status);
    co_return 0;
}

void Once(wa_host_call_ctx_t& ctx) {
    InvokeGuestCallback(ctx, InitializeOnce);
}

void KeyCreate(wa_host_call_ctx_t& ctx) {
    auto& dbt = *ctx.dbt;
    uint32_t key;
    {
        std::lock_guard lock(dbt.bionic->keys_mutex);
        if (!dbt.bionic->next_key) return ErrorResult(ctx, EAGAIN);
        key = dbt.bionic->next_key++;
        dbt.bionic->keys.emplace(key, ctx.args[1]);
    }
    try {
        GuestMemory(ctx).Write<uint32_t>(ctx.args[0], key);
    } catch (...) {
        std::lock_guard lock(dbt.bionic->keys_mutex);
        dbt.bionic->keys.erase(key);
        throw;
    }
}

uint64_t GetSpecific(const wa_dbt& dbt, uint32_t key) {
    std::lock_guard lock(dbt.bionic->keys_mutex);
    if (!dbt.bionic->keys.contains(key)) return 0;
    const auto& values = CurrentThread(dbt)->tls_keys;
    const auto it = values.find(key);
    return it == values.end() ? 0 : it->second;
}

void GetSpecificCall(wa_host_call_ctx_t& ctx) {
    ctx.ret0 = GetSpecific(*ctx.dbt, static_cast<uint32_t>(ctx.args[0]));
}

#ifdef __EMSCRIPTEN__
bool FastGetSpecific(FastHostCall& call) {
    call.result = GetSpecific(call.dbt, static_cast<uint32_t>(call.args[0]));
    return true;
}
#endif

enum class Key { Set, Delete };
template <Key op> void KeyAccess(wa_host_call_ctx_t& ctx) {
    auto& state = *ctx.dbt->bionic;
    std::lock_guard lock(state.keys_mutex);
    const auto key = static_cast<uint32_t>(ctx.args[0]);
    if (!state.keys.contains(key)) return ErrorResult(ctx, EINVAL);
    if constexpr (op == Key::Set) {
        auto& values = CurrentThread(*ctx.dbt)->tls_keys;
        if (ctx.args[1]) values[key] = ctx.args[1];
        else values.erase(key);
    } else {
        state.keys.erase(key);
    }
}

void AtThreadExit(wa_host_call_ctx_t& ctx) {
    CurrentThread(*ctx.dbt)->thread_exit_handlers.push_back({ctx.args[0], ctx.args[1], ctx.args[2]});
}

template <bool Push> void Cleanup(wa_host_call_ctx_t& ctx) {
    auto& handlers = CurrentThread(*ctx.dbt)->cleanup_handlers;
    if constexpr (Push) {
        handlers.push_back({ctx.args[0], {ctx.args[1], ctx.args[2], 0}});
    } else if (!handlers.empty() && handlers.back().first == ctx.args[0]) {
        const auto handler = handlers.back().second;
        handlers.pop_back();
        if (ctx.args[1]) {
            uint64_t unused;
            CheckGuest(wa_dbt_call(ctx.dbt, handler.function, &handler.argument, 1, &unused));
        }
    }
}

enum class Sem { Init, Destroy, Wait, Try, Timed, Post, Get };
template <Sem op> void Semaphore(wa_host_call_ctx_t& ctx) {
    auto& dbt = *ctx.dbt;
    auto& thread = *CurrentThread(dbt);
    const auto address = ctx.args[0], key = SyncKey(dbt, address);
    const GuestMemory mem(ctx);
    int32_t status;
    if constexpr (op == Sem::Init) {
        if (ctx.args[1]) return Fail(ctx, ENOTSUP);
        if (ctx.args[2] > INT_MAX) return Fail(ctx, EINVAL);
        status = wa_kern_sem_init_limit(key, ctx.args[2], INT_MAX);
        if (status == WA_OK) {
            try {
                Reset(mem, address, mem.width() == 8 ? 16 : 4);
            } catch (...) {
                wa_kern_sem_destroy(key);
                throw;
            }
        }
    } else if constexpr (op == Sem::Destroy) {
        status = wa_kern_sem_destroy(key);
    } else if constexpr (op == Sem::Post) {
        status = wa_kern_sem_post(key);
        if (status == WA_OK) RefreshKernWaits(dbt, WaitKind::Sem, address);
    } else if constexpr (op == Sem::Get) {
        uint32_t value = 0;
        status = wa_kern_sem_getvalue(key, &value);
        if (status == WA_OK) mem.Write<int32_t>(ctx.args[1], value);
    } else if constexpr (op == Sem::Try) {
        status = wa_kern_sem_trywait(key);
    } else if (thread.kern_wait._state) {
        status = AwaitKernWait(dbt, WaitKind::Sem, address, thread.wait.deadline);
    } else {
        auto deadline = kNoDeadline;
        if constexpr (op == Sem::Timed) {
            status = wa_kern_sem_trywait(key);
            if (status != WA_ERR_AGAIN) {
                if (status != WA_OK) SyscallError(ctx, status);
                return;
            }
            try {
                deadline = GuestDeadline(mem, ctx.args[1], false);
            } catch (const std::invalid_argument&) {
                return Fail(ctx, EINVAL);
            }
        }
        status = wa_kern_sem_wait(key, KernTimeout(deadline), &thread.kern_wait);
        if (thread.kern_wait._state) status = AwaitKernWait(dbt, WaitKind::Sem, address, deadline);
    }
    if (status != WA_OK) SyscallError(ctx, status);
}

enum class Sleep { Nano, Micro, Seconds };
template <Sleep op> void SleepFor(wa_host_call_ctx_t& ctx) {
    nanoseconds duration;
    if constexpr (op == Sleep::Nano) {
        const GuestMemory mem(ctx);
        const auto sec = SignedWord(mem, mem.ReadWord(ctx.args[0]));
        const auto ns = SignedWord(mem, mem.ReadWord(ctx.args[0] + mem.width()));
        if (sec < 0 || ns < 0 || ns >= 1'000'000'000)
            return Fail(ctx, EINVAL);
        duration = seconds(std::min<int64_t>(sec, 1'000'000'000)) + nanoseconds(ns);
    } else if constexpr (op == Sleep::Micro) {
        duration = microseconds(static_cast<uint32_t>(ctx.args[0]));
    } else {
        duration = seconds(static_cast<uint32_t>(ctx.args[0]));
    }
    if (duration.count())
        Park(*ctx.dbt, WaitKind::Sleep, 0, Clock::now() + duration);
}

void ClockSleep(wa_host_call_ctx_t& ctx) {
    const auto clock = ctx.args[0], flags = ctx.args[1];
    if ((clock != 0 && clock != 1 && clock != 7) || flags > 1)
        return ErrorResult(ctx, EINVAL);
    if (!ctx.args[2]) return ErrorResult(ctx, EFAULT);
    const GuestMemory mem(ctx);
    const auto sec = SignedWord(mem, mem.ReadWord(ctx.args[2]));
    const auto ns = SignedWord(mem, mem.ReadWord(ctx.args[2] + mem.width()));
    if (sec < 0 || ns < 0 || ns >= 1'000'000'000) return ErrorResult(ctx, EINVAL);

    const auto now = Clock::now();
    auto& dbt = *ctx.dbt;
    const auto& wait = CurrentThread(dbt)->wait;
    const auto duration = seconds(std::min<int64_t>(sec, 8'000'000'000)) + nanoseconds(ns);
    auto deadline = wait.deadline;
    if (wait.kind == WaitKind::None) {
        deadline = flags ? GuestDeadline(mem, ctx.args[2], clock != 0)
                         : now + std::min(duration_cast<Clock::duration>(duration), kNoDeadline - now);
    }
    if (deadline <= now && wait.kind == WaitKind::None) return;
    const auto error = Park(dbt, WaitKind::Sleep, 0, deadline);
    if (error == GuestErrno(ETIMEDOUT)) return;
    if (error == GuestErrno(EINTR) && !flags && ctx.args[3]) {
        const auto remaining = std::max(Clock::duration::zero(), deadline - Clock::now());
        const auto whole = duration_cast<seconds>(remaining);
        mem.WriteWord(ctx.args[3], whole.count());
        mem.WriteWord(ctx.args[3] + mem.width(), duration_cast<nanoseconds>(remaining - whole).count());
    }
    ctx.ret0 = error;
}

void SchedYield(wa_host_call_ctx_t& ctx) {
    Yield(*ctx.dbt);
}

enum class Barrier { Init, Destroy, Wait };
template <Barrier op> void ThreadBarrier(wa_host_call_ctx_t& ctx) {
    auto& dbt = *ctx.dbt;
    auto& thread = *CurrentThread(dbt);
    const auto address = ctx.args[0], key = SyncKey(dbt, address);
    int32_t status;
    if constexpr (op == Barrier::Init) {
        if (!address || !ctx.args[2] || ctx.args[2] > UINT32_MAX) return ErrorResult(ctx, EINVAL);
        if (ctx.args[1] && GuestMemory(ctx).Read<uint32_t>(ctx.args[1])) return ErrorResult(ctx, ENOTSUP);
        status = wa_kern_barrier_init(key, static_cast<uint32_t>(ctx.args[2]));
    } else if constexpr (op == Barrier::Destroy) {
        status = wa_kern_barrier_destroy(key);
    } else {
        if (!thread.kern_wait._state) {
            status = wa_kern_barrier_wait(key, &thread.kern_wait);
            if (status == WA_KERN_BARRIER_SERIAL_THREAD)
                RefreshKernWaits(dbt, WaitKind::Barrier, address);
        }
        if (thread.kern_wait._state) status = AwaitKernWait(dbt, WaitKind::Barrier, address, kNoDeadline);
    }
    ctx.ret0 = PthreadResult(status); // A serial Bionic barrier return is -1.
}

void GetScheduler(wa_host_call_ctx_t& ctx) {
    std::lock_guard lock(ctx.dbt->scheduler_mutex);
    auto& dbt = *ctx.dbt;
    const auto* thread = ctx.args[0] ? FindThread(dbt, ctx.args[0]) : CurrentThread(dbt);
    if (!thread || thread->exited) return Fail(ctx, ESRCH);
    ctx.ret0 = thread->policy;
}

template <bool Set> void Sched(wa_host_call_ctx_t& ctx) {
    std::lock_guard lock(ctx.dbt->scheduler_mutex);
    auto* thread = FindThread(*ctx.dbt, ctx.args[0]);
    if (!thread)
        return ErrorResult(ctx, ESRCH);
    const GuestMemory mem(ctx);
    if constexpr (Set) {
        if (ctx.args[1] > 2)
            return ErrorResult(ctx, EINVAL);
        const auto priority = mem.Read<int32_t>(ctx.args[2]);
        if (priority < (ctx.args[1] ? 1 : 0) || priority > (ctx.args[1] ? 99 : 0))
            return ErrorResult(ctx, EINVAL);
        thread->policy = ctx.args[1];
        thread->priority = priority;
    } else {
        mem.Write<int32_t>(ctx.args[1], thread->policy);
        mem.Write<int32_t>(ctx.args[2], thread->priority);
    }
}

void Name(wa_host_call_ctx_t& ctx) {
    std::lock_guard lock(ctx.dbt->scheduler_mutex);
    auto* thread = FindThread(*ctx.dbt, ctx.args[0]);
    if (!thread)
        return ErrorResult(ctx, ESRCH);
    const auto name = GuestMemory(ctx).String(ctx.args[1], 16, true);
    if (name.size() > 15)
        ErrorResult(ctx, ERANGE);
    else
        thread->name = name;
}

} // namespace

GuestThread::~GuestThread() { DiscardKernWait(kern_wait); }

void ResetKernWait(wa_dbt& dbt, GuestThread& thread) {
    if (!thread.kern_wait._state) return;
    uint64_t mutex = 0;
    const auto status = DiscardKernWait(thread.kern_wait, &mutex);
    if (status == WA_OK || (status == WA_ERR_TIMEDOUT && mutex)) {
        const auto key = SyncKey(dbt, thread.wait.address);
        if (thread.wait.kind == WaitKind::Mutex || mutex) {
            const auto lock = mutex ? mutex : key;
            uint64_t owner;
            do {
                if (wa_kern_mutex_unlock_owner(lock, thread.id, &owner) != WA_OK) break;
                if (owner != thread.id) RefreshMutexHandoff(dbt, owner);
            } while (owner == thread.id);
        } else if (thread.wait.kind == WaitKind::Rwlock) {
            wa_kern_rwlock_unlock(key, thread.id);
            RefreshKernWaits(dbt, WaitKind::Rwlock, thread.wait.address);
        } else if (thread.wait.kind == WaitKind::Sem) {
            wa_kern_sem_post(key);
            RefreshKernWaits(dbt, WaitKind::Sem, thread.wait.address);
        }
    }
    thread.wait = {};
}

void FutexSyscall(wa_host_call_ctx_t& ctx, bool time64) {
    auto& dbt = *ctx.dbt;
    auto& thread = *CurrentThread(dbt);
    const GuestMemory mem(ctx);
    const auto address = ctx.args[1], key = SyncKey(dbt, address);
    const auto command = ctx.args[2] & 127;
    if (address & 3) return Fail(ctx, EINVAL);
    if (address >= softmmu::AddressLimit(dbt.arch)) return Fail(ctx, EFAULT);
    if (command == 1) { // FUTEX_WAKE
        const auto count = static_cast<int32_t>(ctx.args[3]);
        if (count < 0) return Fail(ctx, EINVAL);
        const auto status = wa_kern_futex_wake(key, count);
        if (status < 0) return SyscallError(ctx, status);
        if (status) RefreshKernWaits(dbt, WaitKind::Futex);
        ctx.ret0 = status;
        return;
    }
    if (command != 0 && command != 3 && command != 4 && command != 9 && command != 10)
        return Fail(ctx, ENOSYS);

    if (thread.kern_wait._state && (command == 0 || command == 9)) {
        const auto status = AwaitKernWait(dbt, WaitKind::Futex, address, thread.wait.deadline);
        if (status < 0) SyscallError(ctx, status);
        return;
    }

    CallReader args(ctx);
    for (int i = 0; i < 4; ++i) args.Next();
    const auto arg4 = args.Next();
    uint64_t target = 0;
    uint32_t arg6 = 0;
    if (command != 0) target = args.Next();
    if (command == 4 || command == 9 || command == 10) arg6 = args.Next();

    const auto bitset = command == 9 || command == 10 ? arg6 : UINT32_MAX;
    if (!bitset) return Fail(ctx, EINVAL);
    const auto pin_word = [&](softmmu::CpuAccess& cpu, const uint32_t*& word) {
        const auto status = CheckMappedAccess(&dbt, address, sizeof(uint32_t), WA_PROT_READ);
        return status == WA_OK ? cpu.FutexWord(address, word).status : status;
    };

    int32_t status;
    if (command == 0 || command == 9) { // FUTEX_WAIT, FUTEX_WAIT_BITSET
        auto deadline = kNoDeadline;
        if (arg4) {
            const auto sec = time64 ? mem.Read<int64_t>(arg4) : SignedWord(mem, mem.ReadWord(arg4));
            const auto ns = time64 ? mem.Read<int64_t>(arg4 + 8) : SignedWord(mem, mem.ReadWord(arg4 + mem.width()));
            if (sec < 0) return Fail(ctx, EINVAL);
            try {
                deadline = TimespecDeadline(sec, ns, !(ctx.args[2] & 256), command == 0);
            } catch (const std::invalid_argument&) {
                return Fail(ctx, EINVAL);
            }
        }
        {
            softmmu::CpuAccess cpu(ctx.mmu);
            const uint32_t* word;
            status = pin_word(cpu, word);
            if (status == WA_OK) {
                status = wa_kern_futex_wait_bitset(key, ctx.args[3], bitset, LoadFutexWord,
                                                  const_cast<uint32_t*>(word), KernTimeout(deadline),
                                                  &thread.kern_wait);
            }
        }
        if (thread.kern_wait._state) status = AwaitKernWait(dbt, WaitKind::Futex, address, deadline);
    } else {
        const auto count = static_cast<int32_t>(ctx.args[3]);
        if (count < 0) return Fail(ctx, EINVAL);
        if (command == 10) { // FUTEX_WAKE_BITSET
            status = wa_kern_futex_wake_bitset(key, count, bitset);
        } else { // FUTEX_REQUEUE, FUTEX_CMP_REQUEUE
            const auto moved = static_cast<int32_t>(arg4);
            if (moved < 0 || (target & 3)) return Fail(ctx, EINVAL);
            if (target >= softmmu::AddressLimit(dbt.arch)) return Fail(ctx, EFAULT);
            const auto destination = SyncKey(dbt, target);
            if (command == 3) {
                status = wa_kern_futex_requeue(key, destination, count, moved);
            } else {
                softmmu::CpuAccess cpu(ctx.mmu);
                const uint32_t* word;
                status = pin_word(cpu, word);
                if (status == WA_OK) {
                    status = wa_kern_futex_cmp_requeue(key, destination, count, moved, arg6,
                                                       LoadFutexWord, const_cast<uint32_t*>(word));
                }
            }
        }
        if (status > 0) RefreshKernWaits(dbt, WaitKind::Futex);
    }
    if (status < 0) return SyscallError(ctx, status);
    ctx.ret0 = status;
}

GuestThread* FindThread(wa_dbt& dbt, uint64_t id) {
    if (id == dbt.bionic->main.id)
        return &dbt.bionic->main;
    const auto it = dbt.bionic->threads.find(id);
    return it == dbt.bionic->threads.end() ? nullptr : &it->second;
}

#ifdef __EMSCRIPTEN__
void NoteWorkerWake(wa_dbt& dbt, GuestThread& thread) {
    if (dbt.native_workers) return;
    auto& caller = *CurrentThread(dbt);
    if (!dbt.bionic->browser_network || &thread == &caller || !thread.cpu) return;
    const auto now = Clock::now();
    auto& notifications = caller.worker_notifications;
    auto recent = std::ranges::find(notifications, thread.id, &GuestThread::Notification::worker);
    if (recent == notifications.end()) --recent;
    std::move_backward(notifications.begin(), recent, std::next(recent));
    notifications.front() = {thread.id, now};
    const auto deadline = caller.notification_deadline;
    if (deadline != kNoDeadline && deadline > now) {
        if (thread.notification_deadline <= now) thread.notification_deadline = kNoDeadline;
        thread.notification_deadline = std::min(thread.notification_deadline, deadline);
    }
}
#endif

void RefreshKernWait(wa_dbt& dbt, GuestThread& thread, [[maybe_unused]] bool notified, bool expire) {
    auto& wait = thread.wait;
    if (!thread.kern_wait._state || wait.kind == WaitKind::None || wait.ready) return;
    uint64_t mutex = 0;
    const auto status = wa_kern_wait_poll(&thread.kern_wait, &mutex, expire);
#ifdef __EMSCRIPTEN__
    const bool signaled = notified && mutex && !wait.reacquire_mutex;
    if (signaled) {
        if (wait.short_condition) ++dbt.bionic->condition_wakes;
        if (wait.reactor_condition && CurrentThread(dbt) != &thread) {
            thread.network_wait_producer = CurrentThread(dbt)->id;
            thread.network_condition = wait.address;
        }
        NoteWorkerWake(dbt, thread);
    }
#endif
    wait.reacquire_mutex = mutex;
    if (status == WA_ERR_AGAIN) return;
    wait.ready = true;
    wait.error = -status;
    if (status == WA_OK) {
        dbt.bionic->signaled_pending = true;
#ifdef __EMSCRIPTEN__
        if (notified && !signaled) NoteWorkerWake(dbt, thread);
#endif
    }
}

uint64_t Wake(wa_dbt& dbt, WaitKind kind, uint64_t address, bool all) {
#ifdef __EMSCRIPTEN__
    if (dbt.native_workers) return dbt.native_workers->Wake(kind, address, all);
#endif
    const auto wake = [&](GuestThread& thread) {
        auto& wait = thread.wait;
        if (wait.kind != kind || wait.address != address || wait.ready)
            return false;
#ifdef __EMSCRIPTEN__
        if (wait.reactor_condition && CurrentThread(dbt) != &thread) {
            thread.network_wait_producer = CurrentThread(dbt)->id;
            thread.network_condition = address;
        }
#endif
        wait.ready = true;
        dbt.bionic->signaled_pending = true;
#ifdef __EMSCRIPTEN__
        if (wait.short_condition) ++dbt.bionic->condition_wakes;
        const auto deadline = CurrentThread(dbt)->notification_deadline;
        if (kind == WaitKind::Cond || kind == WaitKind::Mutex || kind == WaitKind::Sem ||
            kind == WaitKind::Futex || kind == WaitKind::EventRead ||
            (deadline != kNoDeadline && deadline > Clock::now() && kind != WaitKind::Epoll))
            NoteWorkerWake(dbt, thread);
#endif
        return true;
    };
    if (wake(dbt.bionic->main) && !all)
        return dbt.bionic->main.id;
    for (auto& [id, thread] : dbt.bionic->threads)
        if (wake(thread) && !all)
            return id;
    return 0;
}

Deadline GuestDeadline(const GuestMemory& mem, uint64_t address, bool monotonic) {
    const auto sec = SignedWord(mem, mem.ReadWord(address));
    const auto ns = SignedWord(mem, mem.ReadWord(address + mem.width()));
    return TimespecDeadline(sec, ns, monotonic);
}

void RunThreadDestructors(wa_dbt& dbt) {
    auto& thread = *CurrentThread(dbt);
    const auto invoke = [&dbt](const ExitHandler& handler) {
        if (handler.function) {
            uint64_t ignored;
            wa_dbt_call(&dbt, handler.function, &handler.argument, 1, &ignored);
        }
    };
    while (!thread.cleanup_handlers.empty()) {
        const auto [record, handler] = thread.cleanup_handlers.back();
        thread.cleanup_handlers.pop_back();
        invoke(handler);
    }
    while (!thread.thread_exit_handlers.empty()) {
        const auto handler = thread.thread_exit_handlers.back();
        thread.thread_exit_handlers.pop_back();
        invoke(handler);
    }
    for (int round = 0; round < 4; ++round) {
        bool called = false;
        for (auto key = thread.tls_keys.begin(); key != thread.tls_keys.end();) {
            const auto id = key->first;
            uint64_t destructor = 0;
            {
                std::lock_guard lock(dbt.bionic->keys_mutex);
                const auto found = dbt.bionic->keys.find(id);
                if (found != dbt.bionic->keys.end()) destructor = found->second;
            }
            if (key->second && destructor) {
                const auto argument = key->second;
                thread.tls_keys.erase(key);
                invoke({destructor, argument, 0});
                key = thread.tls_keys.upper_bound(id);
                called = true;
            } else {
                ++key;
            }
        }
        if (!called)
            break;
    }
    thread.tls_keys.clear();
    DropThreadLooper(dbt);
}

void RegisterPthread(wa_dbt& dbt) {
    const Builtin shims[] = {
        {"pthread_create", Dispatch<Create>},
        {"pthread_join", Dispatch<Join>},
        {"pthread_barrier_init", Dispatch<ThreadBarrier<Barrier::Init>>},
        {"pthread_barrier_destroy", Dispatch<ThreadBarrier<Barrier::Destroy>>},
        {"pthread_barrier_wait", Dispatch<ThreadBarrier<Barrier::Wait>>},
        {"pthread_detach", Dispatch<Detach>},
        {"pthread_self", Dispatch<Self>},
        {"pthread_equal", Dispatch<Equal>},
        {"pthread_exit", Dispatch<Exit>},
        {"pthread_attr_init", Dispatch<Attributes<Attr::Init>>},
        {"pthread_attr_destroy", Dispatch<Attributes<Attr::Destroy>>},
        {"pthread_attr_setdetachstate", Dispatch<Attributes<Attr::SetDetach>>},
        {"pthread_attr_getdetachstate", Dispatch<Attributes<Attr::GetDetach>>},
        {"pthread_attr_setstacksize", Dispatch<Attributes<Attr::SetStack>>},
        {"pthread_attr_getstacksize", Dispatch<Attributes<Attr::GetStack>>},
        {"pthread_attr_getstack", Dispatch<GetStackBounds>},
        {"pthread_attr_setstack", Dispatch<SetStackBounds>},
        {"pthread_attr_getschedpolicy", Dispatch<Attributes<Attr::GetPolicy>>},
        {"pthread_attr_getschedparam", Dispatch<Attributes<Attr::GetPriority>>},
        {"pthread_getattr_np", Dispatch<GetAttributes>},
        {"pthread_gettid_np", Dispatch<GetThreadId>},
        {"pthread_getcpuclockid", Dispatch<ThreadCpuClock>},
        {"pthread_mutex_init", Dispatch<MutexCall<Mutex::Init>>},
        {"pthread_mutex_destroy", Dispatch<MutexCall<Mutex::Destroy>>},
        {"pthread_mutex_lock", Dispatch<MutexCall<Mutex::Lock>>},
        {"pthread_mutex_trylock", Dispatch<MutexCall<Mutex::Try>>},
        {"pthread_mutex_unlock", Dispatch<MutexCall<Mutex::Unlock>>},
        {"pthread_mutexattr_init", Dispatch<SmallAttributes<SmallAttr::Init>>},
        {"pthread_mutexattr_destroy", Dispatch<SmallAttributes<SmallAttr::Destroy>>},
        {"pthread_mutexattr_settype", Dispatch<SmallAttributes<SmallAttr::SetType>>},
        {"pthread_cond_init", Dispatch<Condition<Cond::Init>>},
        {"pthread_cond_destroy", Dispatch<Condition<Cond::Destroy>>},
        {"pthread_cond_wait", Dispatch<Condition<Cond::Wait>>},
        {"pthread_cond_timedwait", Dispatch<Condition<Cond::Timed>>},
        {"pthread_cond_signal", Dispatch<Condition<Cond::Signal>>},
        {"pthread_cond_broadcast", Dispatch<Condition<Cond::Broadcast>>},
        {"pthread_condattr_init", Dispatch<SmallAttributes<SmallAttr::Init>>},
        {"pthread_condattr_destroy", Dispatch<SmallAttributes<SmallAttr::Destroy>>},
        {"pthread_condattr_setclock", Dispatch<SmallAttributes<SmallAttr::SetClock>>},
        {"pthread_rwlock_init", Dispatch<ReadWriteLock<Rw::Init>>},
        {"pthread_rwlock_destroy", Dispatch<ReadWriteLock<Rw::Destroy>>},
        {"pthread_rwlock_rdlock", Dispatch<ReadWriteLock<Rw::Read>>},
        {"pthread_rwlock_tryrdlock", Dispatch<ReadWriteLock<Rw::TryRead>>},
        {"pthread_rwlock_wrlock", Dispatch<ReadWriteLock<Rw::Write>>},
        {"pthread_rwlock_trywrlock", Dispatch<ReadWriteLock<Rw::TryWrite>>},
        {"pthread_rwlock_unlock", Dispatch<ReadWriteLock<Rw::Unlock>>},
        {"pthread_once", Dispatch<Once>},
        {"pthread_key_create", Dispatch<KeyCreate>},
        {"pthread_key_delete", Dispatch<KeyAccess<Key::Delete>>},
        {"pthread_getspecific", Dispatch<GetSpecificCall>},
        {"pthread_setspecific", Dispatch<KeyAccess<Key::Set>>},
        {"pthread_getschedparam", Dispatch<Sched<false>>},
        {"pthread_setschedparam", Dispatch<Sched<true>>},
        {"pthread_setname_np", Dispatch<Name>},
        {"__cxa_thread_atexit_impl", Dispatch<AtThreadExit>},
        {"__pthread_cleanup_push", Dispatch<Cleanup<true>>},
        {"__pthread_cleanup_pop", Dispatch<Cleanup<false>>},
        {"sem_init", Dispatch<Semaphore<Sem::Init>>},
        {"sem_destroy", Dispatch<Semaphore<Sem::Destroy>>},
        {"sem_wait", Dispatch<Semaphore<Sem::Wait>>},
        {"sem_trywait", Dispatch<Semaphore<Sem::Try>>},
        {"sem_timedwait", Dispatch<Semaphore<Sem::Timed>>},
        {"sem_post", Dispatch<Semaphore<Sem::Post>>},
        {"sem_getvalue", Dispatch<Semaphore<Sem::Get>>},
        {"nanosleep", Dispatch<SleepFor<Sleep::Nano>>},
        {"clock_nanosleep", Dispatch<ClockSleep>},
        {"usleep", Dispatch<SleepFor<Sleep::Micro>>},
        {"sleep", Dispatch<SleepFor<Sleep::Seconds>>},
        {"sched_yield", Dispatch<SchedYield>},
        {"sched_getscheduler", Dispatch<GetScheduler>},
    };
    Register(dbt, "libc.so", shims);
#ifdef __EMSCRIPTEN__
    RegisterFastHost(dbt, "pthread_mutex_lock", FastLockMutex<false>);
    RegisterFastHost(dbt, "pthread_mutex_trylock", FastLockMutex<true>);
    RegisterFastHost(dbt, "pthread_mutex_unlock", FastUnlockMutex);
    RegisterFastHost(dbt, "pthread_self", FastSelf);
    RegisterFastHost(dbt, "pthread_getspecific", FastGetSpecific);
#endif
}

void RegisterTimedPthread(wa_dbt& dbt) {
    const Builtin shims[] = {
        {"pthread_mutex_timedlock", Dispatch<MutexCall<Mutex::Timed>>},
        {"pthread_rwlock_timedrdlock", Dispatch<ReadWriteLock<Rw::TimedRead>>},
        {"pthread_rwlock_timedwrlock", Dispatch<ReadWriteLock<Rw::TimedWrite>>},
    };
    Register(dbt, "libc.so", shims);
}

} // namespace wa::dbt
