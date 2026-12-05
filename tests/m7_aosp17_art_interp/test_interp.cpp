#include "art_interp.h"
#include "boot.h"
#include "jni_bridge.h"
#include "native_thunk.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <limits>
#include <numbers>
#include <stdexcept>
#include <thread>

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#endif

namespace wa::interp::test {

InstallWasm WasmExecutor();

namespace {

#if defined(__has_feature)
constexpr bool kCheckGcLatency = !__has_feature(thread_sanitizer);
#elif defined(__SANITIZE_THREAD__)
constexpr bool kCheckGcLatency = false;
#else
constexpr bool kCheckGcLatency = true;
#endif

constexpr auto kPackage = "org.wasmandroid.pm.fixture";
constexpr auto kSplit = "feature.metrics";
constexpr auto kProbe = "Lorg/wasmandroid/interp/RuntimeProbe;";
constexpr auto kApkUtils = "Landroid/content/pm/parsing/ApkLiteParseUtils;";
constexpr auto kParsingUtils = "Landroid/content/pm/parsing/FrameworkParsingPackageUtils;";
constexpr auto kParseType = "Landroid/content/pm/parsing/result/ParseTypeImpl;";
constexpr auto kSdkGate = "Landroid/content/pm/parsing/result/ParseInput$DeferredError;";
constexpr auto kAssets = "Landroid/content/res/ApkAssets;";
constexpr auto kManager = "Landroid/content/res/AssetManager;";
constexpr auto kXml = "Landroid/content/res/XmlBlock;";
constexpr auto kStrings = "Landroid/content/res/StringBlock;";
constexpr auto kStringResult = "()Ljava/lang/String;";
constexpr std::array<std::pair<int64_t, int>, 7> kGates{{
    {150776642, 29}, {151163173, 29}, {132742131, 29}, {150232615, 30},
    {0, -1}, {150776642 + (int64_t{1} << 32), -1}, {std::numeric_limits<int64_t>::min(), -1}}};

void Expect(bool condition, std::string_view context) {
  if (!condition) throw std::runtime_error(std::string(context));
}

void Equal(int64_t actual, int64_t expected, std::string_view context) {
  if (actual != expected) {
    throw std::runtime_error(std::string(context) + " expected " + std::to_string(expected) +
                             ", got " + std::to_string(actual));
  }
}

void CheckSandboxedCpuProfile() {
  Vm vm({.sandboxed_files = true});
  constexpr auto kRuntime = "Ljava/lang/Runtime;";
  auto* runtime = vm.CallStatic(kRuntime, "getRuntime", "()Ljava/lang/Runtime;").ref();
  Equal(vm.CallVirtual(runtime, "availableProcessors", "()I").i(), 4, "Android processor count");
  const auto online = vm.ReadGuestFile("/sys/devices/system/cpu/online");
  Expect(online && std::string_view(reinterpret_cast<const char*>(online->data()), online->size()) == "0-3\n",
         "The CPU file agrees with the Java processor count");
}

void CheckAndroidUncaughtExceptionHandler() {
  Vm vm({.system_properties = {{"org.wasmandroid.foreground", "true"}}});
  constexpr auto kThread = "Ljava/lang/Thread;";
  ScopedHandleScope roots(vm);
  auto* thread = roots.Hold(vm.CallStatic(kThread, "currentThread", "()Ljava/lang/Thread;").ref());
  auto* handler = roots.Hold(vm.CallStatic(kThread, "getDefaultUncaughtExceptionHandler",
      "()Ljava/lang/Thread$UncaughtExceptionHandler;").ref());
  Expect(handler, "An Android process installs a handler before app crash reporters start");
  auto* error = roots.Hold(vm.NewObject("Ljava/lang/IllegalStateException;"));
  try {
    vm.CallVirtual(handler, "uncaughtException", "(Ljava/lang/Thread;Ljava/lang/Throwable;)V",
                   std::array{Value::Ref(thread), Value::Ref(error)});
  } catch (const ManagedException&) {
    auto& runtime = JniBridge::From(vm.JniEnv()).Vm();
    Expect(runtime.exception == error, "A chained default handler must report the original exception, got " +
                                       vm.ExceptionSummary());
    vm.ClearException();
    return;
  }
  throw std::runtime_error("The Android process handler swallowed an uncaught exception");
}

void CheckParkPermit(Vm& vm) {
  auto& runtime = JniBridge::From(vm.JniEnv()).Vm();
  Object thread;
  runtime.StartThread(&thread);
  auto& work = runtime.workers.back();
  work.frames.emplace_back();
  const bool consumed_while_runnable = runtime.WakeThread(&thread, false);
  work.parked = true;
  work.due.reset();
  const bool woke_parked_thread = runtime.WakeThread(&thread, false) &&
      work.RunnableAt(std::chrono::steady_clock::now());
  runtime.workers.pop_back();
  Expect(!consumed_while_runnable, "Unpark preserves the permit for a preempted continuation");
  Expect(woke_parked_thread, "Unpark resumes an already parked continuation");
}

void CheckAttachedCallbackWaits(Vm& vm) {
  using Clock = std::chrono::steady_clock;
  auto* env = vm.JniEnv();
  auto& runtime = JniBridge::From(env).Vm();
  Expect(env->PushLocalFrame(8) == JNI_OK, "JNI callback fixture local frame");
  ScopedHandleScope roots(vm);
  const auto type = "Lorg/wasmandroid/interp/ManagedWaitProbe;";
  const auto cls = env->FindClass("org/wasmandroid/interp/ManagedWaitProbe");
  const auto park = env->GetStaticMethodID(cls, "parkAndNotify", "(Ljava/lang/Object;J)I");
  const auto wait = env->GetStaticMethodID(cls, "waitForSignal", "(Ljava/lang/Object;J)I");
  const auto sleep = env->GetStaticMethodID(cls, "sleep", "(Ljava/lang/Object;J)I");
  const auto construct = env->GetStaticMethodID(cls, "reflectivelyConstruct", "(Ljava/lang/Object;J)I");
  auto* lock = roots.Hold(vm.NewObject("Ljava/lang/Object;"));
  auto* first = roots.Hold(vm.NewObject("Ljava/lang/Thread;"));
  auto* second = roots.Hold(vm.NewObject("Ljava/lang/Thread;"));
  const auto lock_ref = JniBridge::From(env).Local(lock);

  struct Trap {
    Clock::time_point due{};
    unsigned signals = 0;
    wa::dbt::ResumableHostCall call{
        {this, 0, [](void* self, uint64_t) { ++static_cast<Trap*>(self)->signals; }},
        [](void* self, Clock::time_point due) { static_cast<Trap*>(self)->due = due; },
        Clock::time_point::max()};
  } a, b;
  const auto invoke = [&](Trap& trap, Object* thread, jmethodID method, jlong duration) -> std::optional<jint> {
    auto& current = runtime.current_thread_field->value;
    struct Restore {
      Runtime& runtime;
      Value& current;
      Value saved;
      ~Restore() { current = saved; --runtime.attached_native_callbacks; }
    } restore{runtime, current, std::exchange(current, Value::Ref(thread))};
    ++runtime.attached_native_callbacks;
    const wa::dbt::ResumableHostCall::Scope scope(&trap.call);
    try {
      const auto result = env->CallStaticIntMethod(cls, method, lock_ref, duration);
      Expect(!env->ExceptionCheck(), vm.ExceptionSummary());
      return result;
    } catch (const wa::dbt::ResumableHostCall::Parked&) {
      Expect(!env->ExceptionCheck(), "Suspension must leave the JNI exception state clear");
      return std::nullopt;
    }
  };

  Expect(!invoke(a, first, park, 0) && a.due == Clock::time_point::max(), "Attached park yields its JNI trap");
  Expect(!invoke(b, second, wait, 0) && !lock->monitor_depth, "Object.wait releases both monitor acquisitions");
  Expect(runtime.attached_workers.size() == 2 && !vm.NextManagedWorkerWakeup(),
         "Waiting JNI callbacks do not occupy the managed pump");
  vm.Collect();
  vm.CallStatic(type, "startUnparker", "(Ljava/lang/Thread;)V", std::array{Value::Ref(first)});
  vm.PumpManagedWorkers(std::chrono::milliseconds(20));
  Equal(a.signals, 1, "A cooperative Java producer wakes the parked native trap");
  Equal(invoke(a, first, park, 0).value_or(-1), 19, "The first JNI callback continues after park");
  Equal(b.signals, 1, "Its notify wakes the second native trap after monitor exit");
  Equal(invoke(b, second, wait, 0).value_or(-1), 23, "Object.wait reacquires the recursive monitor");
  Expect(!lock->monitor_depth, "The resumed synchronized blocks release their monitor");

  Expect(!invoke(b, second, wait, 12), "Timed Object.wait suspends its JNI trap");
  const auto timer = b.due;
  runtime.EnterMonitor(*lock, std::nullopt);
  std::this_thread::sleep_until(timer);
  Expect(!invoke(b, second, wait, 12) && b.due == Clock::time_point::max(),
         "An expired wait parks again while the monitor is held");
  runtime.ExitMonitor(*lock);
  Equal(b.signals, 2, "Monitor exit releases the timed-out waiter");
  Equal(invoke(b, second, wait, 12).value_or(-1), 23, "Timed Object.wait resumes without a notify");

  Expect(!invoke(b, second, wait, 12), "A second timed wait suspends its JNI trap");
  // The JNI bridge can hold and release a monitor without a Java owner.
  lock->monitor_depth = 1;
  std::this_thread::sleep_until(b.due);
  Expect(!invoke(b, second, wait, 12) && b.due != Clock::time_point::max(),
         "A monitor held by JNI retains a wake deadline");
  lock->monitor_depth = 0;
  std::this_thread::sleep_until(b.due);
  Equal(invoke(b, second, wait, 12).value_or(-1), 23, "A JNI-only monitor exit releases the timed-out waiter");

  Expect(!invoke(a, first, sleep, 10'000), "Thread.sleep leaves the foreground pump before its timer expires");
  const auto sleep_deadline = a.due;
  Expect(!invoke(a, first, sleep, 10'000) && a.due == sleep_deadline,
         "An early retry preserves the original sleep deadline");
  vm.CallVirtual(first, "interrupt", "()V");
  Equal(a.signals, 2, "Interrupt cancels the native trap's sleep timer");
  Equal(invoke(a, first, sleep, 10'000).value_or(-2), -1, "Sleep throws InterruptedException and clears the flag");
  Expect(!invoke(b, second, construct, 0), "A reflected constructor can park its native trap");
  vm.Collect();
  vm.CallStatic("Lorg/wasmandroid/ui/ThreadContext;", "unpark", "(Ljava/lang/Thread;)V",
                std::array{Value::Ref(second)});
  Equal(invoke(b, second, construct, 0).value_or(-1), 37, "Reflection returns the original constructed instance");
  Equal(vm.ReadStaticField(type, "calls", "I").i(), 6, "A resumed JNI call does not replay its Java entry");
  Expect(runtime.attached_workers.empty() && !runtime.active_worker, "No saved callback remains after return");
  env->PopLocalFrame(nullptr);
  std::puts("JNI callback park, notify, timeout and interrupt verified");
}

void CheckPartitionedGc() {
  constexpr size_t kInterval = 4096;
  constexpr size_t kGraphSize = 256 * 1024;
  constexpr auto kNode = "Lorg/wasmandroid/interp/GcNode;";
  constexpr auto kQueue = "Ljava/lang/ref/ReferenceQueue;";
  Vm vm({.gc_interval = kInterval});
  auto* env = vm.JniEnv();
  auto& jni = JniBridge::From(env);
  auto& runtime = jni.Vm();
  ScopedHandleScope roots(vm);

  vm.SetGcPaused(true);
  auto& node = runtime.linker.Define(kNode, "Ljava/lang/Object;");
  const auto& next = runtime.linker.AddField(node, "next", kNode, false);
  runtime.linker.AddField(node, "held", kNode, true);
  runtime.linker.Resolve(kNode);
  const auto allocate = [&] { return runtime.heap.Allocate(runtime, node); };
  auto* head = roots.Hold(allocate());
  auto* tail = head;
  for (size_t i = 1; i < kGraphSize; ++i) {
    auto* child = allocate();
    tail->SetField(next.slot, Value::Ref(child));
    tail = child;
  }
  tail->SetField(next.slot, Value::Ref(head));
  auto* array = roots.Hold(runtime.NewArray(runtime.linker.Resolve("[Ljava/lang/Object;"), 2));
  auto* native = roots.Hold(allocate());
  auto* map = roots.Hold(vm.NewObject("Ljava/util/HashMap;"));
  auto& queue_type = runtime.linker.Define(kQueue, "Ljava/lang/Object;");
  runtime.linker.AddField(queue_type, "lock", "Ljava/lang/Object;", false);
  auto* queue = roots.Hold(runtime.heap.Allocate(runtime, runtime.linker.Resolve(kQueue)));
  auto& weak_type = runtime.linker.Resolve("Ljava/lang/ref/WeakReference;");
  auto* reference = roots.Hold(runtime.heap.Allocate(runtime, weak_type));
  auto* weak_holder = roots.Hold(runtime.heap.Allocate(runtime, weak_type));
  auto* old_cycle = allocate();
  old_cycle->SetField(next.slot, Value::Ref(old_cycle));
  auto old_local = jni.Local(old_cycle);
  auto old_weak = jni.Weak(old_cycle);
  auto old_resource = std::make_shared<int>(2);
  std::weak_ptr<int> old_native_resource = old_resource;
  jni.RetainNativePeer(old_local, std::move(old_resource));
  const auto initial = vm.Collect();
  env->DeleteLocalRef(old_local);
  vm.SetGcPaused(false);

  std::array<Object*, 7> young;
  for (auto& object : young) object = allocate();
  head->AppendNativeValue(Value::Ref(young[0]));
  const auto node_class = static_cast<jclass>(jni.Local(runtime.ClassObject(node)));
  const auto field_id = env->GetFieldID(node_class, "next", kNode);
  const auto field_value = jni.Local(young[1]);
  env->SetObjectField(jni.Local(tail), field_id, field_value);
  env->DeleteLocalRef(field_value);
  young[1]->SetField(next.slot, Value::Ref(head));
  const auto array_value = jni.Local(young[2]);
  env->SetObjectArrayElement(static_cast<jobjectArray>(jni.Local(array)), 0, array_value);
  env->DeleteLocalRef(array_value);
  const auto static_value = jni.Local(young[6]);
  env->SetStaticObjectField(node_class, env->GetStaticFieldID(node_class, "held", kNode), static_value);
  env->DeleteLocalRef(static_value);
  Expect(!env->ExceptionCheck(), vm.ExceptionSummary());
  native->payload = Value::Ref(young[3]);
  vm.CallVirtual(map, "put", "(Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;",
                 std::array{Value{}, Value::Ref(young[4])});
  auto global = jni.Global(young[5]);
  auto local = jni.Local(allocate());
  auto local_weak = jni.Weak(jni.Read(local));
  std::array<jweak, young.size()> young_weak;
  std::ranges::transform(young, young_weak.begin(), [&](Object* object) { return jni.Weak(object); });
  auto native_peer = jni.Local(allocate());
  auto resource = std::make_shared<int>(1);
  std::weak_ptr<int> native_resource = resource;
  jni.RetainNativePeer(native_peer, std::move(resource));
  auto early_resource = std::make_shared<int>(3);
  const auto* early_address = early_resource.get();
  std::weak_ptr<int> released_resource = early_resource;
  jni.RetainNativePeer(native_peer, std::move(early_resource));
  jni.ReleaseNativePeer(jni.Read(native_peer), early_address);
  Expect(released_resource.expired() && !native_resource.expired(),
         "Explicit release removes only the matching native resource");
  env->DeleteLocalRef(native_peer);

  auto* cycle = allocate();
  auto* peer = allocate();
  cycle->SetField(next.slot, Value::Ref(peer));
  peer->SetField(next.slot, Value::Ref(cycle));
  auto cycle_weak = jni.Weak(cycle);
  reference->SetWeakReferent(cycle);
  reference->SetWeakQueue(queue);
  const auto late_reference = jni.Local(runtime.heap.Allocate(runtime, weak_type));
  jni.Read(late_reference)->SetWeakReferent(cycle);
  jni.Read(late_reference)->SetWeakQueue(queue);
  const auto late_weak = jni.Weak(jni.Read(late_reference));
  const auto weak_target = jni.Local(allocate());
  weak_holder->SetWeakReferent(jni.Read(weak_target));
  auto* temporary = runtime.Intern(runtime.NewString(u"temporary intern"));
  temporary->SetText(u"temporary alias");
  Expect(runtime.Intern(temporary) == temporary, "Intern a second key for one string");
  auto* literal = runtime.InternLiteral(u"rooted DEX literal");
  auto literal_weak = jni.Weak(literal);

  const auto collect_minor = [&] {
    while (!runtime.heap.ShouldCollect(kInterval)) allocate();
    vm.CollectIfNeeded();
    runtime.heap.VerifyRememberedSet();
  };
  runtime.heap.VerifyRememberedSet();
  collect_minor();
  Expect(!jni.Read(cycle_weak) && !reference->weak_referent && reference->weak_enqueued &&
             queue->native_values.size() == 2 && queue->native_values.front().ref() == reference,
         "A minor collection clears and enqueues a weak reference to a young cycle");
  env->DeleteLocalRef(late_reference);
  Expect(!runtime.interned.contains(u"temporary intern") && !runtime.interned.contains(u"temporary alias"),
         "A minor collection removes every weak intern key for a dead string");
  Expect(native_resource.expired(), "A minor collection releases the native peer of a dead young object");
  for (size_t i = 0; i < young.size(); ++i) {
    Expect(jni.Read(young_weak[i]) == young[i], "A minor collection traces old slots and JNI globals");
  }
  Expect(jni.Read(local_weak) == jni.Read(local), "A JNI local keeps a nursery object alive");
  Expect(weak_holder->weak_referent == jni.Read(weak_target) && weak_holder->dirty_old,
         "An old weak holder stays remembered while its referent survives");
  env->DeleteLocalRef(weak_target);

  collect_minor();
  for (auto* object : young) Expect(runtime.heap.IsYoung(object), "Survivors remain young after two minors");
  Expect(jni.Read(local_weak) == jni.Read(local), "A JNI local roots a twice-surviving nursery object");
  Expect(!weak_holder->weak_referent && !weak_holder->dirty_old,
         "A remembered weak edge does not keep its referent alive through the second minor");
  Expect(jni.Read(literal_weak) == literal && runtime.heap.IsYoung(literal),
         "A twice-surviving DEX literal remains a nursery root");
  env->DeleteLocalRef(local);

  // The next minor promotes the holder and must remember its newer target.
  auto* younger = allocate();
  young[1]->SetField(next.slot, Value::Ref(younger));
  younger->SetField(next.slot, Value::Ref(head));
  const auto younger_weak = jni.Weak(younger);
  auto* replacement = allocate();
  array->SetReferenceElement(1, replacement);
  auto replacement_weak = jni.Weak(replacement);
  collect_minor();
  for (size_t i = 0; i < young.size(); ++i) {
    Expect(jni.Read(young_weak[i]) == young[i] && !runtime.heap.IsYoung(young[i]),
           "Survivors promote on the third minor");
  }
  Expect(young[1]->dirty_old && !tail->dirty_old && jni.Read(late_weak) && !queue->dirty_old,
         "The collector remembers newly promoted holders and prunes promoted targets");
  Expect(!jni.Read(local_weak), "A twice-surviving object can die before promotion");
  env->DeleteGlobalRef(global);
  collect_minor();
  Expect(runtime.heap.IsYoung(younger) && young[1]->dirty_old,
         "A newly promoted holder stays remembered across both survivor batches");
  collect_minor();
  Expect(jni.Read(replacement_weak) == replacement && jni.Read(younger_weak) == younger &&
             !runtime.heap.IsYoung(younger) && !young[1]->dirty_old,
         "Young targets survive until promotion through old arrays and newly promoted fields");
  Expect(jni.Read(old_weak) == old_cycle && jni.Read(literal_weak) == literal,
         "Minor collections retain old cycles and rooted DEX literals");
  Expect(!old_native_resource.expired(), "Minor collections retain native resources owned by old objects");
  Expect(jni.Read(young_weak[5]) == young[5], "A promoted JNI global survives minors after deletion");

  const auto churn = vm.HeapStats();
  Equal(churn.minor_count - initial.minor_count, 5, "Minor collections through both survivor batches");
  Equal(churn.major_count, initial.major_count, "Nursery churn preserves major collection headroom");
  Expect(churn.reclaimed > initial.reclaimed + kInterval && churn.pause_p95_ms > 0 &&
             churn.pause_max_ms >= churn.pause_p95_ms,
         "Reclaimed nursery allocations and reported ordered pause statistics");
  auto* link = head;
  for (size_t i = 0; i < kGraphSize; ++i) link = link->fields[next.slot].ref();
  Expect(link == young[1] && link->fields[next.slot].ref() == younger && younger->fields[next.slot].ref() == head,
         "The large live cycle survived the minor traces");
  auto* major_target = allocate();
  auto major_weak = jni.Weak(major_target);
  native->payload = Value::Ref(major_target);
  const auto full = vm.Collect();
  Equal(full.collections, full.minor_count + full.major_count, "GC counts sum to total collections");
  Expect(full.major_count == initial.major_count + 1 && !jni.Read(old_weak) && !jni.Read(young_weak[5]) &&
             old_native_resource.expired() &&
             jni.Read(replacement_weak) == replacement && jni.Read(literal_weak) == literal,
         "A major collection clears dead old objects and preserves live graphs and literals");
  Expect(jni.Read(major_weak) == major_target && !native->dirty_old, "Major GC resets remembered holders");
  runtime.heap.VerifyRememberedSet();
}

void CheckInterpretedWriteBarriers(Vm& vm) {
  constexpr auto kHolder = "Lorg/wasmandroid/interp/RuntimeProbe$BarrierHolder;";
  constexpr auto kFieldStore = "(Lorg/wasmandroid/interp/RuntimeProbe$BarrierHolder;Ljava/lang/Object;)V";
  constexpr auto kArrayStore = "([Ljava/lang/Object;Ljava/lang/Object;)V";
  constexpr auto kStaticStore = "(Ljava/lang/Object;)V";
  auto* env = vm.JniEnv();
  auto& jni = JniBridge::From(env);
  auto& runtime = jni.Vm();
  ScopedHandleScope roots(vm);
  auto* holder = roots.Hold(vm.NewObject(kHolder));
  auto* array = roots.Hold(runtime.NewArray(runtime.linker.Resolve("[Ljava/lang/Object;"), 1));
  auto& plain = runtime.linker.Resolve("Ljava/lang/Object;");
  const auto before = vm.Collect();
  vm.SetGcPaused(true);
  auto* field_target = runtime.heap.Allocate(runtime, plain);
  auto* array_target = runtime.heap.Allocate(runtime, plain);
  auto* static_target = runtime.heap.Allocate(runtime, plain);
  auto* jni_target = runtime.heap.Allocate(runtime, plain);
  auto* native_target = runtime.heap.Allocate(runtime, plain);
  const auto field_weak = jni.Weak(field_target);
  const auto array_weak = jni.Weak(array_target);
  const auto static_weak = jni.Weak(static_target);
  const auto jni_weak = jni.Weak(jni_target);
  const auto native_weak = jni.Weak(native_target);
  vm.CallStatic(kProbe, "storeField", kFieldStore, std::array{Value::Ref(holder), Value::Ref(field_target)});
  vm.CallStatic(kProbe, "storeArray", kArrayStore, std::array{Value::Ref(array), Value::Ref(array_target)});
  vm.CallStatic(kProbe, "storeStatic", kStaticStore, std::array{Value::Ref(static_target)});
  auto holder_class = static_cast<jclass>(jni.Local(runtime.ClassObject(*holder->type)));
  auto jni_field = env->GetStaticFieldID(holder_class, "jniRoot", "Ljava/lang/Object;");
  auto jni_value = jni.Local(jni_target);
  env->SetStaticObjectField(holder_class, jni_field, jni_value);
  env->DeleteLocalRef(jni_value);
  Expect(!env->ExceptionCheck(), vm.ExceptionSummary());
  auto& native_root = runtime.linker.FindField(*holder->type, "nativeRoot", "Ljava/lang/Object;", true).value;
  native_root = Value::Ref(native_target);
  vm.SetGcPaused(false);
  Equal(vm.GetMethodStats(kProbe, "storeField", kFieldStore).interpreted, 1, "Interpreted iput-object executed");
  Equal(vm.GetMethodStats(kProbe, "storeArray", kArrayStore).interpreted, 1, "Interpreted aput-object executed");
  runtime.heap.VerifyRememberedSet();
  for (const bool first_minor : {true, false}) {
    while (!runtime.heap.ShouldCollect(runtime.options.gc_interval)) runtime.heap.Allocate(runtime, plain);
    vm.CollectIfNeeded();
    Expect(jni.Read(field_weak) == field_target && jni.Read(array_weak) == array_target &&
               holder->dirty_old == first_minor && array->dirty_old == first_minor,
           "Interpreted stores keep nursery targets alive until they promote");
    Expect(jni.Read(static_weak) == static_target && jni.Read(jni_weak) == jni_target &&
               jni.Read(native_weak) == native_target,
           "DEX, JNI and native static stores preserve their young roots until they promote");
    runtime.heap.VerifyRememberedSet();
    runtime.linker.VerifyYoungRoots();
  }
  Equal(vm.HeapStats().minor_count - before.minor_count, 2, "Interpreted stores survive two minors");
  vm.CallStatic(kProbe, "storeStatic", kStaticStore, std::array{Value{}});
  env->SetStaticObjectField(holder_class, jni_field, nullptr);
  env->DeleteLocalRef(holder_class);
  native_root = {};
}

void CheckLargeHeapMinorGc() {
  constexpr size_t kOld = 1'000'000;
  constexpr size_t kDirty = 100;
  constexpr size_t kNursery = 64 * 1024;
  constexpr size_t kSamples = 24;
  Vm vm({.gc_interval = kNursery});
  auto& runtime = JniBridge::From(vm.JniEnv()).Vm();
  ScopedHandleScope roots(vm);
  auto& plain = runtime.linker.Resolve("Ljava/lang/Object;");
  vm.SetGcPaused(true);
  auto* holders = roots.Hold(runtime.NewArray(runtime.linker.Resolve("[Ljava/lang/Object;"), kOld));
  for (size_t i = 0; i < kOld; ++i) holders->SetReferenceElement(i, runtime.heap.Allocate(runtime, plain));
  const auto before = vm.Collect();
  vm.SetGcPaused(false);
  const auto old = holders->ReferenceArray();

  for (size_t sample = 0; sample < kSamples; ++sample) {
    for (size_t i = 0; i < kNursery; ++i) {
      auto* object = runtime.heap.Allocate(runtime, plain);
      if (i < kDirty) old[i * (kOld / kDirty)]->payload = Value::Ref(object);
    }
    vm.CollectIfNeeded();
    Equal(runtime.heap.LastMinorOldObjectsTraced(), kDirty, "Only dirty old holders are traced");
    Equal(vm.HeapStats().live, before.live + kDirty, "Nursery churn leaves live size stable");
  }
  runtime.heap.VerifyRememberedSet();
  const auto after = vm.HeapStats();
  Equal(after.major_count, before.major_count, "Large old generation remains eligible for minors");
  Equal(after.minor_count - before.minor_count, kSamples, "Minor collections run throughout large heap churn");
  std::printf("GC stress %zu old objects, %zu dirty holders, %zu nursery allocations per minor, p95 %.3f ms\n",
              kOld, kDirty, kNursery, after.minor_pause_p95_ms);
  // ThreadSanitizer instruments the collector's memory accesses.
  if constexpr (kCheckGcLatency)
    Expect(after.minor_pause_p95_ms < 5.0, "Minor p95 stays below 5 ms with one million old objects");
}

void CheckSlidingWindowMinorGc() {
  constexpr size_t kInterval = 4096;
  constexpr size_t kOld = 384 * 1024;
  constexpr size_t kAllocationsPerSecond = 173'000;
  constexpr size_t kAllocations = 15 * kAllocationsPerSecond;
  constexpr size_t kAllocationsPerGroup = 4;
  Vm vm({.gc_interval = kInterval});
  auto& jni = JniBridge::From(vm.JniEnv());
  auto& runtime = jni.Vm();
  ScopedHandleScope roots(vm);
  auto& plain = runtime.linker.Resolve("Ljava/lang/Object;");
  auto& array = runtime.linker.Resolve("[Ljava/lang/Object;");
  const auto allocate = [&] { return runtime.heap.Allocate(runtime, plain); };

  vm.SetGcPaused(true);
  auto* old = roots.Hold(runtime.NewArray(array, kOld));
  for (size_t i = 0; i < kOld; ++i) {
    auto* object = allocate();
    old->SetReferenceElement(i, object);
    // Distribute persistent JNI roots across the old generation.
    if (i % 64 == 0) jni.Global(object);
  }
  // Model 100 and 200 ms of reachability in allocation units, with one
  // object per window and two unrooted allocations in each group.
  const std::array windows{
      roots.Hold(runtime.NewArray(array, kAllocationsPerSecond / (10 * kAllocationsPerGroup))),
      roots.Hold(runtime.NewArray(array, kAllocationsPerSecond / (5 * kAllocationsPerGroup)))};
  const auto before = vm.Collect();
  const size_t old_end = *runtime.heap.OldEndAddress();
  vm.SetGcLatencySensitive(true);
  vm.SetGcPaused(false);
  const auto permanent = jni.Global(allocate());

  for (size_t i = 0; i < kAllocations; ++i) {
    if (runtime.heap.ShouldCollect(kInterval)) {
      runtime.heap.VerifyRememberedSet();
      vm.CollectIfNeeded();
      runtime.heap.VerifyRememberedSet();
    }
    auto* object = allocate();
    const size_t window = i % kAllocationsPerGroup;
    if (window < windows.size()) {
      auto* holder = windows[window];
      object->payload = Value::Ref(old->ReferenceArray()[i % kOld]);
      holder->SetReferenceElement((i / kAllocationsPerGroup) % holder->ArrayLength(), object);
    }
  }
  runtime.heap.VerifyRememberedSet();

  const auto after = vm.HeapStats();
  const auto minors = after.minor_count - before.minor_count;
  const auto majors = after.major_count - before.major_count;
  const auto promoted = *runtime.heap.OldEndAddress() - old_end;
  std::printf("GC sliding window %zu allocations, %zu minors, %zu majors, %zu promoted, "
              "live %zu to %zu, minor p95 %.3f ms\n",
              kAllocations, minors, majors, promoted, before.live, after.live, after.minor_pause_p95_ms);
  Equal(majors, 0, "Sliding-window churn defers major collections");
  Expect(minors >= 2 && minors <= 60, "Sliding-window churn amortizes minor root scans");
  Equal(promoted, 1, "Only the permanent root is promoted during sliding-window churn");
  const auto* retained = jni.Read(permanent);
  Expect(retained && retained->type == &plain && !runtime.heap.IsYoung(retained),
         "The global root survives and promotes");
  if constexpr (kCheckGcLatency)
    Expect(after.minor_pause_p95_ms < 6.0, "Sliding-window minor p95 stays below 6 ms");
}

void CheckMajorDeferral() {
  constexpr size_t kInterval = 64;
  constexpr size_t kPromotions = 2048;
  Vm vm({.gc_interval = kInterval});
  auto& runtime = JniBridge::From(vm.JniEnv()).Vm();
  ScopedHandleScope roots(vm);
  auto& plain = runtime.linker.Resolve("Ljava/lang/Object;");
  auto* array = roots.Hold(runtime.NewArray(runtime.linker.Resolve("[Ljava/lang/Object;"), kPromotions));
  const auto before = vm.Collect();
  vm.SetGcLatencySensitive(true);
  vm.SetGcPaused(true);
  for (size_t i = 0; i < kPromotions; ++i) array->SetReferenceElement(i, runtime.heap.Allocate(runtime, plain));
  vm.SetGcPaused(false);
  vm.CollectIfNeeded();
  const auto fill_nursery = [&] {
    while (!runtime.heap.ShouldCollect(kInterval)) runtime.heap.Allocate(runtime, plain);
    vm.CollectIfNeeded();
  };
  fill_nursery();
  fill_nursery();
  Equal(vm.HeapStats().minor_count - before.minor_count, 3, "Minor GC continues with major GC deferred");
  Equal(vm.HeapStats().major_count, before.major_count, "Latency-sensitive work defers scheduled majors");
  vm.SetGcLatencySensitive(false);
  fill_nursery();
  Equal(vm.HeapStats().major_count, before.major_count + 1, "Promotion growth triggers a major after deferral");
}

void Text(Vm& vm, const Object* result, std::string_view expected, std::string_view context) {
  const std::string actual = result ? vm.StringUtf8(result) : "<null>";
  if (actual != expected) {
    throw std::runtime_error(std::string(context) + " expected " + std::string(expected) + ", got " + actual);
  }
}

std::vector<uint8_t> Read(const char* path) {
  std::ifstream stream(path, std::ios::binary);
  Expect(stream.good(), std::string("Open ") + path);
  return {std::istreambuf_iterator<char>(stream), {}};
}

#ifdef __EMSCRIPTEN__
EM_JS_DEPS(reflection_fixture, "$FS,$UTF8ToString");
EM_JS(bool, StageReflectionFixture, (const char* source, const char* destination), {
  const fs = process.getBuiltinModule('fs');
  const path = UTF8ToString(source);
  if (!fs.existsSync(path)) return false;
  FS.writeFile(UTF8ToString(destination), fs.readFileSync(path));
  return true;
});
#endif

void CheckBuiltinGenericSignatures(Vm& vm) {
  auto& runtime = JniBridge::From(vm.JniEnv()).Vm();
  auto& linker = runtime.linker;
  auto& parameterized_type = linker.Resolve("Ljava/lang/reflect/ParameterizedType;");
  const std::array concrete_arguments{&linker.Resolve("Ljava/lang/String;"), &linker.Resolve("Ljava/lang/Integer;")};
  struct Probe {
    const char* base;
    const char* signature;
    std::string_view variables;
    const char* direct_interface = nullptr;
  };
  const std::array probes{
    Probe{"Ljava/util/ArrayList;", "Ljava/util/ArrayList<Ljava/lang/String;>;", "E", "Ljava/util/List;"},
    Probe{"Ljava/util/HashMap;", "Ljava/util/HashMap<Ljava/lang/String;Ljava/lang/Integer;>;", "KV", "Ljava/util/Map;"},
    Probe{"Ljava/util/LinkedHashMap;", "Ljava/util/LinkedHashMap<Ljava/lang/String;Ljava/lang/Integer;>;", "KV",
          "Ljava/util/Map;"},
    Probe{"Ljava/util/HashSet;", "Ljava/util/HashSet<Ljava/lang/String;>;", "E", "Ljava/util/Set;"},
    Probe{"Ljava/util/LinkedHashSet;", "Ljava/util/LinkedHashSet<Ljava/lang/String;>;", "E", "Ljava/util/Set;"},
    Probe{"Ljava/lang/ref/WeakReference;", "Ljava/lang/ref/WeakReference<Ljava/lang/String;>;", "T"},
    Probe{"Ljava/lang/ThreadLocal;", "Ljava/lang/ThreadLocal<Ljava/lang/String;>;", "T"},
    Probe{"Ljava/util/Comparator;", "Ljava/lang/Object;Ljava/util/Comparator<Ljava/lang/String;>;", "T"},
  };
  for (size_t i = 0; i < probes.size(); ++i) {
    const auto& probe = probes[i];
    auto& base = linker.Resolve(probe.base);
    const auto name = "Lorg/wasmandroid/interp/GenericSubclass" + std::to_string(i) + ';';
    auto& subclass = base.IsInterface() ? linker.Define(name, kObject, art::kAccAbstract, {probe.base})
                                       : linker.Define(name, probe.base, art::kAccAbstract);
    subclass.builtin_generic_signature = probe.signature;
    ScopedHandleScope roots(vm);
    auto* base_class = roots.Hold(runtime.ClassObject(base));
    auto* subclass_class = roots.Hold(runtime.ClassObject(linker.Resolve(name)));
    const auto call = [&](Object* receiver, const char* method, const char* signature) {
      return roots.Hold(vm.CallVirtual(receiver, method, signature).ref());
    };
    const auto superclass = [&](Object* type) {
      return call(type, "getGenericSuperclass", "()Ljava/lang/reflect/Type;");
    };
    const auto interfaces = [&](Object* type) {
      return call(type, "getGenericInterfaces", "()[Ljava/lang/reflect/Type;")->ReferenceArray();
    };
    const auto arguments = [&](Object* type, const Class& raw) {
      Expect(type && linker.IsAssignable(parameterized_type, *type->type), raw.descriptor + " is a ParameterizedType");
      Expect(call(type, "getRawType", "()Ljava/lang/reflect/Type;")->represented_class == &raw,
             raw.descriptor + " is the raw type");
      auto args = call(type, "getActualTypeArguments", "()[Ljava/lang/reflect/Type;")->ReferenceArray();
      Equal(args.size(), probe.variables.size(), raw.descriptor + " actual type argument count");
      return args;
    };
    const auto parameters = call(base_class, "getTypeParameters", "()[Ljava/lang/reflect/TypeVariable;")->ReferenceArray();
    Equal(parameters.size(), probe.variables.size(), base.descriptor + " formal type parameter count");
    const auto variable = [&](Object* type, size_t index) {
      Text(vm, call(type, "getName", kStringResult), probe.variables.substr(index, 1), base.descriptor);
      Expect(call(type, "getGenericDeclaration", "()Ljava/lang/reflect/GenericDeclaration;") == base_class,
             base.descriptor + " declares its type variable");
    };
    for (size_t j = 0; j < parameters.size(); ++j) variable(parameters[j], j);

    const auto derived_interfaces = interfaces(subclass_class);
    Equal(derived_interfaces.size(), base.IsInterface() ? 1 : 0, name + " direct interface count");
    auto* parent = superclass(subclass_class);
    if (base.IsInterface()) Expect(parent->represented_class->descriptor == kObject, name + " extends Object");
    const auto concrete = arguments(base.IsInterface() ? derived_interfaces.front() : parent, base);
    for (size_t j = 0; j < concrete.size(); ++j) {
      Expect(concrete[j]->represented_class == concrete_arguments[j], base.descriptor + " concrete type argument");
    }

    const auto base_interfaces = interfaces(base_class);
    Equal(base_interfaces.size(), base.interfaces.size(), base.descriptor + " direct interface count");
    if (probe.direct_interface) {
      const auto args = arguments(base_interfaces.front(), linker.Resolve(probe.direct_interface));
      for (size_t j = 0; j < args.size(); ++j) variable(args[j], j);
    }
    if (!base.IsInterface() && base.super->descriptor != kObject) {
      const auto args = arguments(superclass(base_class), *base.super);
      for (size_t j = 0; j < args.size(); ++j) variable(args[j], j);
    }
  }
  std::puts("Builtin generic reflection verified using libcore");
}

void CheckBuiltinGenericReflection() {
  // Full builds have the upstream libcore reflection parser. The standalone
  // interpreter target only builds the PM fixture and has no parser DEX.
  constexpr auto kFramework = "../../runtime/android_system/upstream-framework/aosp17_upstream_framework.jar";
  constexpr auto kFallback = "../../runtime/android_system/aosp17-ui/aosp17_framework_core.dex";
#ifdef __EMSCRIPTEN__
  constexpr auto path = "/reflection-framework.jar";
  constexpr auto fallback = "/reflection-fallback.dex";
  if (!StageReflectionFixture(kFramework, path) || !StageReflectionFixture(kFallback, fallback)) return;
#else
  const auto path = kFramework;
  const auto fallback = kFallback;
  if (!std::ifstream(path).good() || !std::ifstream(fallback).good()) return;
#endif
  Vm vm({.capture_exception_stack = true});
  try {
    vm.LoadDexFile(path);
    vm.LoadFallbackDexFile(fallback);
    CheckBuiltinGenericSignatures(vm);
  } catch (const ManagedException&) {
    throw std::runtime_error("Builtin generic reflection: " + vm.ExceptionSummary());
  }
}

void CheckVerifiedLoad(Vm& vm, const char* path) {
  auto corrupted = Read(path);
  corrupted.back() ^= 1;
  try {
    vm.LoadDexFile("bad-checksum.dex", std::move(corrupted));
    throw std::logic_error("Verifier accepted a DEX with a bad checksum");
  } catch (const std::runtime_error& error) {
    Expect(std::string_view(error.what()).find("checksum") != std::string_view::npos, error.what());
  }
  vm.LoadDexFile(path);
  try {
    vm.LoadDexFile(path);
    throw std::logic_error("ClassLinker accepted a duplicate definition");
  } catch (const std::runtime_error& error) {
    Expect(std::string_view(error.what()).find("Duplicate DEX class") != std::string_view::npos, error.what());
  }
}

void CheckTier1(Vm& vm) {
  const auto gate = [&](int64_t change) {
    return vm.CallStatic(kSdkGate, "getTargetSdkForChange", "(J)I", std::array{Value::Long(change)}).i();
  };
  std::array<int32_t, kGates.size()> baseline{};
  for (size_t i = 0; i < kGates.size(); ++i) {
    const auto [change, expected] = kGates[i];
    baseline[i] = gate(change);
    Equal(baseline[i], expected, "Tier 0 SDK gate");
  }
  auto stats = vm.GetMethodStats(kSdkGate, "getTargetSdkForChange", "(J)I");
  Equal(stats.interpreted, kGates.size(), "Tier 0 invocations before promotion");
  Equal(stats.tier1_hits, 0, "Tier 1 invocations before promotion");
#if WA_TEST_HGRAPH
  for (size_t i = 0; i < kGates.size(); ++i) {
    Equal(gate(kGates[i].first), baseline[i], "Tier 1 SDK gate");
  }
  stats = vm.GetMethodStats(kSdkGate, "getTargetSdkForChange", "(J)I");
  Equal(stats.interpreted, kGates.size(), "Tier 0 invocations after promotion");
  Equal(stats.tier1_hits, kGates.size(), "Tier 1 SDK gate invocations");
  Expect(stats.compiled_bytes > 8, "Expected a generated Wasm body for the SDK gate");
  std::printf("HGraph SDK gate matched all %zu cases (%zu bytes, %llu Tier 1 calls)\n",
              kGates.size(), stats.compiled_bytes, static_cast<unsigned long long>(stats.tier1_hits));
#endif
}

jobject Echo(JNIEnv* env, jclass cls, jobject value, jlong wide, jdouble floating, jintArray array) {
  const jmethodID inspect = env->GetStaticMethodID(cls, "inspect", "(JD[I)I");
  const bool pushed = env->PushLocalFrame(3) == JNI_OK;
  if (!inspect || !pushed) return nullptr;
  auto local = env->NewLocalRef(value);
  const auto result = env->CallStaticIntMethod(cls, inspect, wide, floating, array);
  if (result != 16) {
    env->ThrowNew(env->FindClass("java/lang/IllegalStateException"), "JNI callback did not preserve arguments");
    return env->PopLocalFrame(nullptr);
  }
  return env->PopLocalFrame(local);
}

void CheckRuntime(Vm& vm) {
  auto* env = vm.JniEnv();
  Equal(env->PushLocalFrame(16), JNI_OK, "JNI local frame");
  JavaVM* jvm = nullptr;
  Equal(env->GetJavaVM(&jvm), JNI_OK, "JNI GetJavaVM");
  void* attached = nullptr;
  Equal(jvm->GetEnv(&attached, JNI_VERSION_1_6), JNI_OK, "JNI GetEnv");
  Expect(attached == env, "JavaVM should return this interpreter's JNIEnv");

  auto probe = env->FindClass("org/wasmandroid/interp/RuntimeProbe");
  void* fn = reinterpret_cast<void*>(&Echo);
  vm.AddNativeAdapter(fn, &NativeCall<&Echo>::Invoke);
  const JNINativeMethod entry{"echo", "(Ljava/lang/Object;JD[I)Ljava/lang/Object;", fn};
  Equal(env->RegisterNatives(probe, &entry, 1), JNI_OK, "Register JNI probe");
  const auto result = vm.CallStatic(kProbe, "exercise", "(ID)J", std::array{Value::Int(2), Value::Double(2.25)});
  Equal(result.j(), std::bit_cast<int64_t>(uint64_t{0xfedcba9876543210}) + 39, "DEX and JNI arithmetic probe");

  for (const auto [input, expected] : {std::pair{0, 0}, {24, 8}, {-12, 4}, {INT32_MIN, INT32_MIN}}) {
    Equal(vm.CallStatic("Ljava/lang/Integer;", "lowestOneBit", "(I)I", std::array{Value::Int(input)}).i(),
          expected, "Integer.lowestOneBit");
  }
  for (const char* math : {"Ljava/lang/Math;", "Ljava/lang/StrictMath;"}) {
    const auto acos = [&](double value) {
      return vm.CallStatic(math, "acos", "(D)D", std::array{Value::Double(value)}).d();
    };
    Expect(acos(1.0) == 0.0 && std::abs(acos(0.0) - std::numbers::pi / 2) < 1e-12 &&
           std::isnan(acos(1.5)), "Java acos range and out-of-domain result");
    const auto rint = [&](double value) {
      return vm.CallStatic(math, "rint", "(D)D", std::array{Value::Double(value)}).d();
    };
    const double infinity = std::numeric_limits<double>::infinity();
    for (const auto [input, expected] : {std::pair{0.5, 0.0}, {-0.5, -0.0}, {-0.0, -0.0},
           {1.5, 2.0}, {2.5, 2.0}, {-3.5, -4.0}, {3.6, 4.0}, {infinity, infinity}}) {
      const double actual = rint(input);
      Expect(actual == expected && std::signbit(actual) == std::signbit(expected),
             "Java rint rounds to the even integer and preserves signed zero");
    }
    Expect(std::isnan(rint(std::numeric_limits<double>::quiet_NaN())), "Java rint propagates NaN");
  }

  Equal(env->PushLocalFrame(8), JNI_OK, "Suppressed throwable frame");
  const auto throwable = env->FindClass("java/lang/Throwable");
  const auto throwable_init = env->GetMethodID(throwable, "<init>", "()V");
  auto primary = env->NewObject(throwable, throwable_init);
  auto suppressed = env->NewObject(throwable, throwable_init);
  const auto get = env->GetMethodID(throwable, "getSuppressed", "()[Ljava/lang/Throwable;");
  const auto add = env->GetMethodID(throwable, "addSuppressed", "(Ljava/lang/Throwable;)V");
  Expect(primary && suppressed && get && add, vm.ExceptionSummary());
  auto empty = static_cast<jobjectArray>(env->CallObjectMethod(primary, get));
  Equal(env->GetArrayLength(empty), 0, "New Throwable has no suppressed exceptions");
  env->CallVoidMethod(primary, add, suppressed);
  auto copy = static_cast<jobjectArray>(env->CallObjectMethod(primary, get));
  Equal(env->GetArrayLength(copy), 1, "Suppressed Throwable count");
  env->SetObjectArrayElement(copy, 0, nullptr);
  auto reread = static_cast<jobjectArray>(env->CallObjectMethod(primary, get));
  Expect(env->IsSameObject(env->GetObjectArrayElement(reread, 0), suppressed), "Suppressed Throwable is preserved");
  env->PopLocalFrame(nullptr);

  const auto saved_id = env->GetStaticFieldID(probe, "saved", "Ljava/lang/Object;");
  auto saved = env->GetStaticObjectField(probe, saved_id);
  auto saved_class = env->GetObjectClass(saved);
  auto parent = env->GetSuperclass(saved_class);
  Expect(env->IsInstanceOf(saved, parent), "Superclass assignability");
  Equal(env->CallIntMethod(saved, env->GetMethodID(parent, "read", "()I")), 3, "JNI virtual dispatch");
  Equal(env->CallNonvirtualIntMethod(saved, parent, env->GetMethodID(parent, "read", "()I")), 2,
        "JNI nonvirtual dispatch");

  Equal(env->PushLocalFrame(8), JNI_OK, "Nested JNI local frame");
  const std::array<jchar, 4> chars{'A', 0, 0xd83d, 0xde03};
  auto str = env->NewString(chars.data(), chars.size());
  Equal(env->GetStringLength(str), chars.size(), "JNI UTF-16 length");
  // Android JNI uses a two-byte NUL and four-byte supplementary sequences.
  Equal(env->GetStringUTFLength(str), 7, "Android JNI UTF-8 length");
  const char* utf = env->GetStringUTFChars(str, nullptr);
  auto copied = env->NewStringUTF(utf);
  env->ReleaseStringUTFChars(str, utf);
  auto global = env->NewGlobalRef(copied);
  auto kept = env->PopLocalFrame(str);
  vm.Collect();
  Expect(env->IsSameObject(kept, env->NewLocalRef(kept)), "PopLocalFrame must retain the returned object");
  const jchar* units = env->GetStringChars(static_cast<jstring>(global), nullptr);
  Expect(std::equal(chars.begin(), chars.end(), units), "UTF-16 JNI round trip after GC");
  env->ReleaseStringChars(static_cast<jstring>(global), units);
  env->DeleteGlobalRef(global);

  auto ints = env->NewIntArray(2);
  const std::array<jint, 2> seed{17, 22};
  env->SetIntArrayRegion(ints, 0, seed.size(), seed.data());
  jint* elems = env->GetIntArrayElements(ints, nullptr);
  elems[0] = 51;
  env->ReleaseIntArrayElements(ints, elems, JNI_COMMIT);
  elems[0] = 63;
  env->ReleaseIntArrayElements(ints, elems, JNI_ABORT);
  std::array<jint, 2> read{};
  env->GetIntArrayRegion(ints, 0, read.size(), read.data());
  Equal(read[0], 51, "JNI array commit and abort");

  auto objects = env->NewObjectArray(1, parent, saved);
  Expect(env->IsSameObject(saved, env->GetObjectArrayElement(objects, 0)), "JNI object array");
  const auto checked = env->GetStaticMethodID(probe, "runArrayChecks", "([Ljava/lang/Object;I)Ljava/lang/Object;");
  for (auto [index, type] : {std::pair{0, "java/lang/ClassCastException"},
                            std::pair{1, "java/lang/ArrayIndexOutOfBoundsException"}}) {
    std::array<jvalue, 2> args{ToJni<jobject>(objects), ToJni<jint>(index)};
    const auto caught = env->CallStaticObjectMethodA(probe, checked, args.data());
    Expect(caught && env->IsInstanceOf(caught, env->FindClass(type)), "Typed DEX catch handler");
  }
  env->SetObjectArrayElement(objects, 0, kept);
  Expect(env->ExceptionCheck() && env->ExceptionOccurred(), "JNI object array type error");
  env->ExceptionClear();
  env->SetStaticObjectField(probe, saved_id, nullptr);
  env->PopLocalFrame(nullptr);
  const auto collected = vm.Collect();
  Expect(collected.reclaimed > 0, "JNI and shadow-frame roots released");
}

template<class T, class Array>
void CheckJniPrimitiveArray(JNIEnv* env, std::array<T, 2> seed,
                            Array (*create)(JNIEnv*, jsize),
                            void (*set)(JNIEnv*, Array, jsize, jsize, const T*),
                            void (*get)(JNIEnv*, Array, jsize, jsize, T*),
                            T* (*elements)(JNIEnv*, Array, jboolean*),
                            void (*release)(JNIEnv*, Array, T*, jint)) {
  const auto array = create(env, 4);
  Expect(array && env->GetArrayLength(array) == 4, "JNI creates a primitive array");
  std::array<T, 4> bytes{};
  const std::array<T, 4> zero{};
  get(env, array, 0, bytes.size(), bytes.data());
  Expect(!std::memcmp(bytes.data(), zero.data(), sizeof(bytes)), "JNI observes zero-filled storage");

  set(env, array, 1, seed.size(), seed.data());
  get(env, array, 1, seed.size(), bytes.data());
  Expect(!env->ExceptionCheck() && !std::memcmp(bytes.data(), seed.data(), sizeof(seed)),
         "JNI region preserves native bits at a nonzero offset");
  jboolean is_copy = JNI_FALSE;
  auto* copy = elements(env, array, &is_copy);
  Expect(copy && is_copy == JNI_TRUE && !std::memcmp(copy + 1, seed.data(), sizeof(seed)),
         "JNI GetArrayElements returns a native copy");
  copy[1] = T{};
  release(env, array, copy, JNI_COMMIT);
  copy[2] = T{};
  release(env, array, copy, JNI_ABORT);
  get(env, array, 0, bytes.size(), bytes.data());
  const std::array<T, 4> committed{T{}, T{}, seed[1], T{}};
  Expect(!std::memcmp(bytes.data(), committed.data(), sizeof(bytes)), "JNI commit and abort preserve the committed bits");
  copy = elements(env, array, nullptr);
  Expect(copy, "JNI GetArrayElements without an isCopy output");
  copy[3] = seed[0];
  release(env, array, copy, 0);
  get(env, array, 3, 1, bytes.data());
  Expect(!std::memcmp(bytes.data(), seed.data(), sizeof(T)), "JNI default release commits and frees");
  get(env, array, 4, 0, nullptr);
  set(env, array, 4, 0, nullptr);
  Expect(!env->ExceptionCheck(), "JNI permits an empty region at the end");
  get(env, array, 4, 1, bytes.data());
  Expect(env->ExceptionCheck(), "JNI rejects an out-of-bounds get");
  env->ExceptionClear();
  set(env, array, -1, 1, seed.data());
  Expect(env->ExceptionCheck(), "JNI rejects an out-of-bounds set");
  env->ExceptionClear();
  env->DeleteLocalRef(array);
}

void CheckCompactArrays(Vm& vm) {
  auto* env = vm.JniEnv();
  auto& bridge = JniBridge::From(env);
  auto& runtime = bridge.Vm();
  ScopedHandleScope roots(vm);
  struct Layout {
    const char* descriptor;
    uint8_t width;
    uint64_t stored;
    uint64_t loaded;
  };
  constexpr Layout layouts[]{
      {"[Z", 1, 1, 1}, {"[B", 1, 0x81, 0xffffff81}, {"[S", 2, 0xf081, 0xfffff081},
      {"[C", 2, 0xf081, 0xf081}, {"[I", 4, 0xfe800081, 0xfe800081}, {"[F", 4, 0x7fc01234, 0x7fc01234},
      {"[J", 8, 0xfedcba9876543210, 0xfedcba9876543210}, {"[D", 8, 0x8000000000000000, 0x8000000000000000}};
  for (auto [descriptor, width, stored, loaded] : layouts) {
    auto* array = roots.Hold(runtime.NewArray(runtime.linker.Resolve(descriptor), 3));
    const auto bytes = array->PrimitiveArrayBytes();
    Expect(array->type->IsPrimitiveArray() && array->ArrayLength() == 3 && array->jit_elements_len == 3 &&
               bytes.data() == array->jit_elements_data && bytes.size() == 3 * size_t(width) &&
               reinterpret_cast<uintptr_t>(bytes.data()) % width == 0 &&
               std::ranges::all_of(bytes, [](uint8_t byte) { return byte == 0; }),
           descriptor);
    runtime.StoreArrayElement(*array, 1, Value::Bits(stored));
    uint64_t actual = 0;
    std::memcpy(&actual, bytes.data() + width, width);
    Expect(actual == stored && runtime.ArrayElement(*array, 1).bits() == loaded &&
               array->GetArrayElement(0).bits() == 0 && array->GetArrayElement(2).bits() == 0,
           descriptor);
  }
  auto* bytes = roots.Hold(runtime.NewArray(runtime.linker.Resolve("[B"), 2));
  runtime.StoreArrayElement(*bytes, 0, Value::Int(-128));
  runtime.StoreArrayElement(*bytes, 1, Value::Int(127));
  const auto bytes_text = [&](Value value) {
    return vm.StringUtf8(vm.CallStatic("Ljava/util/Arrays;", "toString", "([B)Ljava/lang/String;",
                                     std::array{value}).ref());
  };
  Expect(bytes_text(Value::Ref(bytes)) == "[-128, 127]" && bytes_text(Value{}) == "null",
         "Arrays.toString formats signed bytes and null");

#define CHECK_JNI_ARRAY(Name, Type, ...) \
  CheckJniPrimitiveArray(env, std::array<Type, 2>{__VA_ARGS__}, env->functions->New##Name##Array, \
                        env->functions->Set##Name##ArrayRegion, env->functions->Get##Name##ArrayRegion, \
                        env->functions->Get##Name##ArrayElements, env->functions->Release##Name##ArrayElements)
  CHECK_JNI_ARRAY(Boolean, jboolean, 1, 1);
  CHECK_JNI_ARRAY(Byte, jbyte, -128, -23);
  CHECK_JNI_ARRAY(Short, jshort, -32768, -1025);
  CHECK_JNI_ARRAY(Char, jchar, 0xffff, 0x8023);
  CHECK_JNI_ARRAY(Int, jint, INT32_MIN, 0x22334455);
  CHECK_JNI_ARRAY(Float, jfloat, -0.0f, std::bit_cast<float>(0x7fc01234u));
  CHECK_JNI_ARRAY(Long, jlong, INT64_MIN, 0x123456789abcLL);
  CHECK_JNI_ARRAY(Double, jdouble, -0.0, std::bit_cast<double>(uint64_t{0x7ff8000000001234}));
#undef CHECK_JNI_ARRAY

  auto* direct = roots.Hold(runtime.NewNonMovableArray(runtime.linker.Resolve("[S"), 4));
  const auto direct_ref = static_cast<jshortArray>(bridge.Local(direct));
  const std::array<jshort, 2> direct_seed{-30000, 1234};
  std::array<jshort, 2> direct_read{};
  env->SetShortArrayRegion(direct_ref, 2, 2, direct_seed.data());
  env->GetShortArrayRegion(direct_ref, 2, 2, direct_read.data());
  Expect(!direct->HasArrayData() && direct->ArrayLength() == 4 && direct_read == direct_seed,
         "JNI regions work with guest memory and a two-byte stride");
  env->DeleteLocalRef(direct_ref);

  auto* outer = roots.Hold(runtime.NewArray(runtime.linker.Resolve("[[Ljava/lang/Object;"), 2));
  auto* inner = runtime.NewArray(runtime.linker.Resolve("[Ljava/lang/Object;"), 2);
  Expect(!outer->type->IsPrimitiveArray() && outer->ReferenceArray().size_bytes() == 2 * sizeof(Object*) &&
             !outer->ReferenceArray()[1] && !inner->ReferenceArray()[0], "Reference arrays have packed, null slots");
  runtime.StoreArrayElement(*outer, 0, Value::Ref(inner));
  auto* retained = vm.NewString("reachable through two arrays");
  runtime.StoreArrayElement(*inner, 1, Value::Ref(retained));
  auto* large = roots.Hold(runtime.NewArray(runtime.linker.Resolve("[J"), 131'077));
  auto* orphan = vm.NewString("reachable only as primitive bits");
  const auto address = reinterpret_cast<uintptr_t>(orphan);
  large->LongArrayData()[large->ArrayLength() - 1] = address;
  vm.Collect();
  Expect(!orphan->type && large->GetArrayElement(large->ArrayLength() - 1).bits() == address,
         "GC ignores pointer-shaped primitive data");
  Expect(outer->ReferenceArray()[0] == inner && inner->ReferenceArray()[1] == retained &&
             retained->type && retained->text == u"reachable through two arrays",
         "GC marks both reference-array levels");
}

Object* Reset(Vm& vm, Object* input) {
  return vm.CallVirtual(input, "reset", "()Landroid/content/pm/parsing/result/ParseInput;").ref();
}

Object* Success(Vm& vm, Object* result) {
  const int code = vm.CallVirtual(result, "getErrorCode", "()I").i();
  if (code != 1) {
    auto msg = vm.CallVirtual(result, "getErrorMessage", kStringResult).ref();
    std::string detail = msg ? vm.StringUtf8(msg) : "no message";
    auto cause = vm.CallVirtual(result, "getException", "()Ljava/lang/Exception;").ref();
    if (cause) detail += ": " + vm.StringUtf8(vm.CallVirtual(cause, "toString", kStringResult).ref());
    throw std::runtime_error("Package parsing returned " + std::to_string(code) + ": " + detail);
  }
  Equal(vm.CallVirtual(result, "isSuccess", "()Z").i(), 1, "ParseResult.isSuccess");
  return vm.CallVirtual(result, "getResult", "()Ljava/lang/Object;").ref();
}

void CheckParsingHelpers(Vm& vm, Object* input) {
  ScopedHandleScope roots(vm);
  const auto validate = [&](std::string_view name, bool separator, bool ext) {
    const auto value = roots.Hold(Value::Ref(vm.NewString(name)));
    return vm.CallStatic(kParsingUtils, "validateName", "(Ljava/lang/String;ZZ)Ljava/lang/String;",
                         std::array{value, Value::Int(separator), Value::Int(ext)}).ref();
  };
  Expect(!validate(kPackage, true, true), "Valid package name");
  Expect(!validate("com.Example2.app_1", true, true), "ASCII letters, digits and underscores");
  Expect(!validate("single", false, false), "Unqualified split name");
  Text(vm, validate("single", true, true), "must have at least one '.' separator", "Missing separator");
  Text(vm, validate("org.7example", true, true), "bad character '7'", "Leading digit");
  Text(vm, validate("org.example-name", true, true), "bad character '-'", "Hyphen");
  Text(vm, validate("org.example/app", true, true), "bad character '/'", "Slash");
  Expect(!validate("p." + std::string(221, 'a'), true, true), "223-character package name");
  Text(vm, validate("p." + std::string(222, 'a'), true, true),
       "the length of the name is greater than 223", "224-character package name");

  const auto message = roots.Hold(Value::Ref(vm.NewString("Missing exported attribute")));
  const auto name = roots.Hold(Value::Ref(vm.NewString(kPackage)));
  for (int target : {30, 31}) {
    Reset(vm, input);
    Success(vm, vm.CallVirtual(input, "deferError", "(Ljava/lang/String;J)Landroid/content/pm/parsing/result/ParseResult;",
        std::array{message, Value::Long(150232615)}).ref());
    Object* result = vm.CallVirtual(input, "enableDeferredError", "(Ljava/lang/String;I)Landroid/content/pm/parsing/result/ParseResult;",
        std::array{name, Value::Int(target)}).ref();
    if (target == 30) Success(vm, result);
    else {
      Equal(vm.CallVirtual(result, "getErrorCode", "()I").i(), -108, "Deferred error code");
      Text(vm, vm.CallVirtual(result, "getErrorMessage", kStringResult).ref(),
           "Missing exported attribute", "Deferred error message");
    }
  }
  Reset(vm, input);
  Expect(!vm.CallVirtual(input, "getErrorMessage", kStringResult).ref(), "ParseTypeImpl.reset error message");
}

constexpr auto kParseSignature = "(Landroid/content/pm/parsing/result/ParseInput;Ljava/io/File;I)"
                                 "Landroid/content/pm/parsing/result/ParseResult;";

Object* File(Vm& vm, ScopedHandleScope& roots, std::string_view path) {
  const auto name = roots.Hold(Value::Ref(vm.NewString(path)));
  return roots.Hold(vm.NewObject("Ljava/io/File;", "(Ljava/lang/String;)V", std::array{name}));
}

void CheckApks(Vm& vm, Object* input, const char* base, const char* split, const char* future) {
  ScopedHandleScope roots(vm);
  const auto parse = [&](Object* file, std::string_view method = "parseApkLite") {
    const auto args = std::array{Value::Ref(Reset(vm, input)), Value::Ref(file), Value::Int(0)};
    return vm.CallStatic(kApkUtils, method, kParseSignature, args).ref();
  };
  for (const auto& [path, expected_split] : {std::pair{base, static_cast<const char*>(nullptr)}, std::pair{split, kSplit}}) {
    Object* apk = roots.Hold(Success(vm, parse(File(vm, roots, path))));
    Text(vm, vm.CallVirtual(apk, "getPackageName", kStringResult).ref(), kPackage, "APK package name");
    auto split_name = vm.CallVirtual(apk, "getSplitName", kStringResult).ref();
    if (expected_split) Text(vm, split_name, expected_split, "Split name");
    else Expect(!split_name, "Base APK split name is null");
    Equal(vm.CallVirtual(apk, "getVersionCode", "()I").i(), 17, "APK versionCode");
    Equal(vm.CallVirtual(apk, "getVersionCodeMajor", "()I").i(), 2, "APK versionCodeMajor");
    Equal(vm.CallVirtual(apk, "getMinSdkVersion", "()I").i(), 23, "APK minSdkVersion");
    Equal(vm.CallVirtual(apk, "getTargetSdkVersion", "()I").i(), 36, "APK targetSdkVersion");
    if (expected_split) {
      Equal(vm.CallVirtual(apk, "isFeatureSplit", "()Z").i(), 1, "Feature split flag");
      Text(vm, vm.CallVirtual(apk, "getUsesSplitName", kStringResult).ref(), "feature.shared", "Uses split");
      Text(vm, vm.CallStatic(kApkUtils, "splitNameToFileName", "(Landroid/content/pm/parsing/ApkLite;)Ljava/lang/String;",
              std::array{Value::Ref(apk)}).ref(), "split_feature.metrics.apk", "Split APK filename");
    } else {
      Equal(vm.CallVirtual(apk, "getRevisionCode", "()I").i(), 5, "Base revisionCode");
      Equal(vm.CallVirtual(apk, "getInstallLocation", "()I").i(), 1, "Base install location");
      Equal(vm.CallVirtual(apk, "isDebuggable", "()Z").i(), 1, "Base debuggable");
      Equal(vm.CallVirtual(apk, "isProfileableByShell", "()Z").i(), 1, "Base profileable by shell");
      Equal(vm.CallVirtual(apk, "isExtractNativeLibs", "()Z").i(), 0, "Base extracts native libraries");
      auto* libraries = roots.Hold(vm.CallVirtual(apk, "getDeclaredLibraries", "()Ljava/util/List;").ref());
      Equal(vm.CallVirtual(libraries, "size", "()I").i(), 1, "Declared libraries count");
      auto* library = roots.Hold(vm.CallVirtual(libraries, "get", "(I)Ljava/lang/Object;", std::array{Value::Int(0)}).ref());
      Text(vm, vm.CallVirtual(library, "getName", kStringResult).ref(),
           "org.wasmandroid.fixture.library", "Declared library name");
      Equal(vm.CallVirtual(library, "getType", "()I").i(), 1, "Declared library type");
    }
  }

  auto* pkg = roots.Hold(Success(vm, parse(File(vm, roots, base), "parsePackageLite")));
  Text(vm, vm.CallVirtual(pkg, "getPackageName", kStringResult).ref(), kPackage, "Monolithic package name");
  auto* paths = roots.Hold(vm.CallVirtual(pkg, "getAllApkPaths", "()Ljava/util/List;").ref());
  Equal(vm.CallVirtual(paths, "size", "()I").i(), 1, "Number of monolithic APK paths");
  Text(vm, vm.CallVirtual(paths, "get", "(I)Ljava/lang/Object;", std::array{Value::Int(0)}).ref(),
       base, "Monolithic APK path");

  Object* rejected = parse(File(vm, roots, future));
  Equal(vm.CallVirtual(rejected, "isError", "()Z").i(), 1, "Future SDK is rejected");
  Equal(vm.CallVirtual(rejected, "getErrorCode", "()I").i(), -12, "Future SDK INSTALL_FAILED_OLDER_SDK");
  Text(vm, vm.CallVirtual(rejected, "getErrorMessage", kStringResult).ref(),
       "Requires newer sdk version #99 (current version is #37)", "Future SDK rejection message");
  Expect(!vm.CallVirtual(rejected, "getException", "()Ljava/lang/Exception;").ref(), "SDK rejection has no exception");

  auto* missing = parse(File(vm, roots, std::string(base) + ".missing"));
  Equal(vm.CallVirtual(missing, "getErrorCode", "()I").i(), -100, "JNI IOException reaches package parsing");
  auto* error = roots.Hold(vm.CallVirtual(missing, "getException", "()Ljava/lang/Exception;").ref());
  Expect(error, "APK loading returned its JNI exception to Java");
  vm.Collect();
  auto* cls = roots.Hold(vm.CallVirtual(error, "getClass", "()Ljava/lang/Class;").ref());
  Text(vm, vm.CallVirtual(cls, "getName", kStringResult).ref(), "java.io.IOException", "JNI exception class");
  Reset(vm, input);
}

void CheckAssetManager(Vm& vm, const char* base) {
  auto* env = vm.JniEnv();
  Equal(env->PushLocalFrame(16), JNI_OK, "AssetManager JNI local frame");
  const auto apk_class = env->FindClass("android/content/res/ApkAssets");
  const auto path = env->NewStringUTF(base);
  const auto load = env->GetStaticMethodID(apk_class, "loadFromPath", "(Ljava/lang/String;)Landroid/content/res/ApkAssets;");
  const auto apk = env->CallStaticObjectMethod(apk_class, load, path);
  Expect(apk, "ApkAssets load through JNI " + vm.ExceptionSummary());
  const auto manager_class = env->FindClass("android/content/res/AssetManager");
  const auto manager = env->NewObject(manager_class, env->GetMethodID(manager_class, "<init>", "()V"));
  const auto array = env->NewObjectArray(1, apk_class, apk);
  env->CallVoidMethod(manager, env->GetMethodID(manager_class, "setApkAssets", "([Landroid/content/res/ApkAssets;)V"), array);
  const auto ids = env->CallObjectMethod(manager, env->GetMethodID(manager_class,
      "getAssignedPackageIdentifiers", "()Landroid/util/SparseArray;"));
  Expect(ids, "AssetManager returned a SparseArray through native JNI " + vm.ExceptionSummary());
  Equal(env->CallIntMethod(ids, env->GetMethodID(env->GetObjectClass(ids), "size", "()I")), 0,
        "Manifest-only fixture has an empty resource table");
  const auto open = env->GetMethodID(manager_class, "openXmlResourceParser",
      "(ILjava/lang/String;)Landroid/content/res/XmlResourceParser;");
  const auto manifest = env->NewStringUTF("AndroidManifest.xml");
  const auto parser = env->CallObjectMethod(manager, open, jint{1}, manifest);
  Expect(parser, "AssetManager opened binary XML " + vm.ExceptionSummary());
  const auto parser_class = env->GetObjectClass(parser);
  const auto next = env->GetMethodID(parser_class, "next", "()I");
  int event = env->CallIntMethod(parser, next);
  while (event == 0 && !env->ExceptionCheck()) event = env->CallIntMethod(parser, next);
  Equal(event, 2, "AssetManager binary XML start tag");
  const auto get_name = env->GetMethodID(parser_class, "getName", kStringResult);
  auto name = static_cast<jstring>(env->CallObjectMethod(parser, get_name));
  const char* name_utf8 = env->GetStringUTFChars(name, nullptr);
  Expect(name_utf8 && std::string_view(name_utf8) == "manifest", "AssetManager manifest root element");
  env->ReleaseStringUTFChars(name, name_utf8);
  env->CallVoidMethod(parser, env->GetMethodID(parser_class, "close", "()V"));
  env->CallVoidMethod(manager, env->GetMethodID(manager_class, "close", "()V"));
  env->CallVoidMethod(apk, env->GetMethodID(apk_class, "close", "()V"));
  Expect(!env->ExceptionCheck(), vm.ExceptionSummary());
  env->PopLocalFrame(nullptr);
}

void Run(Vm& vm, char** argv) {
  CheckVerifiedLoad(vm, argv[1]);
  vm.LoadDexFile(argv[2]);
  CheckAttachedCallbackWaits(vm);
  CheckBuiltinGenericReflection();
  CheckPartitionedGc();
  CheckLargeHeapMinorGc();
  CheckSlidingWindowMinorGc();
  CheckMajorDeferral();
  CheckParkPermit(vm);
  vm.RegisterResourceNatives();
  CheckInterpretedWriteBarriers(vm);
  vm.Collect();
  CheckTier1(vm);
  CheckRuntime(vm);
  CheckCompactArrays(vm);
  const auto upper = [&](const char* signature, int code_point) {
    return vm.CallStatic("Ljava/lang/Character;", "isUpperCase", signature,
                         std::array{Value::Int(code_point)}).i();
  };
  Expect(upper("(C)Z", 0x2160) && !upper("(C)Z", 0x2170) && upper("(I)Z", 0x1d400),
         "Character.isUpperCase handles cased numerals and supplementary code points");
  CheckAssetManager(vm, argv[3]);
  GcStats first;
  GcStats last;
  for (int pass = 0; pass < 2; ++pass) {
    {
      ScopedHandleScope roots(vm);
      Object* input = roots.Hold(vm.CallStatic(kParseType, "forParsingWithoutPlatformCompat",
          "()Landroid/content/pm/parsing/result/ParseTypeImpl;").ref());
      CheckParsingHelpers(vm, input);
      CheckApks(vm, input, argv[3], argv[4], argv[5]);
    }
    last = vm.Collect();
    if (pass == 0) first = last;
  }
  Equal(last.live, first.live, "No managed objects retained by a second parse");
  Expect(last.reclaimed > first.reclaimed && first.collections > 3, "GC reclaimed parse objects before and after parsing");
  for (auto type : {kAssets, kXml, kStrings, kManager}) {
    Expect(vm.NativeCalls(type) > 0, std::string("Upstream JNI executed for ") + type);
  }
  std::printf("Upstream AOSP 17 parsed Base and Split and rejected FutureSdk (99 > 37)\n");
  std::printf("GC completed %zu collections, reclaimed %zu objects, and stabilized at %zu reachable objects\n",
              last.collections, last.reclaimed, last.live);
  std::printf("Dalvik opcodes: %zu supported, %zu exercised\n",
              Vm::SupportedOpcodeCount(), vm.ExecutedOpcodeCount());
}

}  // namespace
}  // namespace wa::interp::test

int main(int argc, char** argv) {
  using namespace wa::interp;
  if (argc != 6) {
    std::fprintf(stderr, "Expected two DEX paths and Base, Split and FutureSdk APK paths\n");
    return 1;
  }
  Vm vm({.gc_interval = 7, .hotness_threshold = test::kGates.size() + 1,
         .install_wasm = test::WasmExecutor()});
  try {
    test::CheckSandboxedCpuProfile();
    test::CheckAndroidUncaughtExceptionHandler();
    test::Run(vm, argv);
  } catch (const ManagedException&) {
    std::fprintf(stderr, "Uncaught Java exception: %s\n", vm.ExceptionSummary().c_str());
    return 1;
  } catch (const std::exception& e) {
    std::fprintf(stderr, "%s\n", e.what());
    return 1;
  }
}
