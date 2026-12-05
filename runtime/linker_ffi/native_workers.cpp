#include "native_workers.h"

#ifdef __EMSCRIPTEN__

#include "../android_system/guest_audio.h"
#include "wasm_jit.h"

#include <algorithm>

#include <emscripten.h>
#include <emscripten/threading.h>
#include <exception>
#include <sstream>
#include <utility>

namespace wa::dbt {
namespace {

using namespace std::chrono_literals;

NativeWorkerFactory factory = nullptr;
thread_local NativeWorker* current_worker = nullptr;
wa::FutexMutex registry_mutex;
std::unordered_map<uint16_t, NativeWorkers*> sync_registry;
std::unordered_multimap<uintptr_t, NativeWorkers*> fd_registry;

void OnKernelEvent(uint64_t address) {
    std::lock_guard lock(registry_mutex);
    if (const auto domain = uint16_t(address >> 48)) {
        const auto entry = sync_registry.find(domain);
        if (entry != sync_registry.end()) entry->second->SignalKernelEvent();
    } else {
        const auto [first, last] = fd_registry.equal_range(static_cast<uintptr_t>(address));
        for (auto entry = first; entry != last; ++entry) entry->second->SignalKernelEvent();
    }
}

// The launcher replaces this import with an Atomics.waitAsync JSPI binding.
EM_JS(void, WaitOnNativeProgress, (const uint32_t* word, uint32_t observed, double milliseconds), {});

bool IsDescriptorWait(WaitKind kind) {
    return kind == WaitKind::Connect || kind == WaitKind::Epoll || kind == WaitKind::Io ||
           kind == WaitKind::EventRead || kind == WaitKind::EventWrite;
}

bool HasDescriptorWait(const GuestThread& thread) {
    return IsDescriptorWait(thread.wait.kind) && (thread.fd_wait || !thread.poll_wait.empty());
}

bool WaitsOnKernel(const GuestThread& thread) {
    return thread.kern_wait._state || HasDescriptorWait(thread) || thread.wait.kind == WaitKind::Dns;
}

bool IsMediaWait(WaitKind kind) {
    return kind == WaitKind::MediaCodecInput || kind == WaitKind::MediaCodecOutput;
}

Deadline WaitDeadline(const GuestThread& thread) {
    const auto& wait = thread.wait;
    if (wait.reacquire_mutex) return kNoDeadline;
    if (HasDescriptorWait(thread)) {
        return std::min(wait.deadline, thread.fd_probe);
    }
    return wait.deadline;
}

bool RecentlyServicedSocket(const GuestThread& thread, Deadline now) {
    return (thread.last_socket_read != Deadline{} && now - thread.last_socket_read < 32ms) ||
           (thread.last_epoll_activity != Deadline{} && now - thread.last_epoll_activity < 1s);
}

bool HasLocalEpollWake(const GuestThread& thread) {
    const auto poller = thread.epoll_wait_set.lock();
    return poller && poller->local_epoch.load(std::memory_order_acquire) != thread.epoll_local_epoch;
}

bool IsPlaybackHandoff(const GuestThread& thread) {
    return audio::IsPlaybackThread(thread.name) ||
           std::string_view(thread.handoff_symbol).starts_with("graphics/media:AMediaCodec_");
}

bool IsReactorThread(const GuestThread& thread) {
    // A reactor can be relaying JNI calls after consuming its epoll wake.
    return !thread.epoll_wait_set.expired() && !audio::IsPlaybackThread(thread.name);
}

bool RunnableOnPool(const GuestThread* thread) {
    using Queue = GuestThread::Queue;
    return thread && (thread->queue == Queue::Ready || thread->queue == Queue::HandoffPriority ||
                      (thread->queue == Queue::Running && !thread->foreground_running));
}

void SignalWorker(NativeWorker& worker) noexcept {
    // Work, timer updates and kernel events can all target the same worker.
    if (wa::atomic(worker.work_signal).exchange(1, std::memory_order_release) == 0)
        wa_futex_wake(&worker.work_signal, 1);
}

void Add(ExecutionCounters& a, const ExecutionCounters& b) {
    a.jit_tier0_exits += b.jit_tier0_exits;
    a.jit_units_installed += b.jit_units_installed;
    a.tier0_dispatches += b.tier0_dispatches;
    a.stats.blocks_executed += b.stats.blocks_executed;
    a.stats.insns_executed += b.stats.insns_executed;
    a.stats.wasm_units_compiled += b.stats.wasm_units_compiled;
    a.stats.wasm_bytes_emitted += b.stats.wasm_bytes_emitted;
    a.stats.host_calls += b.stats.host_calls;
    a.stats.reverse_callbacks += b.stats.reverse_callbacks;
    a.stats.jit_entries += b.stats.jit_entries;
    a.stats.jit_compile_failures += b.stats.jit_compile_failures;
    a.stats.tier0_insns += b.stats.tier0_insns;
    a.stats.iotlb_slow_reads += b.stats.iotlb_slow_reads;
    a.stats.iotlb_slow_writes += b.stats.iotlb_slow_writes;
    a.stats.jit_compile_ms += b.stats.jit_compile_ms;
    a.stats.jit_exec_ms += b.stats.jit_exec_ms;
}

void JsonString(std::ostream& out, std::string_view value) {
    constexpr char hex[] = "0123456789abcdef";
    out << '"';
    for (const unsigned char c : value) {
        if (c == '"' || c == '\\') out << '\\' << c;
        else if (c < 32 || c >= 127) out << "\\u00" << hex[c >> 4] << hex[c & 15];
        else out << c;
    }
    out << '"';
}

} // namespace

NativeWorker::NativeWorker(NativeWorkers& pool, unsigned index) : pool(pool), index(index) {}
NativeWorker::~NativeWorker() = default;

void SetNativeWorkerFactory(NativeWorkerFactory value) noexcept { factory = value; }

void InitializeNativeWorkers(wa_dbt& dbt) {
    if (dbt.native_workers_initialized) return;
    dbt.native_workers_initialized = true;
    if (factory && dbt.arch == WA_ARCH_ARM64) dbt.native_workers = factory(dbt);
    if (!dbt.native_workers) return;
    dbt.native_workers->ObserveKernel();
    std::lock_guard lock(dbt.scheduler_mutex);
    for (auto& [id, thread] : dbt.bionic->threads) {
        if (!thread.cpu || thread.exited) continue;
        dbt.native_workers->Publish(thread);
    }
}

void StopNativeWorkers(wa_dbt& dbt) {
    if (dbt.native_workers) dbt.native_workers->Shutdown();
    dbt.native_workers.reset();
}

NativeWorker* CurrentNativeWorker(const wa_dbt& dbt) noexcept {
    return current_worker && &current_worker->pool.dbt == &dbt ? current_worker : nullptr;
}

std::string NativeWorkerTelemetry(const wa_dbt& dbt) {
    return dbt.native_workers ? dbt.native_workers->Telemetry() : "{}";
}

void NativeWorkers::ObserveKernel() {
    std::lock_guard lock(registry_mutex);
    fd_epoch_ = fd::table_epoch_address(dbt.bionic->fds.get());
    sync_registry.emplace(dbt.sync_domain, this);
    fd_registry.emplace(reinterpret_cast<uintptr_t>(fd_epoch_), this);
    wa_kern_set_wake_callback(OnKernelEvent);
}

NativeWorkers::~NativeWorkers() {
    std::lock_guard lock(registry_mutex);
    sync_registry.erase(dbt.sync_domain);
    const auto [first, last] = fd_registry.equal_range(reinterpret_cast<uintptr_t>(fd_epoch_));
    for (auto entry = first; entry != last; ++entry) {
        if (entry->second != this) continue;
        fd_registry.erase(entry);
        break;
    }
    if (sync_registry.empty()) wa_kern_set_wake_callback(nullptr);
}

NativeWorker* NativeWorkers::NextIdleWorker() noexcept {
    const auto size = workers_.size();
    for (size_t step = 0; step < size; ++step) {
        const auto index = (wake_cursor_ + step) % size;
        if (!workers_[index]->idle) continue;
        wake_cursor_ = (index + 1) % size;
        return workers_[index].get();
    }
    return nullptr;
}

void NativeWorkers::SignalWork(size_t count) noexcept {
    if (!count) return;
    const auto ready = ReadyCount();
    const auto available = ready - std::min(ready, notified_workers_);
    for (auto remaining = std::min(count, available); remaining; --remaining) {
        auto* worker = NextIdleWorker();
        if (!worker) break;
        worker->idle = false;
        worker->notified = true;
        ++notified_workers_;
        SignalWorker(*worker);
    }
}

void NativeWorkers::UpdateKernelWaiter() noexcept {
    auto* waiter = kernel_waits_ ? timer_owner_ : nullptr;
    if (kernel_waiter_.load(std::memory_order_relaxed) != waiter) kernel_waiter_.store(waiter);
}

void NativeWorkers::AssignIdleTimer(const NativeWorker* active) noexcept {
    if (timer_owner_ || (next_deadline_ == kNoDeadline && !kernel_waits_)) return;
    timer_owner_ = NextIdleWorker();
    if (!timer_owner_) return;
    UpdateKernelWaiter();
    if (timer_owner_ != active && (next_deadline_ != kNoDeadline || kernel_epoch_.load() != processed_epoch_))
        SignalWorker(*timer_owner_);
}

void NativeWorkers::SignalForeground() noexcept {
    wa::atomic(foreground_signal_).fetch_add(1, std::memory_order_release);
    // The launcher pump and a suspended guest call can both wait on this word.
    wa_futex_wake(&foreground_signal_, UINT32_MAX);
}

void NativeWorkers::SignalKernelEvent() noexcept {
    // FD producers can call this with their descriptor lock held.
    // Publish the event before looking for a waiter. Registering a waiter and
    // rechecking the epoch in the opposite order closes the race with parking.
    kernel_epoch_.fetch_add(1);
    if (auto* waiter = kernel_waiter_.load()) SignalWorker(*waiter);
    if (foreground_waiting_.load()) SignalForeground();
}

void NativeWorkers::BeginStop() noexcept {
    stopping_.store(true, std::memory_order_release);
    for (const auto& worker : workers_) SignalWorker(*worker);
    SignalForeground();
}

void NativeWorkers::WorkerStopped() noexcept {
    // This is the worker's last access to the pool. The wait in WaitForWorkers
    // has a timeout so it can observe the decrement after the worker returns.
    wa::atomic(live_workers_).fetch_sub(1, std::memory_order_release);
}

void NativeWorkers::WaitForWorkers() noexcept {
    uint32_t remaining;
    while ((remaining = wa::atomic(live_workers_).load(std::memory_order_acquire))) {
        emscripten_main_thread_process_queued_calls();
        if (BrowserEventLoopTurn::Active()) WaitOnNativeProgress(&live_workers_, remaining, 1);
    }
    // A departing worker may have queued disposal of its last POSIX pin.
    emscripten_main_thread_process_queued_calls();
}

NativeWorkers::Queue& NativeWorkers::GetQueue(GuestThread::Queue state) {
    switch (state) {
    case GuestThread::Queue::Ready: return ready_;
    case GuestThread::Queue::HandoffPriority: return priority_;
    case GuestThread::Queue::Running: return running_;
    case GuestThread::Queue::Parked: return parked_;
    case GuestThread::Queue::Foreground: return foreground_;
    default: std::terminate();
    }
}

void NativeWorkers::Move(GuestThread& thread, GuestThread::Queue to) {
    auto& destination = GetQueue(to);
    destination.splice(destination.end(), GetQueue(thread.queue), thread.queue_position);
    if (thread.queue == GuestThread::Queue::Parked) {
        if (WaitsOnKernel(thread) && --kernel_waits_ == 0) UpdateKernelWaiter();
        if (parked_.empty()) next_deadline_ = kNoDeadline;
    }
    thread.queue = to;
}

void NativeWorkers::ParkThread(GuestThread& thread) {
    Move(thread, GuestThread::Queue::Parked);
    const bool kernel_wait = WaitsOnKernel(thread);
    if (kernel_wait && ++kernel_waits_ == 1) UpdateKernelWaiter();
    const auto deadline = WaitDeadline(thread);
    const bool earlier = deadline < next_deadline_;
    if (earlier) next_deadline_ = deadline;
    if (timer_owner_) {
        if (earlier || (kernel_wait && kernel_epoch_.load() != processed_epoch_))
            SignalWorker(*timer_owner_);
    } else if (!CurrentNativeWorker(dbt)) {
        // A pool worker can arm the wait on its next Take().
        AssignIdleTimer();
    }
}

void NativeWorkers::Publish(GuestThread& thread) {
    thread.queue_position = ready_.insert(ready_.end(), &thread);
    thread.queue = GuestThread::Queue::Ready;
    if (thread.wait.kind == WaitKind::ManagedCallback) {
        thread.foreground_wait = true;
        thread.defer_handoff = true;
        if (thread.wait.ready) return PushForeground(thread);
    }
    if (thread.wait.kind != WaitKind::None && !thread.wait.ready) {
        Arm(thread);
        // A wait inherited from before pool startup may already be ready.
        kernel_epoch_.fetch_add(1);
        ParkThread(thread);
    } else {
        SignalWork(1);
    }
}

void NativeWorkers::Arm(GuestThread& thread) {
    auto& wait = thread.wait;
    if (dbt.bionic->browser_network && wait.kind == WaitKind::Cond && wait.deadline != kNoDeadline) {
        const auto now = Clock::now();
        const auto duration = wait.deadline > now ? wait.deadline - now : Clock::duration::zero();
        wait.short_condition |= duration > Clock::duration::zero() && duration <= 2s &&
                                (thread.socket_read_since_condition || RecentlyServicedSocket(thread, now));
        if (wait.short_condition && duration >= 250ms && duration <= 2s) {
            thread.socket_read_since_condition = false;
            reactor_until_ = std::max(reactor_until_, wait.deadline);
            // A socket consumer may be waiting for a verifier that its reactor
            // has already queued. Let that reactor take a priority turn.
            size_t promoted = 0;
            for (auto it = ready_.begin(); it != ready_.end();) {
                auto& reactor = **it++;
                if (!IsReactorThread(reactor)) continue;
                reactor.notification_deadline = wait.deadline;
                Move(reactor, GuestThread::Queue::HandoffPriority);
                ++promoted;
            }
            SignalWork(promoted);
            for (auto* reactor : foreground_) {
                if (IsReactorThread(*reactor)) reactor->notification_deadline = wait.deadline;
            }
        }
    }
    thread.wake_kind = thread.wait.kind;
    thread.wake_address = thread.wait.address;
    thread.wake_pending.store(false, std::memory_order_relaxed);
}

void NativeWorkers::Disarm(GuestThread& thread) {
    std::lock_guard lock(dbt.scheduler_mutex);
    thread.wake_kind = WaitKind::None;
}

void NativeWorkers::Enqueue(GuestThread& thread, bool priority) {
    if (thread.foreground_wait) return PushForeground(thread);
    const bool playing = dbt.bionic->media_playing.load(std::memory_order_relaxed);
    priority |= thread.audio_queue_worker || thread.nice <= -16 ||
                (playing && audio::IsPlaybackThread(thread.name));
    if (reactor_until_ != Deadline{}) {
        const auto now = Clock::now();
        if (reactor_until_ <= now) reactor_until_ = {};
        else if (IsReactorThread(thread)) {
            thread.notification_deadline = reactor_until_;
            priority = true;
        }
    }
    Move(thread, priority ? GuestThread::Queue::HandoffPriority : GuestThread::Queue::Ready);
}

void NativeWorkers::EnqueueAfterWait(GuestThread& thread, Deadline now) {
    const auto& wait = thread.wait;
    const bool readiness = HasDescriptorWait(thread) || wait.kind == WaitKind::Dns;
    const bool signaled = !wait.error && (readiness || thread.kern_wait._state);
    // A reactor can post a verifier through a native condition or futex.
    // Its producer can need a foreground call of its own.
    if (signaled && reactor_until_ > now && wait.kind != WaitKind::Mutex &&
        !audio::IsPlaybackThread(thread.name))
        thread.notification_deadline = reactor_until_;
    Enqueue(thread, wait.short_condition || signaled);
}

void NativeWorkers::PushForeground(GuestThread& thread) {
    const auto now = Clock::now();
    if (reactor_until_ > now && IsReactorThread(thread))
        thread.notification_deadline = reactor_until_;
    Move(thread, GuestThread::Queue::Foreground);
    SignalForeground();
}

bool NativeWorkers::RefreshWait(GuestThread& thread, Deadline now, bool) {
    auto& wait = thread.wait;
    if (wait.kind == WaitKind::None || wait.ready) return true;
    if (thread.kern_wait._state) {
        uint64_t mutex = 0;
        const auto status = wa_kern_wait_poll(&thread.kern_wait, &mutex, wait.deadline <= now);
        wait.reacquire_mutex = mutex;
        if (status == WA_ERR_AGAIN) return false;
        wait.error = -status;
        return wait.ready = true;
    }
    if (thread.wake_pending.exchange(false, std::memory_order_acquire)) return wait.ready = true;
    if (wait.kind == WaitKind::Dns && BrowserDnsReady(thread.dns_request)) return wait.ready = true;
    // Let the resumed syscall recheck the descriptor. A poll implementation
    // can call an external backend, so never scan it under scheduler_mutex.
    if (IsDescriptorWait(wait.kind)) {
        if (thread.fd_wait) {
            if (thread.fd_wait->epoch.load() != thread.fd_epoch || thread.fd_probe <= now)
                return wait.ready = true;
        } else if (!thread.poll_wait.empty() &&
                   (fd::table_epoch(dbt.bionic->fds.get()) != thread.fd_epoch || thread.fd_probe <= now)) {
            return wait.ready = true;
        }
    }
    if (wait.deadline > now || wait.deadline == kNoDeadline) return false;
    wait.error = GuestErrno(ETIMEDOUT);
    return wait.ready = true;
}

bool NativeWorkers::RefreshCurrentWait(GuestThread& thread) {
    return RefreshWait(thread, Clock::now(), !CurrentNativeWorker(dbt));
}

void NativeWorkers::RefreshDeadline() {
    next_deadline_ = kNoDeadline;
    for (const auto* thread : parked_) next_deadline_ = std::min(next_deadline_, WaitDeadline(*thread));
}

void NativeWorkers::Refresh(Deadline now) {
    const auto epoch = kernel_epoch_.load(std::memory_order_acquire);
    if (now < next_deadline_ && processed_epoch_ == epoch) return;
    processed_epoch_ = epoch;
    for (auto it = parked_.begin(); it != parked_.end();) {
        auto& thread = **it++;
        if (RefreshWait(thread, now, false)) EnqueueAfterWait(thread, now);
    }
    RefreshDeadline();
}

GuestThread* NativeWorkers::Take(NativeWorker& worker, Deadline end, double& delay) {
    std::lock_guard lock(dbt.scheduler_mutex);
    if (Stopping()) return nullptr;
    if (std::exchange(worker.notified, false)) --notified_workers_;
    const auto now = Clock::now();
    Refresh(now);
    // Leave enough work for peers already signaled. A running producer can
    // otherwise take the whole burst before those workers leave their waits.
    if (ReadyCount() <= notified_workers_) {
        worker.idle = true;
        if (timer_owner_ == &worker && next_deadline_ == kNoDeadline && !kernel_waits_) {
            timer_owner_ = nullptr;
            UpdateKernelWaiter();
        }
        AssignIdleTimer(&worker);
        delay = -1;
        if (timer_owner_ == &worker) {
            if (kernel_waits_ && kernel_epoch_.load() != processed_epoch_) delay = 0;
            else if (next_deadline_ != kNoDeadline) delay = std::max(0.0,
                std::chrono::duration<double, std::milli>(next_deadline_ - Clock::now()).count());
        }
        return nullptr;
    }

    worker.idle = false;
    GuestThread* thread = nullptr;
    if (now < end) {
        auto& queue = !priority_.empty() && (!ran_priority_ || ready_.empty()) ? priority_ : ready_;
        ran_priority_ = &queue == &priority_;
        thread = queue.front();
        thread->foreground_running = false;
        Move(*thread, GuestThread::Queue::Running);
    }
    // This worker takes one thread now or at the start of its next burst.
    SignalWork(ReadyCount() - notified_workers_ - (thread ? 0 : 1));
    if (timer_owner_ == &worker) {
        timer_owner_ = nullptr;
        UpdateKernelWaiter();
    }
    // A peer covers pending deadlines while this worker runs. If all workers
    // are busy, their next slices check the deadline.
    AssignIdleTimer();
    return thread;
}

uint64_t NativeWorkers::WakeLocked(WaitKind kind, uint64_t address, bool all) {
    const auto mark = [&](GuestThread& thread) {
        if (thread.wake_kind != kind || thread.wake_address != address ||
            thread.wake_pending.exchange(true, std::memory_order_release)) return false;
        if (thread.queue == GuestThread::Queue::Parked) Enqueue(thread);
        return true;
    };
    const bool main = mark(dbt.bionic->main);
    if (main) {
        SignalForeground();
        if (!all) return dbt.bionic->main.id;
    }
    for (auto& [id, thread] : dbt.bionic->threads)
        if (mark(thread) && !all) return id;
    return 0;
}

uint64_t NativeWorkers::Wake(WaitKind kind, uint64_t address, bool all) {
    std::lock_guard lock(dbt.scheduler_mutex);
    const size_t before = ReadyCount();
    const auto woken = WakeLocked(kind, address, all);
    SignalWork(ReadyCount() - before);
    return woken;
}

void NativeWorkers::WakeMediaWaiters(const std::function<bool(WaitKind, uint64_t)>& ready) {
    std::lock_guard lock(dbt.scheduler_mutex);
    const size_t before = ReadyCount();
    for (auto it = parked_.begin(); it != parked_.end();) {
        auto& thread = **it++;
        const auto& wait = thread.wait;
        if (!IsMediaWait(wait.kind)) continue;
        if (!ready(wait.kind, wait.address)) continue;
        thread.wait.ready = true;
        Enqueue(thread);
    }
    SignalWork(ReadyCount() - before);
}

void NativeWorkers::Complete(GuestThread& thread, int32_t status, NativeWorker* worker,
                             NativeWorker::Activity slice) {
    uint64_t waiting_mutex = 0;
    if (status == kThreadParked) {
        const auto& wait = thread.wait;
        if (wait.kind == WaitKind::Mutex) waiting_mutex = SyncKey(dbt, wait.address);
        else if (thread.kern_wait._state) wa_kern_wait_poll(&thread.kern_wait, &waiting_mutex, 0);
    }
    const auto owner_id = waiting_mutex ? wa_kern_mutex_owner(waiting_mutex) : 0;
    std::lock_guard lock(dbt.scheduler_mutex);
    if (worker) {
        std::lock_guard telemetry_lock(worker->telemetry_mutex);
        worker->activity.instructions += slice.instructions;
        worker->activity.milliseconds += slice.milliseconds;
        try {
            auto& activity = worker->threads[thread.name];
            activity.instructions += slice.instructions;
            activity.milliseconds += slice.milliseconds;
        } catch (const std::bad_alloc&) {
            // The total per-worker counters are independent of the thread breakdown.
        }
    } else if (slice.instructions || slice.milliseconds) {
        try {
            auto& activity = dbt.bionic->native_foreground_threads[thread.name];
            activity.instructions += slice.instructions;
            activity.milliseconds += slice.milliseconds;
        } catch (const std::bad_alloc&) {
        }
    }
    const size_t before = ReadyCount();
    bool promoted_owner = false;
    if (status == kThreadForeground) {
        thread.foreground_wait = false;
        thread.foreground_call_pending = true;
        if (worker) {
            try {
                ++handoffs_[thread.handoff_symbol];
            } catch (const std::bad_alloc&) {
                // Diagnostic storage must not strand the thread at a host trap.
            }
        }
        PushForeground(thread);
    } else if (status == kThreadParked) {
        thread.foreground_wait &= !worker && !thread.wait.resume_after_call;
        if (!thread.foreground_wait) thread.defer_handoff = false;
        // The descriptor or condition can signal before the worker parks.
        const auto now = Clock::now();
        if (RefreshWait(thread, now, false)) EnqueueAfterWait(thread, now);
        else ParkThread(thread);
        const auto owner = dbt.bionic->threads.find(owner_id);
        if (owner != dbt.bionic->threads.end() && owner->second.queue == GuestThread::Queue::Ready) {
            Move(owner->second, GuestThread::Queue::HandoffPriority);
            promoted_owner = true;
        }
    } else if (status == kThreadYielded) {
        thread.foreground_wait = false;
        thread.defer_handoff = false;
        Enqueue(thread);
    } else {
        running_.erase(thread.queue_position);
        thread.queue = GuestThread::Queue::None;
        thread.exited = true;
        WakeLocked(WaitKind::Join, thread.id, true);
        if (thread.detached) dbt.bionic->threads.erase(thread.id);
    }
    // Background workers go straight back to Take(), where one worker can
    // consume the requeued thread without waking any peers.
    if (!worker) SignalWork(ReadyCount() - before + promoted_owner);
}

double NativeWorkers::RunBurst(NativeWorker& worker) {
    const auto end = Clock::now() + 8ms;
    double delay = 0;
    current_worker = &worker;
    for (;;) {
        if (dbt.bionic->browser_network) PumpBrowserGuestNetwork();
        auto* thread = Take(worker, end, delay);
        if (!thread) break;
        const auto start = Clock::now();
        const auto before = worker.counters.stats.insns_executed;
        const auto active = executing_.fetch_add(1, std::memory_order_relaxed) + 1;
        auto peak = peak_executing_.load(std::memory_order_relaxed);
        while (peak < active && !peak_executing_.compare_exchange_weak(peak, active, std::memory_order_relaxed)) {}
        const auto status = RunNativeGuest(dbt, *thread, std::min(end, start + 2ms), false);
        executing_.fetch_sub(1, std::memory_order_relaxed);
        const auto elapsed = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
        const auto insns = worker.counters.stats.insns_executed - before;
        Complete(*thread, status, &worker, {insns, elapsed});
    }
    current_worker = nullptr;
    {
        std::lock_guard lock(worker.telemetry_mutex);
        worker.published = worker.counters;
    }
    return delay;
}

GuestThread* NativeWorkers::MutexDependencyLocked(const GuestThread& caller) const {
    const auto* blocked = &caller;
    for (auto remaining = dbt.bionic->threads.size() + 1; remaining; --remaining) {
        const auto& wait = blocked->wait;
        auto mutex = wait.reacquire_mutex;
        if (!mutex && wait.kind == WaitKind::Mutex) mutex = SyncKey(dbt, wait.address);
        if (!mutex) break;
        auto* owner = FindThread(dbt, wa_kern_mutex_owner(mutex));
        if (!owner || owner == &caller || owner == blocked) break;
        if (owner->queue != GuestThread::Queue::Parked) return owner;
        blocked = owner;
    }
    return nullptr;
}

bool NativeWorkers::RunForeground(WorkerSelection selection, bool allow_callbacks, Deadline deadline) {
    if (Stopping()) return false;
    auto& caller = *CurrentThread(dbt);
    if (caller.wait.kind != WaitKind::None && RefreshCurrentWait(caller)) return false;
    GuestThread* thread = nullptr;
    Deadline slice_end;
    bool audio_relay = false;
    {
        std::lock_guard lock(dbt.scheduler_mutex);
        const auto now = Clock::now();
        if (now >= deadline) return false;
        // A kernel event may have made work runnable since the last pool turn.
        const size_t before = ReadyCount();
        Refresh(now);
        SignalWork(ReadyCount() - before);
        // A synchronous JNI call can block on a mutex. Entering another
        // callback while its owner can run on the pool can strand the caller
        // behind a stack of unrelated waits.
        auto* owner = selection == WorkerSelection::Any ? MutexDependencyLocked(caller) : nullptr;
        if (RunnableOnPool(owner)) {
            if (owner->queue == GuestThread::Queue::Ready) {
                Move(*owner, GuestThread::Queue::HandoffPriority);
                SignalWork(1);
            }
            return false;
        }
        const bool reactor_pending = reactor_until_ > now;
        const bool reactor_only = selection == WorkerSelection::Reactor;
        if (reactor_only && !reactor_pending) return false;
        const auto socket_ready = [now](const GuestThread* entry) {
            return HasLocalEpollWake(*entry) || RecentlyServicedSocket(*entry, now);
        };
        // Decoder setup can create media threads during network startup.
        // Once a stream is live, let media relays run in checkpoints as well.
        const bool playing = dbt.bionic->media_playing.load(std::memory_order_relaxed);
        const auto playback_ready = [playing](const GuestThread* entry) {
            return playing && IsPlaybackHandoff(*entry);
        };
        const auto reactor_ready = [&](const GuestThread* entry) {
            if (selection == WorkerSelection::Io || !reactor_pending) return false;
            if (HasLocalEpollWake(*entry)) return true;
            return !IsPlaybackHandoff(*entry) &&
                   (IsReactorThread(*entry) || (entry->notification_deadline != kNoDeadline &&
                                               entry->notification_deadline > now));
        };
        const auto eligible = [&](const GuestThread* entry) {
            return (allow_callbacks || !entry->defer_handoff) && (!reactor_only || reactor_ready(entry));
        };
        const auto urgent = [&](const GuestThread* entry) {
            return playback_ready(entry) || reactor_ready(entry) || socket_ready(entry);
        };
        const bool run_owner = owner && owner->queue == GuestThread::Queue::Foreground && eligible(owner);
        auto next = run_owner ? owner->queue_position : std::ranges::find_if(foreground_, eligible);
        if (next == foreground_.end()) return false;
        // A regular relay can enter managed code before the reactor gets
        // another turn. Service an armed network deadline before rotating.
        constexpr unsigned kMaxUrgentSlices = 3;
        const bool urgent_only = reactor_only || selection == WorkerSelection::Deadline ||
                                 selection == WorkerSelection::Io;
        const bool rotate = !urgent_only && consecutive_urgent_slices_ >= kMaxUrgentSlices;
        if (!run_owner) {
            if (const auto reactor = std::find_if(next, foreground_.end(), [&](const auto* entry) {
                return eligible(entry) && reactor_ready(entry);
            }); reactor != foreground_.end()) {
                next = reactor;
            } else if (const auto ordinary = rotate ? std::find_if(next, foreground_.end(), [&](const auto* entry) {
                return eligible(entry) && !urgent(entry);
            }) : foreground_.end(); ordinary != foreground_.end()) {
                next = ordinary;
            } else if (const auto playback = std::find_if(next, foreground_.end(), [&](const auto* entry) {
                return eligible(entry) && playback_ready(entry);
            }); playback != foreground_.end()) {
                next = playback;
            } else if (const auto ready = std::find_if(next, foreground_.end(), [&](const auto* entry) {
                return eligible(entry) && socket_ready(entry);
            }); ready != foreground_.end()) {
                next = ready;
            } else if (urgent_only) {
                return false;
            }
        }
        thread = *next;
        const bool urgent_slice = urgent(thread);
        consecutive_urgent_slices_ = urgent_slice ? std::min(consecutive_urgent_slices_ + 1, kMaxUrgentSlices) : 0;
        audio_relay = selection == WorkerSelection::Any && allow_callbacks && caller.wait.kind == WaitKind::None &&
                      audio::IsAudioPlaybackThread(thread->name);
        const bool playback_slice = playback_ready(thread) && !reactor_ready(thread);
        const auto quantum = playback_slice ? (audio_relay ? 1500us : 1ms)
            : urgent_slice ? 4ms : selection == WorkerSelection::Any ? 1ms : 2ms;
        slice_end = std::min(deadline, now + quantum);
        thread->foreground_running = true;
        Move(*thread, GuestThread::Queue::Running);
    }
    thread->callback_deferred = false;
    const auto start = Clock::now();
    const auto before = dbt.foreground.stats.insns_executed;
    auto status = RunNativeGuest(dbt, *thread, slice_end, true, allow_callbacks);
    // An audio packet can need several managed queries and a write. Let one
    // bounded relay finish adjacent calls before the producer rejoins the pool.
    if (status == kThreadYielded && audio_relay && !dbt.defer_callbacks && Clock::now() < slice_end) {
        status = RunNativeGuest(dbt, *thread, slice_end, false, true);
    }
    const auto elapsed = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    Complete(*thread, status, nullptr, {dbt.foreground.stats.insns_executed - before, elapsed});
    return true;
}

uint32_t NativeWorkers::ObserveForegroundSignal() noexcept {
    return wa::atomic(foreground_signal_).load(std::memory_order_acquire);
}

bool NativeWorkers::HasForegroundWorkLocked(bool allow_callbacks) const {
    return std::ranges::any_of(foreground_, [allow_callbacks](const auto* entry) {
        return allow_callbacks || !entry->defer_handoff;
    });
}

bool NativeWorkers::HasForegroundWork(bool allow_callbacks) const {
    std::lock_guard lock(dbt.scheduler_mutex);
    return HasForegroundWorkLocked(allow_callbacks);
}

Deadline NativeWorkers::NextForegroundWake(bool allow_callbacks, bool include_native_progress) const {
    std::lock_guard lock(dbt.scheduler_mutex);
    if (HasForegroundWorkLocked(allow_callbacks)) return Clock::now();
    if (!include_native_progress) return kNoDeadline;
    // The pool owns native deadlines. A foreground handoff signals the
    // browser wait directly, so unrelated pool timers need no poll here.
    const auto retry = Clock::now() + 8ms;
    if (!ready_.empty() || !priority_.empty() || next_deadline_ != kNoDeadline ||
        std::ranges::any_of(running_, [](const auto* thread) { return !thread->foreground_running; })) return retry;
    if (dbt.bionic->browser_network && std::ranges::any_of(parked_, [](const auto* thread) {
        const auto kind = thread->wait.kind;
        return kind == WaitKind::Connect || kind == WaitKind::Epoll || kind == WaitKind::Io;
    })) return retry;
    return kNoDeadline;
}

bool NativeWorkers::WaitForProgress(GuestThread& caller) {
    struct WaitRegistration {
        std::atomic<bool>& waiting;
        ~WaitRegistration() { waiting.store(false); }
    } registration{foreground_waiting_};
    const auto epoch = kernel_epoch_.load();
    foreground_waiting_.store(true);
    const auto observed = ObserveForegroundSignal();
    if (RefreshCurrentWait(caller) || kernel_epoch_.load() != epoch) return true;
    auto deadline = WaitDeadline(caller);
    {
        std::lock_guard lock(dbt.scheduler_mutex);
        const bool pool_owner = RunnableOnPool(MutexDependencyLocked(caller));
        if (!pool_owner && HasForegroundWorkLocked(!dbt.defer_callbacks)) return true;
        if (ready_.empty() && priority_.empty() && running_.empty() && parked_.empty() &&
            deadline == kNoDeadline && !caller.fd_wait && caller.poll_wait.empty()) return false;
        // Retry if the owner parks or a browser-facing media queue advances.
        if (pool_owner || IsMediaWait(caller.wait.kind) || std::ranges::any_of(parked_, [](const auto* thread) {
            return IsMediaWait(thread->wait.kind);
        })) deadline = std::min(deadline, Clock::now() + 2ms);
    }
    if (dbt.bionic->finalizing_process && dbt.bionic->browser_network) {
        // The browser gave shutdown hooks time to drain before closing I/O.
        // A finalizer still blocked on an asynchronous producer must unwind so
        // the remaining finalizers and the app-data snapshot can complete.
        if (BrowserNetworkClosed()) {
            ResetKernWait(dbt, caller);
            caller.wait = {};
            Disarm(caller);
            throw GuestFault{WA_ERR_CANCELED};
        }
        deadline = std::min(deadline, Clock::now() + 2ms);
    }
    // A synchronous entry during boot cannot suspend. In an async launcher
    // entry, this import yields the JS worker and the bridge can deliver I/O.
    if (BrowserEventLoopTurn::Active()) {
        const auto delay = deadline == kNoDeadline ? -1.0 : std::chrono::duration<double, std::milli>(
            std::max(deadline - Clock::now(), Clock::duration::zero())).count();
        WaitOnNativeProgress(&foreground_signal_, observed, delay);
    }
    return true;
}

bool NativeWorkers::ClaimJit(uint64_t pc, uint64_t generation) {
    std::lock_guard lock(jit_mutex_);
    if (generation < jit_generation_) return false;
    if (generation != jit_generation_) {
        units_.clear();
        jit_generation_ = generation;
    }
    return units_.insert(pc).second;
}

void NativeWorkers::FinishJit(uint64_t pc, uint64_t generation, bool installed) {
    if (installed) return;
    std::lock_guard lock(jit_mutex_);
    if (generation == jit_generation_) units_.erase(pc);
}

ExecutionCounters NativeWorkers::ReadCounters() const {
    auto result = dbt.foreground;
    for (const auto& worker : workers_) {
        std::lock_guard lock(worker->telemetry_mutex);
        Add(result, worker->published);
    }
    return result;
}

std::string NativeWorkers::Telemetry() const {
    std::ostringstream out;
    out << "{\"peakExecuting\":" << peak_executing_.load(std::memory_order_relaxed)
        << ",\"foregroundInstructions\":" << dbt.foreground.stats.insns_executed << ",\"workers\":[";
    for (const auto& worker : workers_) {
        std::lock_guard lock(worker->telemetry_mutex);
        if (worker->index) out << ',';
        out << "{\"index\":" << worker->index << ",\"activeMs\":" << worker->activity.milliseconds
            << ",\"instructions\":" << worker->activity.instructions << ",\"threads\":{";
        bool first = true;
        for (const auto& [name, activity] : worker->threads) {
            if (!std::exchange(first, false)) out << ',';
            JsonString(out, name);
            out << ":{\"activeMs\":" << activity.milliseconds << ",\"instructions\":" << activity.instructions << '}';
        }
        out << "}}";
    }
    out << "],\"foregroundThreads\":{";
    {
        std::lock_guard lock(dbt.scheduler_mutex);
        bool first = true;
        for (const auto& [name, activity] : dbt.bionic->native_foreground_threads) {
            if (!std::exchange(first, false)) out << ',';
            JsonString(out, name);
            out << ":{\"activeMs\":" << activity.milliseconds << ",\"instructions\":" << activity.instructions << '}';
        }
        out << "},\"handoffs\":{";
        first = true;
        for (const auto& [symbol, count] : handoffs_) {
            if (!std::exchange(first, false)) out << ',';
            JsonString(out, symbol);
            out << ':' << count;
        }
    }
    out << "}}";
    return std::move(out).str();
}

} // namespace wa::dbt

#endif
