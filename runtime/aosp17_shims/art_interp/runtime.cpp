#include "boot.h"
#include "posix_fd.h"
#include "jni_bridge.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <iterator>
#include <limits>
#include <stdexcept>
#include <thread>
#include <unordered_set>

#include "dex/utf-inl.h"

namespace wa::interp {
namespace {

auto ManagedTurnTime([[maybe_unused]] bool cpu_timed) {
  using Clock = std::chrono::steady_clock;
#ifndef __EMSCRIPTEN__
  if (cpu_timed) {
    timespec cpu{};
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &cpu) == 0) {
      const auto elapsed = std::chrono::seconds(cpu.tv_sec) + std::chrono::nanoseconds(cpu.tv_nsec);
      return Clock::time_point(std::chrono::duration_cast<Clock::duration>(elapsed));
    }
  }
#endif
  return Clock::now();
}

struct MonitorGuard {
  Runtime& runtime;
  Runtime::MethodMonitor held;
  MonitorGuard(Runtime& vm, Object* monitor)
      : runtime(vm), held{monitor, vm.call_depth, vm.method_monitor} {
    if (monitor) vm.method_monitor = &held;
  }
  ~MonitorGuard() {
    if (held.object) {
      runtime.method_monitor = held.caller;
      runtime.UnwindFrameMonitor(*held.object);
    }
  }
};

}  // namespace

std::u16string DecodeUtf8(std::string_view text) {
  if (text.empty()) return {};
  std::vector<uint16_t> units(art::CountModifiedUtf8Chars(text.data(), text.size()));
  art::ConvertModifiedUtf8ToUtf16(units.data(), units.size(), text.data(), text.size());
  return std::u16string(units.begin(), units.end());
}

std::string EncodeUtf8(std::u16string_view text, bool modified) {
  if (text.empty()) return {};
  const std::vector<uint16_t> units(text.begin(), text.end());
  std::string result;
  if (modified) {
    result.resize(art::CountModifiedUtf8BytesInUtf16(units.data(), units.size()));
    art::ConvertUtf16ToModifiedUtf8(result.data(), result.size(), units.data(), units.size());
  } else {
    art::ConvertUtf16ToUtf8<true, true, true>(units.data(), units.size(),
        [&](uint8_t byte) { result.push_back(byte); });
  }
  return result;
}

Runtime::Runtime(Options opts)
    : system_properties(std::move(opts.system_properties)), environment(std::move(opts.environment)),
      options(std::move(opts)), linker(*this), jni(std::make_unique<JniBridge>(*this)),
      fds(fd::create_posix_table()) {
  InstallBootClasses();
}

Runtime::~Runtime() {
  // JNI_OnUnload can still call Java methods through the JIT.
  ReleaseGuestNativeSource();
#ifdef __EMSCRIPTEN__
  ReleaseDexWasm();
#endif
}

void Runtime::ReleaseGuestNativeSource() noexcept {
  if (guest_native) guest_native->Shutdown();
  attached_workers.clear();
  direct_arrays.reset();
  guest_native.reset();
  guest_native_factory = nullptr;
  guest_native_source = nullptr;
}

GuestNativeLibraries* Runtime::NativeLibraries() {
  if (!guest_native && guest_native_factory) guest_native = guest_native_factory(jni->Env(), guest_native_source);
  return guest_native.get();
}

std::optional<std::string> Runtime::GetEnvironment(std::string_view name) {
  if (auto* native = NativeLibraries(); native && native->HasProcessEnvironment())
    return native->GetEnvironment(name);
  const auto found = environment.find(std::string(name));
  return found == environment.end() ? std::nullopt : std::optional{found->second};
}

void Runtime::SetEnvironment(std::string_view name, std::string_view value, bool overwrite) {
  if (auto* native = NativeLibraries(); native && native->HasProcessEnvironment()) {
    native->SetEnvironment(name, value, overwrite);
  } else if (overwrite) {
    environment.insert_or_assign(std::string(name), value);
  } else {
    environment.try_emplace(std::string(name), value);
  }
}

Value Runtime::InvokeSlow(Method& method, Object* receiver, std::span<const Value> args, bool dex_caller) {
  const bool initializing = method.IsStatic() && method.owner->init_state != InitState::Initialized;
  const bool synchronized = (method.flags & (art::kAccSynchronized | art::kAccDeclaredSynchronized)) != 0;
  RootScope pinned(*this, args, receiver);
  if (initializing) linker.Initialize(*method.owner);
  CallDepth depth(call_depth);
  Object* monitor = nullptr;
  if (synchronized) {
    monitor = method.IsStatic() ? ClassObject(*method.owner) : receiver;
    EnterMonitor(*monitor, 1);
  }
  MonitorGuard monitor_guard{*this, monitor};

  ++method.stats.invocations;
#ifdef __EMSCRIPTEN__
  if (UsesDexWasmJit()) {
    if (jit_frame_requested) GrowDexWasmFrames();
    if (method.jit_pending) {
      if (!DeferDexWasmFlush() && method.stats.invocations >= method.code_cache->jit_pending_until)
        FlushDexWasm();
    } else if (ShouldPromoteDex(method, method.stats.invocations)) {
      PromoteDexWasm(method, /*immediate=*/false);
    }
    if (method.jit_slot) {
      const auto result = InvokeDexWasm(method, receiver, args);
      if (!dex_caller) PropagateDexExit();
      return result;
    }
  }
#endif
  if (method.stats.invocations == options.hotness_threshold && options.install_wasm) Promote(method);
  if (method.compiled) return InvokeCompiled(method, receiver, args);
  Value result;
  if (method.IsNative()) {
    result = jni->Invoke(method, receiver, args);
  } else if (method.builtin) {
    result = method.builtin(*this, receiver, args);
  } else {
    if (method.IsAbstract()) Fail("Ljava/lang/AbstractMethodError;", method.QualifiedName());
    if (!method.code) Fail("Ljava/lang/VerifyError;", "Missing code for " + method.QualifiedName());
    ++method.stats.interpreted;
    result = Interpret(method, receiver, args);
  }
  if (dex_exit == DexExit::Returned) ++method.stats.returned;
  if (!dex_caller) PropagateDexExit();
  return result;
}

std::optional<std::vector<Runtime::SuspendedFrame>> Runtime::CaptureSuspendedFrames(
    const LoopDispatch& dispatch, bool allow_monitors, size_t native_frames, bool budget_preemption,
    bool validate_only) {
  if (native_frames > call_depth) return std::nullopt;
  if (call_depth - native_frames <= dispatch.depth) return std::nullopt;
  if (!active_trace || active_trace->depth != call_depth - native_frames) return std::nullopt;
  struct CapturedFrame {
    const ActiveTraceFrame* frame;
    Object* monitor;
    char reflected_return = 0;
    const Method* proxy_return = nullptr;
    Object* constructed_result = nullptr;
    const ClassInitialization* initializer = nullptr;
  };
  // Validate the stack before copying registers. A JNI caller may attempt to
  // park repeatedly with an unsuspendable native frame below its Java callback.
  std::vector<CapturedFrame> captures;
  if (!validate_only) captures.reserve(call_depth - native_frames - dispatch.depth);
  size_t depth = call_depth - native_frames + 1;
  auto* held = method_monitor;
  auto* reflection = reflection_call;
  auto* initializer = class_initialization;
  for (auto* frame = active_trace; frame != dispatch.boundary; frame = frame->caller) {
    if (!frame || frame->depth != --depth) return std::nullopt;
    if (initializer && initializer->depth >= depth) return std::nullopt;
    if (budget_preemption) {
      const std::string_view type = frame->method->owner->descriptor;
      // Let the queue publish its handoff and the synchronizer publish its
      // owner before yielding to a thread that might wait on either.
      if (type.starts_with("Ljava/util/concurrent/locks/") ||
          type == "Ljava/util/concurrent/LinkedBlockingQueue;") return std::nullopt;
    }
    while (held && held->depth > depth) held = held->caller;
    auto* monitor = held && held->depth == depth ? held->object : nullptr;
    if (!allow_monitors && (monitor || !frame->Monitors().empty())) return std::nullopt;
    if (!validate_only) captures.push_back({frame, monitor});
    if (frame->method->name == "<clinit>") {
      // A class initializer returns to the instruction that triggered it.
      // Capture only when that instruction has a managed continuation.
      if (&dispatch != worker_dispatch || !initializer || initializer->type != frame->method->owner ||
          initializer->depth != depth - 1 || !frame->caller || frame->caller == dispatch.boundary ||
          frame->caller->depth != depth - 1) return std::nullopt;
      if (!validate_only) captures.back().initializer = initializer;
      do {
        if (!initializer->type->initialization_lock) return std::nullopt;
        initializer = initializer->caller;
      } while (initializer && initializer->depth == depth - 1);
    }
    while (reflection && reflection->depth >= depth) reflection = reflection->caller;
    if (reflection && reflection->depth > dispatch.depth && reflection->depth == depth - 1) {
      if (!validate_only) {
        captures.back().reflected_return = reflection->return_type;
        captures.back().proxy_return = reflection->proxy_method;
        captures.back().constructed_result = reflection->constructed_result;
      }
      --depth;
    }
  }
  if (depth != dispatch.depth + 1) return std::nullopt;
  std::vector<SuspendedFrame> frames;
  frames.reserve(captures.size());
  for (auto it = captures.rbegin(); it != captures.rend(); ++it) {
    const auto& [frame, monitor, reflected_return, proxy_return, constructed_result, init] = *it;
    std::span<const Value> slots;
#ifdef __EMSCRIPTEN__
    if (frame->jit_frame) slots = frame->jit_frame->Slots();
    else
#endif
      slots = frame->frame_roots->borrowed;
    const auto monitors = frame->Monitors();
    frames.push_back({frame->method, *frame->dex_pc, {slots.begin(), slots.end()}, {monitors.begin(), monitors.end()},
                      monitor, false, reflected_return, proxy_return, constructed_result});
#ifdef __EMSCRIPTEN__
    if (frame->jit_frame) frame->jit_frame->ClearDeadReferences(frames.back().slots);
#endif
    if (init) {
      frames[frames.size() - 2].repeat_after_child = true;
      auto& chain = frames.back().initializers;
      for (auto* current = init; current && current->depth == init->depth; current = current->caller)
        chain.push_back(current->type);
      std::ranges::reverse(chain);
    }
  }
  return frames;
}

bool Runtime::UnwindingSuspendedDispatch() const {
  return unwinding_main_wait || (active_worker && active_worker->unwinding_for_suspend);
}

void Runtime::SuspendMainLooper() {
  if (!loop_dispatch) Fail("Ljava/lang/IllegalStateException;", "Main Looper dispatch is unavailable");
  auto frames = CaptureSuspendedFrames(*loop_dispatch, false, 1);
  if (!frames) Fail("Ljava/lang/IllegalStateException;", "Cannot suspend across a native or locked frame");
  pending_loop_frames = std::move(*frames);
  dex_exit = DexExit::LoopSuspended;
}

Value Runtime::ResumeSuspendedLoop(std::span<const SuspendedFrame> frames, bool dex_caller) {
  if (frames.empty()) {
    if (exception) {
      dex_exit = DexExit::Exception;
      if (!dex_caller) PropagateDexExit();
    }
    return {}; // The suspended park or sleep completed.
  }
  const auto& frame = frames.front();
  const auto resume = [&] {
    CallDepth depth(call_depth);
    if (frame.method_monitor && active_worker && active_worker->acquire == frame.method_monitor)
      EnterMonitor(*frame.method_monitor, std::nullopt);
    MonitorGuard monitor_guard{*this, frame.method_monitor};
    const auto result = Interpret(*frame.method, nullptr, {}, frames);
    if (!dex_caller || frame.reflected_return || frame.proxy_return || !frame.initializers.empty())
      PropagateDexExit();
    if (dex_exit == DexExit::Returned) ++frame.method->stats.returned;
    return result;
  };
  if (!frame.initializers.empty()) {
    linker.ResumeInitialization(frame.initializers, [&] { resume(); });
    return {};
  }
  if (frame.reflected_return) {
    CallDepth depth(call_depth);
    return ReflectiveCall(frame.reflected_return, resume, frame.constructed_result);
  }
  if (frame.proxy_return) {
    CallDepth depth(call_depth);
    return ProxyCall(*frame.proxy_return, resume);
  }
  return resume();
}

void Runtime::StartThread(Object* thread) {
  workers.push_back({.thread = thread, .wake_order = ++worker_wake_order});
}

bool Runtime::HasThread(const Object* thread) const {
  return attached_workers.contains(thread) || std::ranges::any_of(workers, [thread](const Worker& worker) {
    return worker.thread == thread && !worker.finished;
  });
}

bool Runtime::WakeThread(Object* thread, bool interrupt) {
  if (interrupt) {
    for (auto* wait = monitor_wait; wait; wait = wait->previous) {
      if (wait->thread != thread) continue;
      wait->ready = true;
      return true;
    }
    if (auto& wait = suspended_main_dispatch; wait && wait->depth && wait->thread == thread) {
      wait->ready = true;
      return true;
    }
  }
#ifdef __EMSCRIPTEN__
  if (auto& wait = suspended_main_dispatch; wait && !wait->ready && wait->thread == thread &&
      !wait->monitor) {
    wait->ready = true;
    return true;
  }
#endif
  const auto managed = std::ranges::find(workers, thread, &Worker::thread);
  const auto attached = attached_workers.find(thread);
  auto* worker = managed != workers.end() ? &*managed :
      attached != attached_workers.end() ? &attached->second : nullptr;
  if (!worker || worker->running || worker->finished || worker->frames.empty() ||
      (worker->acquire && !worker->interruptible) || (worker->interruptible && !interrupt)) return false;
  if (!interrupt && !worker->parked) {
    // A suspended continuation may have been preempted just before park().
    // Keep the permit for that call instead of consuming it as a wakeup.
    if (attached_native_callbacks && worker->RunnableAt(std::chrono::steady_clock::now()))
      worker->wake_order = ++worker_wake_order;
    return false;
  }
  worker->due = std::chrono::steady_clock::time_point::min();
  worker->wake_order = ++worker_wake_order;
  worker->interrupted = worker->interruptible && interrupt;
  if (worker->interrupted) worker->monitor = nullptr;
  if (worker->native_wakeup && (!worker->acquire || !worker->acquire->monitor_depth))
    worker->native_wakeup->Signal();
  return true;
}

bool Runtime::HoldsMonitor(const Object& monitor) const {
  return monitor.monitor_depth && monitor.monitor_owner == current_thread_field->value.ref();
}

void Runtime::EnterMonitor(Object& monitor, std::optional<size_t> native_frames) {
  using Clock = std::chrono::steady_clock;
  if (!current_thread_field->value.ref()) linker.Initialize(*current_thread_field->owner);
  while (monitor.monitor_depth && !HoldsMonitor(monitor)) {
    if (native_frames) {
      if (TrySuspendWorker(0, false, nullptr, &monitor, *native_frames) ||
          TrySuspendMainDispatch(&monitor, Clock::time_point::max(), false, *native_frames)) ThrowDexExit();
    }
    const auto owner = std::ranges::find(workers, monitor.monitor_owner, &Worker::thread);
    if (owner != workers.end()) {
      const auto now = Clock::now();
      if (owner->RunnableAt(now)) {
        RunReadyThreads(nullptr, nullptr, &monitor, now + kManagedWaitSlice);
        if (!monitor.monitor_depth || HoldsMonitor(monitor)) break;
      }
    }
    const auto network_signal = ObserveBrowserNetwork();
    const auto native_wakeup = RunReadyNativeThreads(NativeWorkerMode::ManagedWait);
    if (!monitor.monitor_depth || HoldsMonitor(monitor)) break;
    const auto next = NextThreadWakeup();
    if (!next && !native_wakeup)
      Fail("Ljava/lang/IllegalStateException;", "No guest thread can release this monitor");
    const auto until = std::min(next.value_or(Clock::time_point::max()),
                                native_wakeup.value_or(Clock::time_point::max()));
    WaitUntil(until, network_signal);
    if (next && *next <= until)
      RunReadyThreads(nullptr, nullptr, &monitor, loop_dispatch && !active_worker && foreground_message_deadline
          ? Clock::now() + kManagedWaitSlice : Clock::time_point::max());
  }
  monitor.monitor_owner = current_thread_field->value.ref();
  ++monitor.monitor_depth;
}

void Runtime::ExitMonitor(Object& monitor) {
  if (HoldsMonitor(monitor) && --monitor.monitor_depth == 0) ReleaseMonitor(monitor);
}

void Runtime::ReleaseMonitor(Object& monitor) {
  monitor.monitor_depth = 0;
  monitor.monitor_owner = nullptr;
  if (attached_workers.empty()) return;
  const auto now = std::chrono::steady_clock::now();
  for (const auto& [thread, worker] : attached_workers) {
    if (worker.acquire == &monitor && worker.RunnableAt(now)) worker.native_wakeup->Signal();
  }
}

void Runtime::UnwindFrameMonitor(Object& monitor) {
  if (unwinding_main_wait) return;
  if (!active_worker || !active_worker->unwinding_for_suspend || active_worker->releasing == &monitor) {
    ExitMonitor(monitor);
  }
}

void Runtime::NotifyWaiters(Object& monitor, bool all) {
  for (auto* wait = monitor_wait; wait; wait = wait->previous) {
    if (&wait->monitor != &monitor || wait->ready) continue;
    wait->ready = true;
    if (!all) return;
  }
  const auto now = std::chrono::steady_clock::now();
  if (suspended_main_dispatch && suspended_main_dispatch->monitor == &monitor && !suspended_main_dispatch->ready &&
      now < suspended_main_dispatch->deadline) {
    suspended_main_dispatch->ready = true;
    if (!all) return;
  }
  const auto notify = [&](Worker& worker) {
    if (worker.monitor != &monitor || worker.running || worker.finished || (worker.due && now >= *worker.due))
      return false;
    worker.monitor = nullptr;
    worker.due = std::chrono::steady_clock::time_point::min();
    worker.wake_order = ++worker_wake_order;
    return true;
  };
  for (auto& worker : workers) {
    if (notify(worker) && !all) return;
  }
  for (auto& [thread, worker] : attached_workers) {
    if (notify(worker) && !all) return;
  }
}

std::optional<std::chrono::steady_clock::time_point> Runtime::NextThreadWakeup() const {
  std::optional<std::chrono::steady_clock::time_point> next;
  for (const auto& worker : workers) {
    if (worker.running || worker.finished || !worker.due || (worker.acquire && worker.acquire->monitor_depth)) continue;
#ifdef __EMSCRIPTEN__
    if (worker.NetworkChanged()) return std::chrono::steady_clock::time_point::min();
#endif
    if (!next || *worker.due < *next) next = worker.due;
  }
  return next;
}

std::optional<int32_t> Runtime::ObserveBrowserNetwork() const {
#ifdef __EMSCRIPTEN__
  if (guest_native) return guest_native->ObserveBrowserNetwork();
#endif
  return std::nullopt;
}

void Runtime::WaitUntil(std::chrono::steady_clock::time_point until,
                        [[maybe_unused]] std::optional<int32_t> network_signal) {
#ifdef __EMSCRIPTEN__
  if (network_signal) {
    guest_native->WaitForBrowserNetwork(*network_signal, until);
    DrawWhileWorkerWaits();
    return;
  }
#endif
  if (until > std::chrono::steady_clock::now()) std::this_thread::sleep_until(until);
}

#ifdef __EMSCRIPTEN__
void Runtime::DrawWhileWorkerWaits() {
  // A worker parked in a JNI upcall cannot unwind its native caller. Keep
  // that stack live and enter the UI only when its native thread is available.
  if ((!active_worker && !attached_native_callbacks) || foreground_message_deadline || loop_dispatch ||
      drawing_waiting_worker_frame || !waiting_worker_frame_pending || !waiting_worker_frame_pending()) return;
  if (attached_native_callbacks && !guest_native->ForegroundThreadAvailable()) return;
  auto& current = current_thread_field->value;
  const auto main = linker.FindField(*current_thread_field->owner, "mainThread", "Ljava/lang/Thread;", true).value;
  RootScope roots(*this, {}, current.ref());
  using Clock = std::chrono::steady_clock;
  struct Restore {
    Runtime& vm;
    Value& current;
    Value thread;
    Object* exception;
    Worker* worker;
    const LoopDispatch* dispatch;
    const Value* permit;
    Clock::time_point deadline;
    unsigned checkpoints;
    unsigned attached_callbacks;
    size_t depth;
    DexExit exit;
    ~Restore() {
      current = thread;
      vm.exception = exception;
      vm.active_worker = worker;
      vm.worker_dispatch = dispatch;
      vm.worker_park_permit = permit;
      vm.worker_deadline = deadline;
      vm.worker_checkpoints = checkpoints;
      vm.attached_native_callbacks = attached_callbacks;
      vm.call_depth = depth;
      vm.dex_exit = exit;
      vm.drawing_waiting_worker_frame = false;
    }
  } restore{*this, current, std::exchange(current, main), roots.Hold(std::exchange(exception, nullptr)),
            std::exchange(active_worker, nullptr), std::exchange(worker_dispatch, nullptr),
            std::exchange(worker_park_permit, nullptr), std::exchange(worker_deadline, Clock::time_point::max()),
            std::exchange(worker_checkpoints, 0), std::exchange(attached_native_callbacks, 0),
            std::exchange(call_depth, 0), std::exchange(dex_exit, DexExit::Returned)};
  drawing_waiting_worker_frame = true;
  waiting_worker_frame_draw();
}
#endif

bool Runtime::CanSuspendWorker() const {
  if (!worker_dispatch || current_thread_field->value.ref() != active_worker->thread) return false;
  if (!active_worker->native_wakeup) return true;
  const auto* call = dbt::ResumableHostCall::Current();
  return call && call->can_park;
}

bool Runtime::TrySuspendWorker(std::optional<int64_t> delay_ns, bool interruptible, Object* monitor,
                               Object* acquire, size_t native_frames, bool parked) {
  if (!CanSuspendWorker()) return false;
  auto frames = CaptureSuspendedFrames(*worker_dispatch, true, native_frames);
  if (!frames) return false;
  using Clock = std::chrono::steady_clock;
  std::optional<Clock::time_point> due;
  if (delay_ns) {
    const auto now = Clock::now();
    const auto delay = std::chrono::duration_cast<Clock::duration>(std::chrono::nanoseconds(*delay_ns));
    due = now + std::min(delay, Clock::time_point::max() - now);
  }
  frames->back().repeat_instruction = acquire != nullptr;
  SaveWorkerSuspension({std::move(*frames), due, interruptible, monitor, acquire ? acquire : monitor, parked});
  return true;
}

void Runtime::SaveWorkerSuspension(WorkerSuspension suspension) {
  // Allocate the saved callback's slot before unwinding its Java frames.
  if (active_worker->native_wakeup) attached_workers.try_emplace(active_worker->thread);
  active_worker->unwinding_for_suspend = true;
  active_worker->releasing = suspension.monitor;
  active_worker->suspension.emplace(std::move(suspension));
  dex_exit = DexExit::WorkerSuspended;
}

void Runtime::Worker::ApplySuspension() {
  auto& saved = *suspension;
  frames = std::move(saved.frames);
  due = saved.due;
  interruptible = saved.interruptible;
  parked = saved.parked;
  monitor = saved.monitor;
  acquire = saved.acquire;
  suspension.reset();
  unwinding_for_suspend = false;
  releasing = nullptr;
}

struct Runtime::WorkerTurn {
  Runtime& vm;
  Worker& worker;
  Worker* outer_worker;
  const LoopDispatch* outer_dispatch;
  const Value* outer_park_permit;
  std::chrono::steady_clock::time_point outer_deadline;
  bool outer_cpu_timed;
  unsigned outer_checkpoints;

  WorkerTurn(Runtime& vm, Worker& worker, const LoopDispatch& dispatch, const Value* permit,
             std::chrono::steady_clock::time_point deadline, bool cpu_timed)
      : vm(vm), worker(worker), outer_worker(std::exchange(vm.active_worker, &worker)),
        outer_dispatch(std::exchange(vm.worker_dispatch, &dispatch)),
        outer_park_permit(std::exchange(vm.worker_park_permit, permit)),
        outer_deadline(std::exchange(vm.worker_deadline, deadline)),
        outer_cpu_timed(std::exchange(vm.worker_uses_cpu_time, cpu_timed)),
        outer_checkpoints(std::exchange(vm.worker_checkpoints, 0)) {
    worker.running = true;
  }

  ~WorkerTurn() {
    worker.running = false;
    vm.active_worker = outer_worker;
    vm.worker_dispatch = outer_dispatch;
    vm.worker_park_permit = outer_park_permit;
    vm.worker_deadline = outer_deadline;
    vm.worker_uses_cpu_time = outer_cpu_timed;
    vm.worker_checkpoints = outer_checkpoints;
  }
};

Value Runtime::InvokeAttachedCallback(const dbt::ResumableHostCall& call, Method& method,
                                      Object* receiver, std::span<const Value> args) {
  using Clock = std::chrono::steady_clock;
  auto* thread = current_thread_field->value.ref();
  const auto saved = attached_workers.find(thread);
  const bool resuming = saved != attached_workers.end();
  Worker fresh{.thread = thread, .native_wakeup = call.wakeup};
  auto& worker = resuming ? saved->second : fresh;
  if (resuming) {
    const auto now = Clock::now();
    if (!worker.RunnableAt(now)) {
      // A timeout can expire while another thread owns the wait monitor.
      const auto due = worker.due.value_or(Clock::time_point::max());
      if (due > now) call.ParkUntil(due);
      // JNI monitor exits can release a monitor without a Java owner or an
      // interpreter wakeup. Recheck those monitors on a native timer.
      if (worker.acquire && !worker.acquire->monitor_owner) call.ParkUntil(now + kManagedWaitSlice);
      call.ParkUntil(Clock::time_point::max());
    }
  }

  const LoopDispatch dispatch{active_trace, call_depth};
  Value result;
  try {
    WorkerTurn turn(*this, worker, dispatch, nullptr, call.turn_end, false);
    if (resuming) {
      worker.monitor = nullptr;
      if (std::exchange(worker.interrupted, false)) {
        const auto& flag = linker.FindField(*current_thread_field->owner, "interrupted", "Z", false);
        thread->fields[flag.slot] = {};
        exception = MakeException("Ljava/lang/InterruptedException;", {});
      }
      result = ResumeSuspendedLoop(worker.frames);
    } else {
      result = Invoke(method, receiver, args);
    }
  } catch (const WorkerSuspended&) {
    worker.ApplySuspension();
    const auto deadline = worker.due.value_or(Clock::time_point::max());
    if (!resuming) attached_workers.find(thread)->second = std::move(fresh);
    call.ParkUntil(deadline);
  } catch (...) {
    attached_workers.erase(thread);
    throw;
  }
  if (resuming) attached_workers.erase(saved);
  return result;
}

void Runtime::CheckForegroundBudget() {
  using Clock = std::chrono::steady_clock;
#ifdef __EMSCRIPTEN__
  const auto now = Clock::now();
  const auto deadline = active_worker ? worker_deadline
      : foreground_message_deadline.value_or(Clock::time_point::max());
  // Attached pthread callbacks have their own Java thread and keep their
  // native caller on the stack. Only the budget owner can suspend this dispatch.
  const bool owns_budget = active_worker ? current_thread_field->value.ref() == active_worker->thread
                                         : !attached_native_callbacks;
  const bool budget_expired = owns_budget && deadline != Clock::time_point::min() && now >= deadline;
  // A worker that can unwind can keep the monitors in its saved frames.
  if (budget_expired && worker_dispatch) {
    if (auto frames = CaptureSuspendedFrames(*worker_dispatch, true, 0, true)) {
      frames->back().repeat_instruction = true;
      SaveWorkerSuspension({std::move(*frames), Clock::time_point::min()});
      return;
    }
  }
  if (budget_expired && options.browser_worker_scheduling && !active_worker && loop_dispatch) {
    // The foreground Looper can resume only after the worker pump returns.
    // A native callback can enqueue into its MessageQueue during that pump.
    if (auto frames = CaptureSuspendedFrames(*loop_dispatch, false, 0, true)) {
      frames->back().repeat_instruction = true;
      suspended_main_dispatch.emplace(SuspendedMainDispatch{std::move(*frames), nullptr,
          current_thread_field->value.ref(), Clock::time_point::min(), 0, true});
      unwinding_main_wait = true;
      dex_exit = DexExit::ForegroundPaused;
      return;
    }
  }
  // Native and locked frames can stay on the stack after a managed budget expires.
  CheckpointNativeProgress(now);
#else
  if (ManagedTurnTime(worker_uses_cpu_time) < worker_deadline ||
      current_thread_field->value.ref() != active_worker->thread) return;
  if (auto frames = CaptureSuspendedFrames(*worker_dispatch, false, 0, true)) {
    frames->back().repeat_instruction = true;
    SaveWorkerSuspension({std::move(*frames), Clock::time_point::min()});
  }
#endif
}

#ifdef __EMSCRIPTEN__
bool Runtime::SuspendWorkerForDns(std::chrono::steady_clock::time_point deadline, int32_t observed) {
  if (!CanSuspendWorker() || active_worker->native_wakeup) return false;
  auto frames = CaptureSuspendedFrames(*worker_dispatch, true, 1);
  if (!frames) return false;
  frames->back().repeat_instruction = true;
  active_worker->dns_observed = observed;
  SaveWorkerSuspension({std::move(*frames), deadline});
  return true;
}

void Runtime::CheckpointNativeProgress(std::chrono::steady_clock::time_point now) {
  using Clock = std::chrono::steady_clock;
  if (!guest_native || !options.browser_worker_scheduling || now < next_native_checkpoint) return;
  next_native_checkpoint = Clock::time_point::max();
  struct ResetCheckpoint {
    Clock::time_point& due;
    ~ResetCheckpoint() { due = Clock::now() + std::chrono::milliseconds(8); }
  } reset{next_native_checkpoint};
  RunNativeWorkers(std::chrono::milliseconds(4), !attached_native_callbacks, NativeWorkerMode::Checkpoint);
}
#endif

bool Runtime::TrySuspendMainDispatch(Object* monitor, std::chrono::steady_clock::time_point deadline,
                                     bool waiting, size_t native_frames, Object* dependency) {
  if (!foreground_message_deadline || !loop_dispatch || active_worker || attached_native_callbacks) return false;
  auto frames = CaptureSuspendedFrames(*loop_dispatch, true, native_frames);
  if (!frames) return false;
  frames->back().repeat_instruction = !waiting;
  suspended_main_dispatch.emplace(SuspendedMainDispatch{std::move(*frames), monitor,
      current_thread_field->value.ref(), deadline, waiting && monitor ? monitor->monitor_depth : 0, !waiting,
      dependency});
  if (waiting && monitor) ReleaseMonitor(*monitor);
  unwinding_main_wait = true;
  dex_exit = DexExit::ForegroundPaused;
  return true;
}

bool Runtime::WaitOnMonitor(Object& monitor, std::optional<int64_t> timeout) {
  if (TrySuspendWorker(timeout, true, &monitor)) return false;
  using Clock = std::chrono::steady_clock;
  const auto start = Clock::now();
  const auto deadline = timeout ? start + std::min(Clock::time_point::max() - start,
      std::chrono::duration_cast<Clock::duration>(std::chrono::nanoseconds(*timeout)))
      : Clock::time_point::max();
  if (TrySuspendMainDispatch(&monitor, deadline, true, 1)) return false;
  auto* thread = current_thread_field->value.ref();

  // A native caller keeps its stack while the other guest threads run.
  MonitorWait wait{monitor, thread, monitor_wait};
  struct Restore {
    Runtime& runtime;
    MonitorWait& wait;
    uint32_t depth;
    Object* owner;
    ~Restore() {
      if (!wait.monitor.monitor_depth) {
        wait.monitor.monitor_owner = owner;
        wait.monitor.monitor_depth = depth;
      }
      runtime.monitor_wait = wait.previous;
    }
  } restore{*this, wait, monitor.monitor_depth, monitor.monitor_owner};
  monitor_wait = &wait;
  ReleaseMonitor(monitor);
  while (!wait.ready && Clock::now() < deadline) {
    const auto network_signal = ObserveBrowserNetwork();
    const auto native_wakeup = RunReadyNativeThreads(NativeWorkerMode::ManagedWait);
    if (wait.ready) break;
    const auto next = NextThreadWakeup();
    if (!next && !native_wakeup && !timeout)
      Fail("Ljava/lang/IllegalStateException;", "No guest thread can notify this monitor");
    const auto until = std::min({next.value_or(deadline), native_wakeup.value_or(deadline), deadline});
    WaitUntil(until, network_signal);
    if (next && *next <= until && until < deadline)
      RunReadyThreads(nullptr, nullptr, nullptr, std::min(deadline, Clock::now() + kManagedWaitSlice));
  }
  monitor_wait = wait.previous;
  EnterMonitor(monitor, std::nullopt);
  monitor.monitor_depth = restore.depth;
  return true;
}

void Runtime::RunReadyThreads(const Value* park_permit, const Value* interrupt_flag,
                              const Object* awaited_monitor, std::chrono::steady_clock::time_point deadline,
                              const Object* preferred_thread, bool cpu_timed) {
  if (workers.empty()) return;
  auto& thread = linker.Resolve("Ljava/lang/Thread;");
  auto& current = linker.FindField(thread, "currentThread", thread.descriptor, true);
  const auto& native_peer = linker.FindField(thread, "nativePeer", "J", false);
  auto& default_run = linker.FindMethod(thread, "run", "()V", false);
  using Clock = std::chrono::steady_clock;
  // A park or monitor wait can dispatch another worker from inside a JNI
  // callback. Bound nested dispatch so the outer producer can resume.
  bool bound_turn = (park_permit || monitor_wait || awaited_monitor) &&
      (foreground_message_deadline || worker_deadline != Clock::time_point::max());
#ifdef __EMSCRIPTEN__
  bound_turn |= options.browser_worker_scheduling && (active_worker || attached_native_callbacks);
#endif
  const auto now = Clock::now();
  if (deadline == Clock::time_point::max() && bound_turn) deadline = now + kManagedWaitSlice;
  const bool bounded = deadline != Clock::time_point::max();
  const LoopDispatch dispatch{active_trace, call_depth};
  const Value* locked_caller_permit = nullptr;
  if (park_permit) {
    bool locked = method_monitor != nullptr;
    for (auto* frame = active_trace; frame && !locked; frame = frame->caller)
      locked = !frame->Monitors().empty();
    if (locked) locked_caller_permit = park_permit;
  }
  struct SweepFinished {
    Runtime& vm;
    bool outermost;
    ~SweepFinished() {
      if (outermost) {
        while (vm.next_worker != vm.workers.end() && vm.next_worker->finished) ++vm.next_worker;
        std::erase_if(vm.workers, [](const Worker& worker) { return worker.finished; });
      }
    }
  } sweep{*this, !active_worker
#ifdef __EMSCRIPTEN__
      && !drawing_waiting_worker_frame
#endif
  };
  // Keep a shared cursor without reordering the list under nested scheduler turns.
  auto first = bounded && next_worker != workers.end() ? next_worker : workers.begin();
  // Threads started by a callback become eligible on the next scheduler turn.
  const auto last = std::prev(workers.end());
  size_t remaining = workers.size();
  bool resume_owner = false;
  bool resume_signaled = false;
  auto signaled = workers.end();
  const auto ordinary_first = first;
  const auto advance = [&](auto worker) {
    if (std::exchange(resume_signaled, false)) return ordinary_first;
    return worker == last ? workers.begin() : std::next(worker);
  };
  if (awaited_monitor || preferred_thread) {
    auto owner = std::ranges::find(workers,
        awaited_monitor ? awaited_monitor->monitor_owner : preferred_thread, &Worker::thread);
    // A monitor owner may itself be waiting to enter another monitor.
    // Follow that dependency to the runnable worker that can release it.
    for (size_t remaining_owners = workers.size(); remaining_owners && owner != workers.end() &&
        !owner->RunnableAt(now) && owner->acquire && owner->acquire->monitor_depth; --remaining_owners) {
      owner = std::ranges::find(workers, owner->acquire->monitor_owner, &Worker::thread);
    }
    if (owner != workers.end() && owner->RunnableAt(now)) {
      // Resume the worker that can unblock the caller before unrelated work.
      first = owner;
      remaining = 1;
      resume_owner = true;
    }
  }
  const bool nested = active_worker || attached_native_callbacks || monitor_wait ||
      foreground_message_deadline || park_permit || awaited_monitor || preferred_thread;
#ifdef __EMSCRIPTEN__
  const bool prioritize_wakes = options.browser_worker_scheduling;
#else
  const bool prioritize_wakes = guest_native && !nested;
#endif
  if (prioritize_wakes && bounded && !resume_owner && consecutive_worker_wakes < 4) {
    for (auto candidate = workers.begin(); candidate != workers.end(); ++candidate) {
#ifdef __EMSCRIPTEN__
      if (candidate->frames.empty()) continue;
#endif
      if (candidate->wake_order && candidate->RunnableAt(now) &&
          (signaled == workers.end() || candidate->wake_order < signaled->wake_order)) {
        signaled = candidate;
      }
    }
    if (signaled != workers.end()) {
      // Resume a producer handoff promptly while keeping the normal cursor
      // for workers with new tasks or expired timers.
      first = signaled;
      // A nested wait must return to its caller after servicing the handoff.
      remaining = nested ? 1 : remaining + 1;
      resume_signaled = true;
    }
  }
  for (auto worker = first; remaining; worker = advance(worker), --remaining) {
    const auto turn_time = bounded ? ManagedTurnTime(cpu_timed) : now;
    if (turn_time >= deadline) break;
    if (worker == signaled && !resume_signaled) continue;
    // A nested scheduler turn belongs to its own caller. An outer waiter
    // that has been notified cannot stop this worker's dependencies.
    if (monitor_wait && monitor_wait->ready && monitor_wait->thread == current.value.ref()) break;
    if ((park_permit && park_permit->i()) || (interrupt_flag && interrupt_flag->i())) break;
    if (awaited_monitor && !awaited_monitor->monitor_depth) break;
#ifdef __EMSCRIPTEN__
    if (!worker->RunnableAt(options.browser_worker_scheduling ? turn_time : now)) continue;
#else
    if (!worker->RunnableAt(now)) continue;
#endif
    if (resume_signaled) {
      ++consecutive_worker_wakes;
    } else if (bounded && !resume_owner) {
      consecutive_worker_wakes = 0;
      next_worker = std::next(worker);
    }
    RootScope roots(*this, {}, current.value.ref());
    auto* previous_exception = roots.Hold(std::exchange(exception, nullptr));
    const Value previous = std::exchange(current.value, Value::Ref(worker->thread));
    struct Reset {
      Runtime& vm;
      Worker& worker;
      Field& current;
      const Field& native_peer;
      Value previous;
      Object* previous_exception;
      ~Reset() {
        if (worker.finished) worker.thread->fields[native_peer.slot] = Value::Long(0);
        current.value = previous;
        vm.exception = previous_exception;
      }
    } reset{*this, *worker, current, native_peer, previous, previous_exception};
    WorkerTurn turn(*this, *worker, dispatch, locked_caller_permit, deadline, cpu_timed);
    worker->monitor = nullptr;
    worker->wake_order = 0;
    try {
      try {
        if (!worker->frames.empty()) {
          if (std::exchange(worker->interrupted, false)) {
            const auto& flag = linker.FindField(thread, "interrupted", "Z", false);
            worker->thread->fields[flag.slot] = {};
            exception = MakeException("Ljava/lang/InterruptedException;", {});
          }
          ResumeSuspendedLoop(worker->frames, /*dex_caller=*/true);
        } else {
          auto* runnable = worker->thread;
          auto& run = linker.VirtualMethod(*runnable->type, default_run);
          if (&run == &default_run) {
            const auto& target = linker.FindField(thread, "target", "Ljava/lang/Runnable;", false);
            if (auto* task = runnable->fields[target.slot].ref()) {
              auto& task_run = linker.FindMethod(*task->type, "run", "()V", false);
              Invoke<true>(linker.VirtualMethod(*task->type, task_run), task, {});
            }
          } else {
            Invoke<true>(run, runnable, {});
          }
        }
        if (dex_exit == DexExit::WorkerSuspended) {
          dex_exit = DexExit::Returned;
          worker->ApplySuspension();
          continue;
        }
        PropagateDexExit();
      } catch (const ManagedException&) {
        if (!worker->uncaught) {
          worker->uncaught = std::exchange(exception, nullptr);
          try {
            auto* handler = roots.Hold(CallVirtual(*this, worker->thread, "getUncaughtExceptionHandler",
                "()Ljava/lang/Thread$UncaughtExceptionHandler;").ref());
            if (handler) {
              const Value args[]{Value::Ref(worker->thread), Value::Ref(worker->uncaught)};
              CallVirtual(*this, handler, "uncaughtException", "(Ljava/lang/Thread;Ljava/lang/Throwable;)V", args);
              worker->finished = true;
              continue;
            }
          } catch (const ManagedException&) {
            // An uncaught-exception handler cannot throw into another guest thread.
          }
        }
        exception = worker->uncaught;
        std::fprintf(stderr, "Uncaught guest worker exception: %s\n", ExceptionSummary().c_str());
      }
      worker->finished = true;
    } catch (const WorkerSuspended&) {
      worker->ApplySuspension();
    } catch (...) {
      worker->finished = true;
      throw;
    }
  }
}

std::optional<std::chrono::steady_clock::time_point> Runtime::RunReadyNativeThreads(
    NativeWorkerMode mode, std::chrono::milliseconds budget, bool allow_callbacks) {
  if (!guest_native) return std::nullopt;
#ifdef __EMSCRIPTEN__
  if (options.browser_worker_scheduling && mode == NativeWorkerMode::ManagedWait)
    budget = std::min(budget, kManagedWaitSlice);
#endif
  return RunNativeWorkers(budget, allow_callbacks, mode);
}

std::optional<std::chrono::steady_clock::time_point> Runtime::RunNativeWorkers(
    std::chrono::milliseconds budget, bool allow_callbacks, NativeWorkerMode mode) {
  const auto next = guest_native->RunReadyThreads(budget, allow_callbacks, mode);
  CheckProcessExit();
  return next;
}

Value Runtime::DispatchMainMessage(Object& looper, Value now) {
  using Clock = std::chrono::steady_clock;
  if (foreground_message_deadline) {
    const auto current = Clock::now();
    if (*foreground_message_deadline == Clock::time_point::min()) {
      foreground_message_deadline = current + std::chrono::milliseconds(8);
    } else if (current >= *foreground_message_deadline) {
      return Value::Int(0);
    }
  }
  if (loop_dispatch) Fail("Ljava/lang/IllegalStateException;", "Main Looper dispatch is already active");
  const LoopDispatch dispatch{active_trace, call_depth};
  loop_dispatch = &dispatch;
  struct Reset {
    Runtime& runtime;
    ~Reset() {
      runtime.loop_dispatch = nullptr;
      runtime.unwinding_main_wait = false;
    }
  } reset{*this};
  const auto finish_dispatch = [&](Value result) {
    if (dex_exit == DexExit::ForegroundPaused) {
      dex_exit = DexExit::Returned;
      return Value::Int(0);
    }
    if (dex_exit == DexExit::LoopSuspended) {
      dex_exit = DexExit::Returned;
      suspended_loops.push_back(std::move(pending_loop_frames));
      return Value::Int(1);
    }
    PropagateDexExit();
    return result;
  };
  try {
    try {
      if (suspended_main_dispatch) {
        auto& wait = *suspended_main_dispatch;
        if ((!wait.ready && Clock::now() < wait.deadline) || (wait.monitor && wait.monitor->monitor_depth))
          return Value::Int(0);
        RootScope roots(*this, {}, wait.thread);
        roots.Hold(wait.monitor);
        for (const auto& frame : wait.frames) {
          for (const auto& value : frame.slots) {
            if (auto* object = value.ref()) roots.Hold(object);
          }
          for (Value monitor : frame.monitors) roots.Hold(monitor);
          roots.Hold(frame.method_monitor);
          roots.Hold(frame.constructed_result);
        }
        if (wait.depth) {
          wait.monitor->monitor_owner = wait.thread;
          wait.monitor->monitor_depth = wait.depth;
          const auto& flag = linker.FindField(*current_thread_field->owner, "interrupted", "Z", false);
          if (std::exchange(wait.thread->fields[flag.slot], {}).i())
            exception = MakeException("Ljava/lang/InterruptedException;", {});
        }
        auto frames = std::move(wait.frames);
        suspended_main_dispatch.reset();
        return finish_dispatch(ResumeSuspendedLoop(frames, /*dex_caller=*/true));
      }
      auto& method = linker.FindMethod(*looper.type, "loopOnce", "(Landroid/os/Looper;JI)Z", true);
      return finish_dispatch(Invoke<true>(method, nullptr, std::array{Value::Ref(&looper), now, Value::Int(-1)}));
    } catch (const ManagedException&) {
      // Feed the failure to the innermost suspended Looper.loop invocation first.
      while (!suspended_loops.empty()) {
        try {
          const Value result = ResumeSuspendedLoop(suspended_loops.back());
          suspended_loops.pop_back();
          return result;
        } catch (const ManagedException&) {
          suspended_loops.pop_back();
        } catch (const ForegroundDispatchPaused&) {
          suspended_loops.pop_back();
          throw;
        } catch (const LoopSuspended&) {
          suspended_loops.pop_back();
          throw;
        }
      }
      throw;
    }
  } catch (const LoopSuspended&) {
    suspended_loops.push_back(std::move(pending_loop_frames));
    return Value::Int(1);
  } catch (const ForegroundDispatchPaused&) {
    // Let dispatchDueMessages restore the Looper and thread before yielding the frame.
    return Value::Int(0);
  }
}

Object* Runtime::AllocateUninitialized(Class& type) {
  const std::string_view name = type.descriptor;
  const bool mirror = name == "Ljava/lang/Class;" || name == "Ljava/lang/reflect/Constructor;" ||
      name == "Ljava/lang/reflect/Field;" || name == "Ljava/lang/reflect/Method;";
  if (mirror || type.IsArray() || type.IsPrimitive() || (type.flags & (art::kAccInterface | art::kAccAbstract))) {
    Fail("Ljava/lang/InstantiationException;", type.descriptor);
  }
  linker.Initialize(type);
  return heap.Allocate(*this, type);
}

Object* Runtime::NewObject(Class& cls, Method& constructor, std::span<const Value> args,
                          bool reflected_constructor) {
  RootScope pinned(*this, args);
  linker.Initialize(cls);
  if ((cls.flags & (art::kAccInterface | art::kAccAbstract)) != 0 || cls.IsArray() || cls.IsPrimitive()) {
    Fail("Ljava/lang/InstantiationError;", cls.descriptor);
  }
  Object* object = pinned.Hold(heap.Allocate(*this, cls));
  std::optional<ScopedReflectionCall> reflect;
  if (reflected_constructor) reflect.emplace(*this, 'L', nullptr, object);
  Invoke(constructor, object, args);
  return object;
}

Object* Runtime::NewArray(Class& cls, int32_t length) {
  if (!cls.IsArray()) Fail("Ljava/lang/VerifyError;", cls.descriptor);
  if (length < 0) Fail("Ljava/lang/NegativeArraySizeException;", std::to_string(length));
  try {
    Object* array = heap.Allocate(*this, cls);
    for (;;) {
      try {
        array->AllocateArrayElements(length);
        return array;
      } catch (const std::bad_alloc&) {
        RootScope pinned(*this, {}, array);
        if (!heap.RecoverAllocation(*this)) throw;
      }
    }
  } catch (const std::bad_alloc&) {
    Fail("Ljava/lang/OutOfMemoryError;");
  }
}

Object* Runtime::NewString(std::u16string text) {
  if (!string_class) string_class = &linker.Resolve("Ljava/lang/String;");
  Object* string = heap.Allocate(*this, *string_class);
  string->SetText(std::move(text));
  return string;
}

Object* Runtime::Intern(Object* string) {
  // Unordered-map key addresses remain stable across rehashes. Link any
  // additional keys for this object so sweep only visits dead strings.
  auto [it, inserted] = interned.try_emplace(string->text, InternedString{string, string->interned_key});
  if (inserted) string->interned_key = &it->first;
  return it->second.object;
}

Object* Runtime::InternLiteral(std::u16string text) {
  const auto it = interned.find(text);
  Object* string = it == interned.end() ? Intern(NewString(std::move(text))) : it->second.object;
  if (!string->dex_literal) {
    dex_literals.push_back(string);
    string->dex_literal = true;
  }
  return string;
}

Object* Runtime::ClassObject(Class& cls) {
  if (!cls.mirror) {
    linker.SetClassRoot(cls, cls.mirror, heap.Allocate(*this, linker.Resolve("Ljava/lang/Class;")));
    cls.mirror->represented_class = &cls;
  }
  return cls.mirror;
}

Object* Runtime::NewReflectedMethod(Method& method, uint64_t guest_address) {
  auto& type = linker.Resolve(method.name == "<init>" ? "Ljava/lang/reflect/Constructor;"
                                                      : "Ljava/lang/reflect/Method;");
  RootScope roots(*this);
  auto* mirror = roots.Hold(heap.Allocate(*this, type));
  mirror->reflected_method = &method;
  if (auto* executable = type.super; executable && executable->descriptor == "Ljava/lang/reflect/Executable;") {
    const auto store = [&](std::string_view name, std::string_view signature, Value value) {
      mirror->SetField(executable->fields.at(MemberKey(name, signature)).slot, value);
    };
    store("artMethod", "J", Value::Long(guest_address));
    store("accessFlags", "I", Value::Int(method.flags));
    store("dexMethodIndex", "I", Value::Int(method.index));
    const auto declaring = Value::Ref(ClassObject(*method.owner));
    store("declaringClass", "Ljava/lang/Class;", declaring);
    store("declaringClassOfOverriddenMethod", "Ljava/lang/Class;", declaring);
  }
  return mirror;
}

DirectBufferMemory* Runtime::DirectArray(const Object& array) const {
  if (!direct_arrays) return nullptr;
  const auto found = direct_arrays->find(&array);
  return found == direct_arrays->end() ? nullptr : found->second.get();
}

namespace {

void CheckArrayIndex(Runtime& vm, const Object& array, int32_t index, size_t length) {
  if (!array.type->IsArray()) vm.Fail("Ljava/lang/VerifyError;", "Expected an array");
  if (index < 0 || static_cast<size_t>(index) >= length)
    vm.Fail("Ljava/lang/ArrayIndexOutOfBoundsException;", std::to_string(index));
}

void CheckPrimitiveRegion(Runtime& vm, const Object& array, size_t offset, size_t length) {
  if (!array.type->IsPrimitiveArray()) vm.Fail("Ljava/lang/VerifyError;", "Expected a primitive array");
  const auto size = array.ArrayLength() << array.type->primitive_array_shift;
  if (offset > size || length > size - offset) vm.Fail("Ljava/lang/ArrayIndexOutOfBoundsException;");
}

class OwnedDirectMemory final : public DirectBufferMemory {
 public:
  explicit OwnedDirectMemory(size_t size) : DirectBufferMemory(size), bytes_(std::max(size, size_t{1})) {}

  bool Read(size_t offset, std::span<uint8_t> bytes) const override {
    std::copy_n(bytes_.begin() + offset, bytes.size(), bytes.begin());
    return true;
  }

  bool Write(size_t offset, std::span<const uint8_t> bytes) override {
    std::ranges::copy(bytes, bytes_.begin() + offset);
    return true;
  }
  uint64_t Address() const override { return reinterpret_cast<uintptr_t>(bytes_.data()); }

 private:
  std::vector<uint8_t> bytes_;
};

}  // namespace

Object* Runtime::NewNonMovableArray(Class& cls, int32_t length) {
  if (length < 0) Fail("Ljava/lang/NegativeArraySizeException;", std::to_string(length));
  if (!cls.IsPrimitiveArray()) return NewArray(cls, length);
  const auto width = PrimitiveWidth(cls.component->kind);
  if (static_cast<size_t>(length) > SIZE_MAX / width) Fail("Ljava/lang/OutOfMemoryError;");
  const size_t bytes = static_cast<size_t>(length) * width;
  RootScope roots(*this);
  auto* array = roots.Hold(heap.Allocate(*this, cls));
  try {
    auto* libraries = NativeLibraries();
    auto memory = libraries ? libraries->AllocateMemory(bytes) : std::make_unique<OwnedDirectMemory>(bytes);
    if (!memory) Fail("Ljava/lang/OutOfMemoryError;");
    GetDirectArrays().emplace(array, std::move(memory));
    array->has_native_resources = true;
    array->jit_elements_len = length;
  } catch (const std::bad_alloc&) {
    Fail("Ljava/lang/OutOfMemoryError;");
  }
  return array;
}

Value Runtime::ArrayElement(const Object& array, int32_t index) {
  CheckArrayIndex(*this, array, index, array.ArrayLength());
  if (array.HasArrayData()) return array.GetArrayElement(index);
  const auto type = array.type->component->kind;
  const auto width = PrimitiveWidth(type);
  uint64_t bits = 0;
  ReadPrimitiveArray(array, static_cast<size_t>(index) * width, {reinterpret_cast<uint8_t*>(&bits), width});
  return Normalize(Value::Bits(bits), type);
}

void Runtime::StoreArrayElement(Object& array, int32_t index, Value value) {
  CheckArrayIndex(*this, array, index, array.ArrayLength());
  if (!array.HasArrayData()) {
    const auto type = array.type->component->kind;
    const auto width = PrimitiveWidth(type);
    const auto bits = Normalize(value, type).bits();
    WritePrimitiveArray(array, static_cast<size_t>(index) * width, {reinterpret_cast<const uint8_t*>(&bits), width});
    return;
  }
  Class& component = *array.type->component;
  if (!component.IsPrimitive() && value.ref() && !linker.IsAssignable(component, *value.ref()->type)) {
    Fail("Ljava/lang/ArrayStoreException;", value.ref()->type->descriptor);
  }
  array.SetArrayElement(index, value);
}

void Runtime::ReadPrimitiveArray(const Object& array, size_t byte_offset, std::span<uint8_t> bytes) {
  if (bytes.empty()) return;
  CheckPrimitiveRegion(*this, array, byte_offset, bytes.size());
  if (array.HasArrayData()) {
    std::memcpy(bytes.data(), array.PrimitiveArrayBytes().subspan(byte_offset, bytes.size()).data(), bytes.size());
    return;
  }
  const auto* memory = DirectArray(array);
  if (!memory || !memory->Read(byte_offset, bytes))
    Fail("Ljava/lang/IllegalStateException;", "Array backing memory");
  if (array.type->component->kind == 'Z') {
    for (auto& byte : bytes) byte &= 1;
  }
}

void Runtime::WritePrimitiveArray(Object& array, size_t byte_offset, std::span<const uint8_t> bytes) {
  if (bytes.empty()) return;
  CheckPrimitiveRegion(*this, array, byte_offset, bytes.size());
  const bool boolean = array.type->component->kind == 'Z';
  if (array.HasArrayData()) {
    auto destination = array.PrimitiveArrayBytes().subspan(byte_offset, bytes.size());
    std::memcpy(destination.data(), bytes.data(), bytes.size());
    if (boolean) {
      for (auto& byte : destination) byte &= 1;
    }
    return;
  }
  auto* memory = DirectArray(array);
  if (!memory) Fail("Ljava/lang/IllegalStateException;", "Array backing memory");
  if (boolean && std::ranges::any_of(bytes, [](uint8_t byte) { return byte > 1; })) {
    for (size_t i = 0; i < bytes.size(); ++i) {
      const uint8_t value = bytes[i] & 1;
      if (!memory->Write(byte_offset + i, {&value, 1}))
        Fail("Ljava/lang/IllegalStateException;", "Array backing memory");
    }
  } else if (!memory->Write(byte_offset, bytes)) {
    Fail("Ljava/lang/IllegalStateException;", "Array backing memory");
  }
}

void Runtime::CopyArrayElements(Object& to, size_t dst, const Object& from, size_t src, size_t count) {
  if (count == 0) return;
  if (!from.type->IsArray() || !to.type->IsArray() ||
      ((from.type->IsPrimitiveArray() || to.type->IsPrimitiveArray()) && from.type != to.type))
    Fail("Ljava/lang/ArrayStoreException;");
  if (!from.type->IsPrimitiveArray()) {
    const auto source = from.ReferenceArray().subspan(src, count);
    if (linker.IsAssignable(*to.type, *from.type)) {
      to.CopyReferenceElements(dst, source);
    } else {
      for (auto* value : source) StoreArrayElement(to, dst++, Value::Ref(value));
    }
    return;
  }
  const auto shift = from.type->primitive_array_shift;
  if (from.HasArrayData()) {
    const auto source = from.PrimitiveArrayBytes().subspan(src << shift, count << shift);
    if (to.HasArrayData())
      std::memmove(to.PrimitiveArrayBytes().data() + (dst << shift), source.data(), source.size());
    else
      WritePrimitiveArray(to, dst << shift, source);
  } else if (to.HasArrayData()) {
    ReadPrimitiveArray(from, src << shift, to.PrimitiveArrayBytes().subspan(dst << shift, count << shift));
  } else {
    const bool backwards = &from == &to && dst > src;
    for (size_t i = 0; i < count; ++i) {
      const auto offset = backwards ? count - i - 1 : i;
      StoreArrayElement(to, dst + offset, ArrayElement(from, src + offset));
    }
  }
}

Object* Runtime::NewDirectBuffer(int32_t capacity, std::unique_ptr<DirectBufferMemory> memory) {
  if (capacity < 0) Fail("Ljava/lang/IllegalArgumentException;", "Negative direct buffer capacity");
  if (!linker.HasClass("Ljava/nio/HeapByteBuffer;")) Fail("Ljava/lang/UnsupportedOperationException;", "Direct buffer");
  if (!memory) memory = std::make_unique<OwnedDirectMemory>(capacity);
  if (memory->size > INT32_MAX) Fail("Ljava/lang/IllegalArgumentException;", "Invalid direct buffer size");
  RootScope roots(*this);
  auto* array = roots.Hold(heap.Allocate(*this, linker.Resolve("[B")));
  array->jit_elements_len = memory->size;
  GetDirectArrays().emplace(array, std::move(memory));
  array->has_native_resources = true;
  auto& cls = linker.Resolve("Ljava/nio/HeapByteBuffer;");
  auto& ctor = linker.FindMethod(cls, "<init>", "([BI)V", false);
  const Value args[]{Value::Ref(array), Value::Int(capacity)};
  return NewObject(cls, ctor, args);
}

std::optional<DirectBufferView> Runtime::DirectBuffer(Object* buffer) {
  if (!direct_arrays || !buffer || buffer->type->descriptor != "Ljava/nio/HeapByteBuffer;")
    return std::nullopt;
  const auto field = [&](std::string_view name, std::string_view descriptor) {
    return buffer->fields[linker.FindField(*buffer->type, name, descriptor, false).slot];
  };
  const auto backing = direct_arrays->find(field("hb", "[B").ref());
  if (backing == direct_arrays->end()) return std::nullopt;
  const int32_t offset = field("offset", "I").i(), capacity = field("capacity", "I").i();
  if (offset < 0 || capacity < 0 || uint64_t{uint32_t(offset)} + uint32_t(capacity) > backing->second->size)
    Fail("Ljava/lang/IllegalArgumentException;", "Invalid direct buffer view");
  return DirectBufferView{&backing->second, static_cast<size_t>(offset), capacity};
}

Object* Runtime::MakeException(std::string_view type, std::string_view message) {
  Object* object = heap.Allocate(*this, linker.Resolve(type));
  object->SetText(DecodeUtf8(message));
  return object;
}

void Runtime::CaptureThrowableStack(Object& throwable) {
  if (!options.capture_exception_stack || !active_trace) return;
  auto* first = active_trace;
  while (first && first->method->name == "<init>") first = first->caller;
  auto stack = std::make_unique<std::vector<Object::TraceFrame>>();
  if (first) stack->reserve(first->depth);
  for (auto* frame = first; frame; frame = frame->caller) stack->push_back({frame->method, *frame->dex_pc});
  throwable.exception_stack = std::move(stack);
  throwable.stack_at_construction = true;
}

void Runtime::AppendExceptionFrame(const Method& method, uint32_t pc) {
  if (!exception) return;
  if (!exception->exception_stack) {
    exception->exception_stack = std::make_unique<std::vector<Object::TraceFrame>>();
  }
  exception->exception_stack->push_back({&method, pc});
}

void Runtime::Fail(std::string_view type, std::string_view message, Object* cause) {
  RootScope pinned(*this, {}, cause);
  exception = MakeException(type, message);
  exception->payload = Value::Ref(cause);
  throw ManagedException{};
}

Value Runtime::SetDexException(std::string_view type, std::string_view message) {
  exception = MakeException(type, message);
  dex_exit = DexExit::Exception;
  return {};
}

void Runtime::SetDexException(Object* object) {
  Object& thrown = NonNull(object);
  if (!linker.IsAssignable(linker.Resolve("Ljava/lang/Throwable;"), *thrown.type)) {
    Fail("Ljava/lang/VerifyError;", "Expected a Throwable");
  }
  if (thrown.stack_at_construction) {
    thrown.exception_stack.reset();
    thrown.stack_at_construction = false;
  }
  exception = &thrown;
  dex_exit = DexExit::Exception;
}

void Runtime::Throw(Object* object) {
  SetDexException(object);
  ThrowDexExit();
}

void Runtime::ThrowDexExit() {
  switch (std::exchange(dex_exit, DexExit::Returned)) {
    case DexExit::Exception: throw ManagedException{};
    case DexExit::WorkerSuspended: throw WorkerSuspended{};
    case DexExit::ForegroundPaused: throw ForegroundDispatchPaused{};
    case DexExit::LoopSuspended: throw LoopSuspended{};
    case DexExit::Returned: std::unreachable();
  }
}

std::string Runtime::ExceptionSummary() const {
  return DescribeException(exception);
}

std::string Runtime::DescribeException(const Object* thrown) {
  std::string description;
  std::unordered_set<const Object*> seen;
  for (const Object* current = thrown; current && seen.insert(current).second;
       current = current->payload.ref()) {
    if (!description.empty()) description += " caused by ";
    description += current->type->descriptor;
    if (!current->text.empty()) description += ": " + EncodeUtf8(current->text, false);
  }
  return description;
}

std::vector<std::string> Runtime::ExceptionStackTrace() const {
  std::vector<std::string> trace;
  std::unordered_set<const Object*> seen;
  for (const Object* current = exception; current && seen.insert(current).second;
       current = current->payload.ref()) {
    if (!current->exception_stack || current->exception_stack->empty()) continue;
    if (current != exception) trace.push_back("Caused by " + current->type->descriptor);
    for (const auto& [method, pc] : *current->exception_stack) {
      trace.push_back(method->QualifiedName() + " @ dex pc " + std::to_string(pc));
    }
  }
  return trace;
}

Vm::Vm(Options options) : runtime_(std::make_unique<Runtime>(std::move(options))) {}

#ifdef __EMSCRIPTEN__
void Vm::SetWaitingWorkerFramePump(std::function<bool()> pending, std::function<void()> draw) {
  runtime_->waiting_worker_frame_pending = std::move(pending);
  runtime_->waiting_worker_frame_draw = std::move(draw);
}
#endif
Vm::~Vm() = default;

void Vm::LoadDexFile(const std::string& path) {
  runtime_->linker.LoadDexFile(path, false);
}

void Vm::LoadDexFile(std::string location, std::vector<uint8_t> bytes) {
  runtime_->linker.LoadDexFile(std::move(location), std::move(bytes));
}

void Vm::LoadDexArchive(std::string location, std::span<const uint8_t> bytes) {
  runtime_->linker.LoadDexArchive(std::move(location), bytes);
}

void Vm::LoadFallbackDexFile(const std::string& path) {
  runtime_->linker.LoadDexFile(path, true);
}

void Vm::LoadFallbackDexFile(std::string location, std::vector<uint8_t> bytes) {
  runtime_->linker.LoadDexFile(std::move(location), std::move(bytes), true);
}

void Vm::LoadApkDexFiles(const std::string& apk_path, bool fallback) {
  runtime_->linker.LoadApkDexFiles(apk_path, fallback);
}
DexStats Vm::GetDexStats() const { return runtime_->linker.GetDexStats(); }
Tier1Stats Vm::GetTier1Stats() const { return runtime_->tier1; }

#ifdef __EMSCRIPTEN__
void Vm::FlushDexWasmCache() { runtime_->FlushDexWasmCache(); }
#endif
std::string Vm::DexLocation(std::string_view descriptor) const {
  return runtime_->linker.DexLocation(descriptor);
}

void Vm::RegisterResourceNatives() { runtime_->jni->RegisterResources(); }
void Vm::AddNativeAdapter(void* function, NativeThunk adapter) {
  runtime_->jni->RegisterAdapter(function, adapter);
}
JNIEnv* Vm::JniEnv() { return runtime_->jni->Env(); }

void Vm::SetGuestNativeSource(GuestNativeFactory factory, std::shared_ptr<const void> source) {
  if (runtime_->guest_native_factory) throw std::logic_error("Native APK source is already set");
  runtime_->guest_native_factory = factory;
  runtime_->guest_native_source = std::move(source);
}

void Vm::SetSystemProperty(std::string_view name, std::string_view value) {
  runtime_->system_properties.insert_or_assign(std::string(name), std::string(value));
  constexpr auto system = "Ljava/lang/System;";
  if (runtime_->linker.FindLinkedClass(system)) {
    auto& type = runtime_->linker.Resolve(system);
    if (auto* table = runtime_->linker.FindField(type, "props", "Ljava/util/Properties;", true).value.ref()) {
      RootScope roots(*runtime_);
      const Value args[]{roots.Hold(StringValue(*runtime_, name)), roots.Hold(StringValue(*runtime_, value))};
      CallVirtual(table, "setProperty", "(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/Object;", args);
    }
  }
}

void Vm::SetAndroidTargetSdkVersion(uint32_t version) { runtime_->target_sdk_version = version; }

GuestNativeStats Vm::GetGuestNativeStats() const {
  return runtime_->guest_native ? runtime_->guest_native->Stats() : GuestNativeStats{};
}

std::vector<GuestNativeImage> Vm::GetGuestNativeImages() const {
  return runtime_->guest_native ? runtime_->guest_native->Images() : std::vector<GuestNativeImage>{};
}

std::string Vm::GuestNativeProcessMaps() const {
  return runtime_->guest_native ? runtime_->guest_native->ProcessMaps() : std::string{};
}

void Vm::SetGuestLibraryObserver(std::function<void(std::string_view)> observer) {
  runtime_->guest_library_observer = std::move(observer);
}

void Vm::ReleaseGuestNativeSource() noexcept { runtime_->ReleaseGuestNativeSource(); }

Value Vm::CallStatic(std::string_view owner, std::string_view name, std::string_view signature,
                     std::span<const Value> args) {
  ClassLinker& linker = runtime_->linker;
  auto& method = linker.FindMethod(linker.Resolve(owner), name, signature, true);
  return runtime_->Invoke(method, nullptr, args);
}

Value Vm::CallVirtual(Object* receiver, std::string_view name, std::string_view signature,
                      std::span<const Value> args) {
  ClassLinker& linker = runtime_->linker;
  Class& type = *runtime_->NonNull(receiver).type;
  return runtime_->Invoke(linker.VirtualMethod(type, linker.FindMethod(type, name, signature, false)),
                          receiver, args);
}

Value Vm::ReadField(Object* receiver, std::string_view name, std::string_view descriptor) {
  auto& object = runtime_->NonNull(receiver);
  const auto& field = runtime_->linker.FindField(*object.type, name, descriptor, false);
  return object.fields[field.slot];
}

Value Vm::ReadStaticField(std::string_view owner, std::string_view name, std::string_view descriptor) {
  auto& linker = runtime_->linker;
  const auto& field = linker.FindField(linker.Resolve(owner), name, descriptor, true, /*expose_static=*/false);
  linker.Initialize(*field.owner);
  return field.value;
}

Object* Vm::NewObject(std::string_view type, std::string_view constructor,
                      std::span<const Value> args) {
  Class& cls = runtime_->linker.Resolve(type);
  return runtime_->NewObject(cls, runtime_->linker.FindMethod(cls, "<init>", constructor, false), args);
}

Object* Vm::NewString(std::string_view utf8) { return runtime_->NewString(DecodeUtf8(utf8)); }
std::string Vm::StringUtf8(const Object* string) const {
  if (!string || string->type->descriptor != "Ljava/lang/String;") {
    throw std::invalid_argument("Expected a Java string");
  }
  return EncodeUtf8(string->text, false);
}

std::string Vm::ExceptionSummary() const { return runtime_->ExceptionSummary(); }
std::vector<std::string> Vm::ExceptionStackTrace() const { return runtime_->ExceptionStackTrace(); }
void Vm::ClearException() { runtime_->exception = nullptr; }

void Vm::RunShutdownHooks() {
  auto& cls = runtime_->linker.Resolve("Ljava/lang/Runtime;");
  if (cls.init_state != InitState::Initialized) return;
  auto* runtime = runtime_->linker.FindField(cls, "currentRuntime", cls.descriptor, true).value.ref();
  runtime_->Invoke(runtime_->linker.FindMethod(cls, "runShutdownHooks", "()V", false), runtime, {});
}
void Vm::RunReadyThreads() {
  runtime_->RunReadyNativeThreads();
  runtime_->RunReadyThreads();
}
void Vm::BeginForegroundWork([[maybe_unused]] bool bound_dex_wasm) {
  using Clock = std::chrono::steady_clock;
  runtime_->foreground_message_deadline = Clock::time_point::min();
#ifdef __EMSCRIPTEN__
  // Hot methods can still promote on the drawing turn. Compilation beyond
  // this time slice is picked up by the regular pump between frames.
  if (bound_dex_wasm) runtime_->foreground_jit_deadline = Clock::now() + std::chrono::milliseconds(3);
#endif
}
void Vm::EndForegroundWork() {
  runtime_->foreground_message_deadline.reset();
#ifdef __EMSCRIPTEN__
  runtime_->FlushDexWasm();
  runtime_->foreground_jit_deadline = std::chrono::steady_clock::time_point::max();
#endif
}
bool Vm::MainThreadWaiting() const { return runtime_->suspended_main_dispatch.has_value(); }
bool Vm::MainDispatchReady() const {
  const auto& wait = runtime_->suspended_main_dispatch;
  return !wait || ((wait->ready || std::chrono::steady_clock::now() >= wait->deadline) &&
                   (!wait->monitor || !wait->monitor->monitor_depth));
}
std::optional<std::chrono::steady_clock::time_point> Vm::PumpNativeWorkers(std::chrono::milliseconds budget) {
  return runtime_->RunReadyNativeThreads(NativeWorkerMode::All, budget);
}
bool Vm::PumpNativeDeadlineWorkers(std::chrono::milliseconds budget) {
  return runtime_->guest_native &&
      runtime_->RunNativeWorkers(budget, true, NativeWorkerMode::ForegroundDeadline).has_value();
}
std::optional<std::chrono::steady_clock::time_point> Vm::PumpManagedWorkers(
    std::chrono::milliseconds budget) {
  const auto& suspended = runtime_->suspended_main_dispatch;
  const auto* awaited = suspended && suspended->monitor && suspended->monitor->monitor_depth
      ? suspended->monitor : nullptr;
  const auto* dependency = suspended && !suspended->ready ? suspended->dependency : nullptr;
#ifdef __EMSCRIPTEN__
  constexpr bool cpu_timed = false;
  runtime_->FlushDexWasm();
#else
  // Leave guest timer deadlines on the wall clock. Host preemption should
  // consume neither side of the foreground turn's native and Java budgets.
  const bool cpu_timed = runtime_->guest_native != nullptr;
#endif
  runtime_->RunReadyThreads(nullptr, nullptr, awaited, ManagedTurnTime(cpu_timed) + budget, dependency, cpu_timed);
  return NextManagedWorkerWakeup();
}
std::optional<std::chrono::steady_clock::time_point> Vm::NextManagedWorkerWakeup() const {
  return runtime_->NextThreadWakeup();
}
void Vm::SetHostAddressLookup(HostAddressLookup lookup) { runtime_->host_address_lookup = lookup; }
void Vm::SetHostStreamSockets(const HostStreamSockets& sockets) { runtime_->host_stream_sockets = sockets; }
GcStats Vm::Collect() { return runtime_->heap.Collect(*runtime_); }
void Vm::CollectIfNeeded() { runtime_->heap.CollectIfNeeded(*runtime_); }
GcStats Vm::HeapStats() const { return runtime_->heap.Stats(); }
MethodStats Vm::GetMethodStats(std::string_view owner, std::string_view name, std::string_view signature) {
  return runtime_->linker.FindMethod(runtime_->linker.Resolve(owner), name, signature, true).ReportStats();
}
MethodStats Vm::GetInstanceMethodStats(std::string_view owner, std::string_view name,
                                       std::string_view signature) {
  return runtime_->linker.FindMethod(runtime_->linker.Resolve(owner), name, signature, false).ReportStats();
}
MethodStats Vm::GetLinkedVirtualMethodStats(std::string_view owner, std::string_view name,
                                            std::string_view signature) const {
  const auto* cls = runtime_->linker.FindLinkedClass(owner);
  if (!cls) return {};
  const auto* method = cls->FindVirtual(MemberKey(name, signature));
  return method ? method->ReportStats() : MethodStats{};
}
MethodStats Vm::GetLinkedDeclaredMethodStats(std::string_view owner, std::string_view name,
                                             std::string_view signature) const {
  const auto* cls = runtime_->linker.FindLinkedClass(owner);
  if (!cls) return {};
  const auto method = cls->methods.find(MemberKey(name, signature));
  return method == cls->methods.end() ? MethodStats{} : method->second.ReportStats();
}

MethodStats Method::ReportStats() const {
  auto result = stats;
#ifdef __EMSCRIPTEN__
  const uint64_t direct = DirectJitCalls();
  result.invocations += direct;
  result.tier1_hits += direct;
  result.returned += direct;
#endif
  return result;
}
size_t Vm::InterpretedMethodCount(std::string_view descriptor) const {
  const auto* cls = runtime_->linker.FindLinkedClass(descriptor);
  return cls ? std::ranges::count_if(cls->methods, [](const auto& entry) {
    return entry.second.stats.interpreted != 0;
  }) : 0;
}
size_t Vm::ExecutedOpcodeCount() const { return std::ranges::count(runtime_->executed_opcodes, 1); }
uint64_t Vm::NativeCalls(std::string_view owner) const { return runtime_->jni->Calls(owner); }
bool Vm::HasClass(std::string_view descriptor) const { return runtime_->linker.HasClass(descriptor); }
void Vm::SetGcPaused(bool paused) { runtime_->gc_paused = paused; }
void Vm::SetGcLatencySensitive(bool active) { runtime_->heap.SetLatencySensitive(active); }
void Vm::SetInlineCachesEnabled(bool enabled) { runtime_->inline_caches = enabled; }

ScopedHandleScope::ScopedHandleScope(Vm& vm) : roots_(std::make_unique<RootScope>(*vm.runtime_)) {}
ScopedHandleScope::~ScopedHandleScope() = default;
Object* ScopedHandleScope::Hold(Object* object) { return roots_->Hold(object); }
Value ScopedHandleScope::Hold(Value value) { return roots_->Hold(value); }

}  // namespace wa::interp
