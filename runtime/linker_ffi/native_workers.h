#pragma once

#ifdef __EMSCRIPTEN__

#include "bionic_internal.h"

#include <atomic>
#include <list>
#include <unordered_set>

namespace wa::dbt {

class NativeWorkers;

struct NativeWorker {
    NativeWorkers& pool;
    const unsigned index;
    std::unique_ptr<WasmJit> jit;
    alignas(64) ExecutionCounters counters;
    wa::FutexMutex telemetry_mutex;
    ExecutionCounters published;
    struct Activity {
        uint64_t instructions = 0;
        double milliseconds = 0;
    };
    Activity activity;
    StringMap<Activity> threads;
    alignas(64) uint32_t work_signal = 0;
    bool idle = false; // Protected by scheduler_mutex.
    bool notified = false; // A ready turn is reserved for this worker.

    NativeWorker(NativeWorkers& pool, unsigned index);
    ~NativeWorker();
};

class NativeWorkers {
  public:
    explicit NativeWorkers(wa_dbt& dbt) : dbt(dbt) {}
    virtual ~NativeWorkers();
    virtual void Shutdown() = 0;

    void ObserveKernel();
    void Publish(GuestThread& thread); // caller holds scheduler_mutex
    void Arm(GuestThread& thread); // caller holds scheduler_mutex
    void Disarm(GuestThread& thread);
    uint64_t Wake(WaitKind kind, uint64_t address, bool all);
    void WakeMediaWaiters(const std::function<bool(WaitKind, uint64_t)>& ready);
    bool RefreshCurrentWait(GuestThread& thread);
    bool RunForeground(WorkerSelection selection, bool allow_callbacks, Deadline deadline);
    double RunBurst(NativeWorker& worker);
    uint32_t ObserveForegroundSignal() noexcept;
    bool HasForegroundWork(bool allow_callbacks) const;
    Deadline NextForegroundWake(bool allow_callbacks, bool include_native_progress = false) const;
    bool WaitForProgress(GuestThread& caller);
    ExecutionCounters ReadCounters() const;
    std::string Telemetry() const;

    bool ClaimJit(uint64_t pc, uint64_t generation);
    void FinishJit(uint64_t pc, uint64_t generation, bool installed);
    void SignalKernelEvent() noexcept;
    void BeginStop() noexcept;
    void WaitForWorkers() noexcept;
    bool Stopping() const noexcept { return stopping_.load(std::memory_order_acquire); }
    void WorkerStopped() noexcept;
    const uint32_t* ForegroundSignal() const { return &foreground_signal_; }

    wa_dbt& dbt;

  protected:
    void AddStartingWorker() noexcept { wa::atomic(live_workers_).fetch_add(1, std::memory_order_relaxed); }
    std::vector<std::unique_ptr<NativeWorker>> workers_;

  private:
    using Queue = std::list<GuestThread*>;
    Queue& GetQueue(GuestThread::Queue state);
    void Move(GuestThread& thread, GuestThread::Queue to);
    void Enqueue(GuestThread& thread, bool priority = false);
    void EnqueueAfterWait(GuestThread& thread, Deadline now);
    void PushForeground(GuestThread& thread);
    void ParkThread(GuestThread& thread);
    void Refresh(Deadline now);
    bool RefreshWait(GuestThread& thread, Deadline now, bool foreground);
    void RefreshDeadline();
    size_t ReadyCount() const { return ready_.size() + priority_.size(); }
    GuestThread* Take(NativeWorker& worker, Deadline end, double& delay);
    void Complete(GuestThread& thread, int32_t status, NativeWorker* worker = nullptr,
                  NativeWorker::Activity activity = {});
    uint64_t WakeLocked(WaitKind kind, uint64_t address, bool all);
    NativeWorker* NextIdleWorker() noexcept;
    void SignalWork(size_t count) noexcept; // Caller holds scheduler_mutex.
    void AssignIdleTimer(const NativeWorker* active = nullptr) noexcept;
    void UpdateKernelWaiter() noexcept;
    void SignalForeground() noexcept;
    GuestThread* MutexDependencyLocked(const GuestThread& caller) const;
    bool HasForegroundWorkLocked(bool allow_callbacks) const;

    Queue ready_, priority_, running_, parked_, foreground_;
    bool ran_priority_ = false;
    unsigned consecutive_urgent_slices_ = 0;
    size_t wake_cursor_ = 0;
    size_t notified_workers_ = 0;
    NativeWorker* timer_owner_ = nullptr; // Protected by scheduler_mutex.
    size_t kernel_waits_ = 0;
    Deadline next_deadline_ = kNoDeadline;
    Deadline reactor_until_{};
    uint32_t processed_epoch_ = 0;
    const uint32_t* fd_epoch_ = nullptr;
    std::atomic<NativeWorker*> kernel_waiter_{nullptr};
    std::atomic<uint32_t> kernel_epoch_{0};
    std::atomic<bool> foreground_waiting_{false};
    std::atomic<bool> stopping_{false};
    uint32_t live_workers_ = 0;
    std::atomic<unsigned> executing_{0}, peak_executing_{0};
    alignas(64) uint32_t foreground_signal_ = 0;
    StringMap<uint64_t> handoffs_;
    wa::FutexMutex jit_mutex_;
    uint64_t jit_generation_ = 0;
    std::unordered_set<uint64_t> units_;
};

using NativeWorkerFactory = std::unique_ptr<NativeWorkers> (*)(wa_dbt&);
void SetNativeWorkerFactory(NativeWorkerFactory factory) noexcept;
void InitializeNativeWorkers(wa_dbt& dbt);
NativeWorker* CurrentNativeWorker(const wa_dbt& dbt) noexcept;

// Defined in the DBT dispatcher. The queue owns the guest until the slice returns.
int32_t RunNativeGuest(wa_dbt& dbt, GuestThread& thread, Deadline deadline, bool foreground,
                       bool allow_callbacks = false);
void FinishNativeGuest(wa_dbt& dbt, GuestThread& thread);
std::string NativeWorkerTelemetry(const wa_dbt& dbt);
void StopNativeWorkers(wa_dbt& dbt);

} // namespace wa::dbt

#endif
