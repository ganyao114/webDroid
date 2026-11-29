#include "dex_wasm_jit.h"
#include "jni_bridge.h"

#include <algorithm>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <thread>

namespace {

using namespace wa::interp;
using namespace std::chrono_literals;

constexpr auto kProbe = "Lwasmandroid/jit/DexWasmProbe;";
constexpr auto kPeer = "Lwasmandroid/jit/DexWasmPeer;";
constexpr auto kCross = "(Lwasmandroid/jit/DexWasmPeer;I)I";

void Check(bool condition, std::string_view detail) {
  if (!condition) throw std::runtime_error(std::string(detail));
}

jint JNICALL NativeStep(JNIEnv*, jclass, jint input) { return input * 31 + 5; }
void JNICALL ExpireBudget(JNIEnv* env, jclass) {
  JniBridge::From(env).Vm().worker_deadline = std::chrono::steady_clock::now() - 1ms;
}

struct Fixture {
  Vm vm;
  Runtime& runtime;
  ScopedHandleScope roots;
  Object* peer;
  Object* override_peer;
  Object* text;
  Object* marker;

  Fixture(char** args, bool jit)
      : vm({.gc_interval = 1, .hotness_threshold = 3, .wasm_jit = jit, .capture_exception_stack = true,
            .browser_worker_scheduling = true}),
        runtime(JniBridge::From(vm.JniEnv()).Vm()), roots(vm) {
    vm.LoadDexFile(args[1]);
    vm.LoadFallbackDexFile(args[2]);
    vm.LoadDexFile(args[3]);
    vm.LoadDexFile(args[4]);
    peer = roots.Hold(vm.NewObject(kPeer));
    override_peer = roots.Hold(vm.NewObject(kProbe));
    text = roots.Hold(vm.NewString("abcdefg"));
    marker = roots.Hold(vm.NewObject("Ljava/lang/Object;"));
    auto* env = vm.JniEnv();
    auto cls = env->FindClass("wasmandroid/jit/DexWasmPeer");
    auto* step = reinterpret_cast<void*>(&NativeStep);
    auto* expire = reinterpret_cast<void*>(&ExpireBudget);
    vm.AddNativeAdapter(step, &NativeCall<&NativeStep>::Invoke);
    vm.AddNativeAdapter(expire, &NativeCall<&ExpireBudget>::Invoke);
    const JNINativeMethod methods[]{{"nativeStep", "(I)I", step}, {"expireWorkerBudget", "()V", expire}};
    Check(env->RegisterNatives(cls, methods, std::size(methods)) == JNI_OK, "Register the cross-DEX JNI methods");
    env->DeleteLocalRef(cls);
  }

  Value Call(std::string_view name, std::string_view shorty, std::initializer_list<Value> args = {}) {
    return vm.CallStatic(kProbe, name, shorty, args);
  }

  Method& MethodAt(std::string_view name, std::string_view signature, bool is_static = true,
                   std::string_view owner = kProbe) {
    return runtime.linker.FindMethod(runtime.linker.Resolve(owner), name, signature, is_static);
  }

  void Compiled(std::string_view name, std::string_view signature) {
    const auto& method = MethodAt(name, signature);
    Check(method.jit_slot && method.stats.tier1_hits, method.QualifiedName() + " did not execute in Wasm");
  }
};

void Arithmetic(Fixture& tier0, Fixture& jit) {
  const auto differential = [&](const char* name, const char* sig, std::initializer_list<Value> args) {
    const auto reference = tier0.Call(name, sig, args).bits();
    const auto compiled = jit.Call(name, sig, args).bits();
    Check(reference == compiled, name);
    return compiled;
  };
  const float nan = std::numeric_limits<float>::quiet_NaN();
  const float inf = std::numeric_limits<float>::infinity();
  for (int shift : {-1, 0, 1, 31, 32, 63, 64, 71}) {
    differential("intMath", "(III)I", {Value::Int(INT32_MIN), Value::Int(-1), Value::Int(shift)});
    differential("longMath", "(JJI)J", {Value::Long(INT64_MIN), Value::Long(-1), Value::Int(shift)});
    differential("intMath", "(III)I", {Value::Int(-117), Value::Int(7), Value::Int(shift)});
    differential("longMath", "(JJI)J", {Value::Long(INT64_MIN + 3), Value::Long(29), Value::Int(shift)});
    differential("compare", "(FFDDJJ)I",
                 {Value::Float(nan), Value::Float(2), Value::Double(-inf), Value::Double(inf),
                  Value::Long(shift), Value::Long(-1)});
    differential("compare", "(FFDDJJ)I",
                 {Value::Float(2), Value::Float(2), Value::Double(nan), Value::Double(-1),
                  Value::Long(shift), Value::Long(-1)});
    differential("remainder", "(FFDD)D",
                 {Value::Float(-13.25), Value::Float(2), Value::Double(6.125), Value::Double(-2)});
    differential("narrow", "(FD)J", {Value::Float(-3.9), Value::Double(3.9)});
    differential("wideCast", "(FD)J", {Value::Float(-13.75), Value::Double(8.875)});
    Check(differential("narrow", "(FD)J", {Value::Float(nan), Value::Double(inf)}) == INT32_MAX,
          "NaN converts to zero and positive overflow saturates");
    Check(differential("wideCast", "(FD)J", {Value::Float(-inf), Value::Double(nan)}) == (uint64_t{1} << 63),
          "Negative overflow saturates to Long.MIN_VALUE");
  }
  for (const auto& [name, sig] : {std::pair{"intMath", "(III)I"}, {"longMath", "(JJI)J"}, {"narrow", "(FD)J"},
                                  {"wideCast", "(FD)J"}, {"remainder", "(FFDD)D"}, {"compare", "(FFDDJJ)I"}})
    jit.Compiled(name, sig);

  const auto& math = jit.MethodAt("intMath", "(III)I");
  const auto hits = math.stats.tier1_hits;
  const auto args = {Value::Int(-4), Value::Int(3), Value::Int(7)};
  jit.vm.SetInlineCachesEnabled(false);
  differential("intMath", "(III)I", args);
  Check(math.stats.tier1_hits == hits, "Disabling caches runs the interpreter");
  jit.vm.SetInlineCachesEnabled(true);
  differential("intMath", "(III)I", args);
  Check(math.stats.tier1_hits == hits + 1, "Reenabling caches reuses the compiled method");
}

void MemoryAndTypes(Fixture& fixture) {
  const auto ref = Value::Ref(fixture.marker);
  const auto string = Value::Ref(fixture.text);
  auto& runtime = fixture.runtime;
  auto& vm = fixture.vm;
  auto* buffer = fixture.roots.Hold(runtime.NewDirectBuffer(4));
  auto* direct = vm.ReadField(buffer, "hb", "[B").ref();
  auto* ordinary = fixture.roots.Hold(runtime.NewArray(runtime.linker.Resolve("[B"), 4));
  auto* strings = fixture.roots.Hold(runtime.NewArray(runtime.linker.Resolve("[Ljava/lang/String;"), 1));
  auto* ints = fixture.roots.Hold(runtime.NewArray(runtime.linker.Resolve("[I"), 1));
  for (int i = 0; i < 8; ++i) {
    const int32_t input = 0x1234ff81 + i;
    const int64_t wide = 0x123456789abc0000LL + i;
    const int32_t byte = int8_t(input), small = int16_t(input), character = uint16_t(input);
    Check(fixture.Call("fields", "(IJLjava/lang/Object;)J", {Value::Int(input), Value::Long(wide), ref}).j() ==
              wide + 3LL * input + 5LL * small + 7LL * character + 11LL * byte + 13 * (input & 1) + 17,
          "Instance and static fields preserve bits, references and small types");
    const auto length = (input & 3) + 1;
    Check(fixture.Call("arrays", "(IJLjava/lang/Object;)J", {Value::Int(input), Value::Long(wide), ref}).j() ==
              wide + input + 1024 + 3 * byte + 5 * character + 7 * small + 11 * (input & 1) +
                  (length == 1 ? 0 : 13) + length,
          "Array variants and the DEX fill-array-data payload");
    for (Object* array : {ordinary, direct}) {
      Check(fixture.Call("byteArray", "([BII)I", {Value::Ref(array), Value::Int(i & 3), Value::Int(input)}).i()
                == 20 + byte,
            "The same entry reads and writes ordinary and direct byte arrays");
    }
    Check(fixture.Call("arrayFailures", "([Ljava/lang/Object;Ljava/lang/Object;[II)I",
                       {Value::Ref(strings), ref, Value::Ref(ints), Value::Int(-1)}).i() == 111,
          "ArrayStoreException, out-of-bounds and negative lengths");
    Check(fixture.Call("casts", "(Ljava/lang/Object;)I", {ref}).i() == -9 &&
              fixture.Call("casts", "(Ljava/lang/Object;)I", {string}).i() == 7 &&
              fixture.Call("casts", "(Ljava/lang/Object;)I", {Value{}}).i() == -7,
          "instanceof and checked casts");
    Check(fixture.Call("stringOps", "(Ljava/lang/String;I)I", {string, Value::Int(i % 7)}).i() == 77 + 'a' + i % 7,
          "String intrinsics preserve the index and UTF-16 content");
    Check(fixture.Call("stringFailures", "(Ljava/lang/String;I)I", {Value{}, Value::Int(0)}).i() == -2 &&
              fixture.Call("stringFailures", "(Ljava/lang/String;I)I", {string, Value::Int(7)}).i() == -3,
          "String intrinsic exceptions reach distinct handlers");
    Check(fixture.Call("literals", "(Ljava/lang/Object;)I", {ref}).i() == 7,
          "String and class literals, and filled-new-array");
  }
  auto empty = fixture.roots.Hold(vm.NewString(""));
  Check(fixture.Call("stringOps", "(Ljava/lang/String;I)I", {Value::Ref(empty), Value::Int(-1)}).i() == -1,
        "String.isEmpty skips charAt on an empty receiver");
  Check(fixture.Call("stringOps", "(Ljava/lang/String;I)I", {Value::Ref(fixture.roots.Hold(vm.NewString("中"))),
                                                         Value::Int(0)}).i() == 0x4e2d + 11,
        "String.charAt returns a full UTF-16 code unit");

  for (int i = 0; i < 4; ++i)
    Check(fixture.Call("lateField", "(Z)I", {Value::Int(0)}).i() == -1, "Warm the field access without resolving it");
  Check(vm.ReadStaticField(kProbe, "initialized", "I").i() == 0, "Compilation leaves class initialization pending");
  Check(fixture.Call("lateField", "(Z)I", {Value::Int(1)}).i() == 72 &&
            fixture.Call("lateField", "(Z)I", {Value::Int(1)}).i() == 73 &&
            vm.ReadStaticField(kProbe, "initialized", "I").i() == 1,
        "Unresolved static access initializes exactly once");

  for (const auto& [name, sig] : {std::pair{"fields", "(IJLjava/lang/Object;)J"},
      {"arrays", "(IJLjava/lang/Object;)J"}, {"byteArray", "([BII)I"}, {"lateField", "(Z)I"},
      {"casts", "(Ljava/lang/Object;)I"}, {"arrayFailures", "([Ljava/lang/Object;Ljava/lang/Object;[II)I"},
      {"stringOps", "(Ljava/lang/String;I)I"}, {"stringFailures", "(Ljava/lang/String;I)I"},
      {"literals", "(Ljava/lang/Object;)I"}})
    fixture.Compiled(name, sig);
}

std::vector<std::string> Uncaught(Fixture& fixture) {
  try {
    fixture.Call("crossDex", kCross, {Value::Ref(fixture.peer), Value::Int(0)});
  } catch (const ManagedException&) {
    Check(fixture.vm.ExceptionSummary() == "Ljava/lang/ArithmeticException;: / by zero", "Uncaught Java divide by zero");
    auto frames = fixture.vm.ExceptionStackTrace();
    fixture.vm.ClearException();
    return frames;
  }
  throw std::runtime_error("Division by zero returned");
}

void InvokesAndExceptions(Fixture& tier0, Fixture& jit) {
  const auto call = [&](Fixture& fixture, int value, bool overrides) {
    const auto result = fixture.Call("crossDex", kCross, {Value::Ref(overrides ? fixture.override_peer : fixture.peer),
                                                         Value::Int(value)});
    return result.i();
  };
  for (int value = 1; value <= 5; ++value) {
    // Make the callees hot before compiling a caller with populated invoke caches.
    jit.vm.CallStatic(kPeer, "mix", "(JI)J", std::array{Value::Long(value), Value::Int(value)});
    jit.vm.CallStatic(kPeer, "divide", "(II)I", std::array{Value::Int(30), Value::Int(value)});
    jit.vm.CallVirtual(jit.peer, "step", "(I)I", std::array{Value::Int(value)});
  }
  for (int i = 1; i <= 10; ++i) {
    const bool overrides = i > 6;
    Check(call(tier0, i, overrides) == call(jit, i, overrides), "Cross-DEX static, direct, virtual, interface, super, range and JNI");
    const auto args = [&](Fixture& fixture) {
      return fixture.Call("catches", "(Lwasmandroid/jit/DexWasmPeer;Ljava/lang/String;I)I",
                         {Value::Ref(fixture.peer), Value::Ref(fixture.text), Value::Int(i % 3 ? i : 0)}).i();
    };
    Check(args(tier0) == args(jit), "Nested multicatch and finally");
  }
  jit.Compiled("crossDex", kCross);
  jit.Compiled("catches", "(Lwasmandroid/jit/DexWasmPeer;Ljava/lang/String;I)I");
  Check(jit.MethodAt("mix", "(JI)J", true, kPeer).jit_kind == kDexWasmFast, "Fast cross-DEX callee");
  Check(jit.vm.ReadStaticField(kProbe, "finallyCount", "I").i() == 10, "Finally runs exactly once");
  const auto reference = Uncaught(tier0);
  const auto compiled = Uncaught(jit);
  Check(reference.size() >= 2 && reference == compiled, "Uncaught fast-callee and managed-caller DEX PCs match Tier 0");

  for (int i = 0; i < 8; ++i) {
    const auto lock = Value::Ref(jit.marker);
    Check(jit.Call("monitors", "(Ljava/lang/Object;Z)I", {lock, Value{}}).i() == 97, "Nested monitors");
    try {
      jit.Call("monitors", "(Ljava/lang/Object;Z)I", {lock, Value::Int(1)});
      throw std::runtime_error("Expected monitor exception");
    } catch (const ManagedException&) {
      Check(jit.vm.ExceptionSummary().starts_with("Ljava/lang/IllegalArgumentException;"), "Exception type in monitor");
      jit.vm.ClearException();
    }
    Check(!jit.marker->monitor_depth && !jit.runtime.linker.Resolve(kProbe).mirror->monitor_depth,
          "Explicit and implicit monitors are released on Java unwind");
  }
  jit.Compiled("monitors", "(Ljava/lang/Object;Z)I");
}

void LoopsAndCollection(Fixture& tier0, Fixture& jit) {
  const auto before = jit.vm.HeapStats().collections;
  for (int i = 0; i < 10; ++i) {
    const int32_t a = i - 5;
    constexpr int32_t keys[] = {-7003, 19, 30007, INT32_MAX};
    const auto args = {Value::Int(a), Value::Int(keys[i % 4])};
    Check(tier0.Call("switches", "(II)I", args).i() == jit.Call("switches", "(II)I", args).i(),
          "Packed and sparse switches");
    Check(tier0.Call("allocations", "(Ljava/lang/Object;I)I", {Value::Ref(tier0.marker), Value::Int(40 + i)}).i() ==
              jit.Call("allocations", "(Ljava/lang/Object;I)I", {Value::Ref(jit.marker), Value::Int(40 + i)}).i(),
          "References and reused primitive/wide locals survive collection and calls");
  }
  jit.Compiled("switches", "(II)I");
  jit.Compiled("allocations", "(Ljava/lang/Object;I)I");
  Check(jit.vm.HeapStats().collections > before, "Allocation pressure triggered non-moving GC");
  const auto count = {Value::Int(20'000)};
  Check(tier0.Call("hotLoop", "(I)I", count).i() == jit.Call("hotLoop", "(I)I", count).i(), "Backedge result");
  auto& loop = jit.MethodAt("hotLoop", "(I)I");
  Check(loop.jit_slot && loop.stats.invocations == 1, "Backedges can promote during the first invocation");
  Check(tier0.Call("hotLoop", "(I)I", count).i() == jit.Call("hotLoop", "(I)I", count).i(), "Compiled loop result");
  jit.Compiled("hotLoop", "(I)I");
}

void CooperativeWorkers(Fixture& fixture) {
  auto& vm = fixture.vm;
  auto& runtime = fixture.runtime;
  // Force these two entries before the first suspension. The runnable is Tier 0
  // initially, and the platform sleep/wait/park calls run below both JIT frames.
  for (const auto* method : {"workerParent", "workerChild"})
    runtime.PromoteDexWasm(fixture.MethodAt(method, "(II)I"));
  auto& child = fixture.MethodAt("workerChild", "(II)I");
  Check(child.jit_slot && fixture.MethodAt("workerParent", "(II)I").jit_slot, "Compile both frames before suspension");
  const auto stage = [&] { return vm.ReadStaticField(kProbe, "workerStage", "I").i(); };
  for (int mode = 0; mode <= 4; ++mode) {
    const int iterations = mode == 3 ? 2'000'000 : 100;
    fixture.Call("start", "(II)V", {Value::Int(mode), Value::Int(iterations)});
    vm.PumpManagedWorkers(8ms);
    Check(stage() == (mode == 3 ? 0 : 1), "Worker suspended before its final store");
    Check(std::ranges::any_of(runtime.workers, [&](const auto& worker) {
            return std::ranges::any_of(worker.frames, [&](const auto& frame) { return frame.method == &child; });
          }), "CaptureSuspendedFrames saved the compiled child");
    vm.Collect();
    fixture.Call("release", "(I)V", {Value::Int(mode)});
    for (int step = 0; step < 300 && stage() <= 1; ++step) {
      if (mode == 0 || mode == 4) std::this_thread::sleep_for(1ms);
      vm.PumpManagedWorkers(2ms);
    }
    Check(stage() == 99 + (mode == 4 ? 23 : 0) + iterations / 2,
          "Worker resumed at the suspended DEX instruction with its live references");
  }
}

void MainLoopBudget(Fixture& tier0, Fixture& jit) {
  auto& vm = jit.runtime;
  const Runtime::LoopDispatch dispatch{vm.active_trace, vm.call_depth};
  const auto iterations = {Value::Int(20'000)};
  vm.loop_dispatch = &dispatch;
  vm.foreground_message_deadline = std::chrono::steady_clock::now() - 1ms;
  try {
    jit.Call("hotLoop", "(I)I", iterations);
    throw std::runtime_error("Expected the main Looper to yield during a compiled backedge");
  } catch (const ForegroundDispatchPaused&) {
    Check(vm.suspended_main_dispatch && vm.suspended_main_dispatch->frames.size() == 1 &&
              vm.suspended_main_dispatch->frames.front().repeat_instruction,
          "Main Looper retained the compiled frame at a repeatable instruction");
  }
  vm.loop_dispatch = nullptr;
  vm.foreground_message_deadline.reset();
  vm.unwinding_main_wait = false;
  auto wait = std::exchange(vm.suspended_main_dispatch, std::nullopt);
  Check(tier0.Call("hotLoop", "(I)I", iterations).i() == vm.ResumeSuspendedLoop(wait->frames).i(),
        "Resumed main Looper loop matches the interpreter");
}

void GuestExit(Fixture& fixture) {
  fixture.runtime.PromoteDexWasm(fixture.MethodAt("exit", "()V"));
  Check(fixture.MethodAt("exit", "()V").jit_slot, "Compile the guest exit caller");
  try {
    fixture.Call("exit", "()V");
  } catch (const GuestProcessExit& exit) {
    Check(exit.status == 19 && fixture.MethodAt("exit", "()V").owner->fields.at("exitStage:I").value.i() == 0,
          "Guest exit bypasses Java catch and finally");
    return;
  }
  throw std::runtime_error("System.exit returned");
}

}  // namespace

int main(int argc, char** argv) {
  if (argc != 5) return 2;
  Fixture tier0(argv, false);
  Fixture jit(argv, true);
  try {
    Arithmetic(tier0, jit);
    MemoryAndTypes(jit);
    InvokesAndExceptions(tier0, jit);
    LoopsAndCollection(tier0, jit);
    CooperativeWorkers(jit);
    MainLoopBudget(tier0, jit);
    Check(!jit.runtime.jit_unwind && !jit.runtime.active_trace && !jit.runtime.register_top,
          "The compiled unwind channel and frame stack are empty");
    GuestExit(jit);
    std::cout << "Verified " << jit.vm.GetTier1Stats().compilations << " DEX-to-Wasm modules\n";
  } catch (const ManagedException&) {
    std::cerr << jit.vm.ExceptionSummary() << '\n' << tier0.vm.ExceptionSummary() << '\n';
    return 1;
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
