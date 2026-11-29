#include "dex_wasm_jit.h"
#include "jni_bridge.h"
#include "dex/standard_dex_file.h"

#include <algorithm>
#include <cmath>
#include <cstring>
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
constexpr auto kRange = "(IIIJI)I";
constexpr auto kRangeImpl = "Lwasmandroid/jit/DexWasmProbe$RangeImplementation;";

void Check(bool condition, std::string_view detail) {
  if (!condition) throw std::runtime_error(std::string(detail));
}

jint JNICALL NativeStep(JNIEnv*, jclass, jint input) { return input * 31 + 5; }
void JNICALL ExpireBudget(JNIEnv* env, jclass) {
  JniBridge::From(env).Vm().worker_deadline = std::chrono::steady_clock::now() - 1ms;
}
void JNICALL CollectNow(JNIEnv* env, jclass) {
  auto& runtime = JniBridge::From(env).Vm();
  runtime.heap.Collect(runtime);
}
jboolean JNICALL HasInlineFrame(JNIEnv* env, jclass) {
  const auto* trace = JniBridge::From(env).Vm().active_trace;
  return trace && trace->jit_frame && !trace->jit_frame->shadow;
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
    auto* collect = reinterpret_cast<void*>(&CollectNow);
    auto* inline_frame = reinterpret_cast<void*>(&HasInlineFrame);
    vm.AddNativeAdapter(step, &NativeCall<&NativeStep>::Invoke);
    vm.AddNativeAdapter(expire, &NativeCall<&ExpireBudget>::Invoke);
    vm.AddNativeAdapter(collect, &NativeCall<&CollectNow>::Invoke);
    vm.AddNativeAdapter(inline_frame, &NativeCall<&HasInlineFrame>::Invoke);
    const JNINativeMethod methods[]{{"nativeStep", "(I)I", step}, {"expireWorkerBudget", "()V", expire},
                                    {"collectNow", "()V", collect}, {"hasInlineFrame", "()Z", inline_frame}};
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

// Read instructions, skipping immediates so embedded addresses and offsets
// cannot masquerade as stores, calls, or branch instructions.
struct WasmBody {
  std::vector<uint8_t> ops;
  std::vector<uint32_t> calls;
  std::array<uint32_t, 4> locals{};

  explicit WasmBody(const DexWasmFunction& function) {
    auto bytes = std::span(function.body);
    const auto next = [&] {
      Check(!bytes.empty(), "Truncated generated Wasm body");
      const uint8_t byte = bytes.front();
      bytes = bytes.subspan(1);
      return byte;
    };
    const auto u32 = [&] {
      uint32_t result = 0;
      for (int shift = 0; shift <= 28; shift += 7) {
        const auto byte = next();
        result |= uint32_t(byte & 0x7f) << shift;
        if (!(byte & 0x80)) return result;
      }
      throw std::runtime_error("Invalid Wasm index");
    };
    for (auto groups = u32(); groups; --groups) {
      const auto count = u32();
      const auto type = next();
      Check(type >= 0x7c && type <= 0x7f, "Expected numeric Wasm locals");
      locals[0x7f - type] += count;
    }
    while (!bytes.empty()) {
      const auto op = next();
      ops.push_back(op);
      switch (op) {
        case 0x02: case 0x03: case 0x04: next(); break;  // block type
        case 0x0c: case 0x0d: case 0x20 ... 0x22: u32(); break;
        case 0x0e: {
          const auto labels = u32();
          for (uint32_t i = 0; i <= labels; ++i) u32();
          break;
        }
        case 0x10: calls.push_back(u32()); break;
        case 0x11: case 0x28 ... 0x3e: u32(); u32(); break;
        case 0x41: case 0x42: while (next() & 0x80) {} break;
        case 0xfc: if (u32() == 11) u32(); break;  // memory.fill memory index
        default: break;
      }
    }
  }

  size_t Count(uint8_t op) const { return std::ranges::count(ops, op); }
  size_t Calls(uint32_t import) const { return std::ranges::count(calls, import); }
};

DexWasmFunction Generated(Fixture& fixture, Method& method) {
  fixture.runtime.GetCodeCache(method).PrepareSites();
  auto code = CompileDexWasm(fixture.runtime, method);
  Check(code.has_value(), method.QualifiedName() + " did not emit Wasm");
  return std::move(*code);
}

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
              fixture.Call("stringFailures", "(Ljava/lang/String;I)I", {string, Value::Int(7)}).i() == -3 &&
              fixture.Call("stringFailures", "(Ljava/lang/String;I)I", {string, Value::Int(-1)}).i() == -3,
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

void LiveSpills(Fixture& jit) {
  auto& runtime = jit.runtime;
  auto& consecutive = jit.MethodAt("consecutiveBridges", "(Ljava/lang/Object;I)I");
  const auto args = {Value::Ref(jit.marker), Value::Int(57)};
  Check(jit.Call("consecutiveBridges", "(Ljava/lang/Object;I)I", args).i() == 88, "Warm consecutive collectors");
  runtime.PromoteDexWasm(consecutive);
  const auto code = Generated(jit, consecutive);
  const WasmBody body(code);
  Check(body.Calls(1) == 2, "Both explicit collectors use the invoke bridge");
  Check(body.Count(0x36) == 3, "One live primitive spill, one checkpoint store, and one return reference store");
  Check(code.roots.references.empty(),
        "Dead incoming reference is absent from GC maps");
  Check(jit.Call("consecutiveBridges", "(Ljava/lang/Object;I)I", args).i() == 88,
        "An unmodified value survives consecutive collections");
  for (int value : {1, 2, 3, 0, 0}) {
    Check(jit.Call("catchRoots", "(I)I", {Value::Int(value)}).i() == (value ? 9 / value : 137),
          "Catch-only reference survives GC and an exception from a direct call");
  }
  jit.Compiled("catchRoots", "(I)I");
}

void DynamicInvokes(Fixture& tier0, Fixture& jit) {
  auto& runtime = jit.runtime;
  for (const bool managed : {false, true}) {
    auto& caller = jit.MethodAt(managed ? "upgradeManaged" : "upgradeFast", "(I)I");
    auto& target = managed ? jit.MethodAt("managedSmall", "(I)I") : jit.MethodAt("divide", "(II)I", true, kPeer);
    const auto args = {Value::Int(7)};
    const auto expected = tier0.Call(caller.name, "(I)I", args).i();
    Check(jit.Call(caller.name, "(I)I", args).i() == expected, "Resolve callee without compiling");
    runtime.PromoteDexWasm(caller);
    const uint32_t caller_slot = caller.jit_slot;
    Check(caller_slot && !target.jit_slot && WasmBody(Generated(jit, caller)).Count(0x11),
          "Uncompiled resolved target has a dynamic call site");
    Check(jit.Call(caller.name, "(I)I", args).i() == expected && !target.DirectJitCalls(),
          "Slot zero invokes through the normal bridge");
    runtime.PromoteDexWasm(target);
    Check(target.jit_kind == (managed ? kDexWasmManaged : kDexWasmFast), "Expected callee entry kind");
    const auto reported = target.ReportStats();
    const auto native_invocations = target.stats.invocations;
    Check(jit.Call(caller.name, "(I)I", args).i() == expected && caller.jit_slot == caller_slot,
          "Caller enters newly installed callee from its original module");
    const auto updated = target.ReportStats();
    Check(target.DirectJitCalls() == 1 && target.stats.invocations == native_invocations &&
              updated.invocations == reported.invocations + 1 && updated.tier1_hits == reported.tier1_hits + 1 &&
              updated.returned == reported.returned + 1,
          "A direct invocation updates all public method counters once");
  }

  auto* operation = jit.roots.Hold(jit.vm.NewObject(kRangeImpl));
  auto* reference_op = tier0.roots.Hold(tier0.vm.NewObject(kRangeImpl));
  constexpr auto short_sig = "(Lwasmandroid/jit/DexWasmPeer;Lwasmandroid/jit/DexWasmProbe$RangeOp;I)I";
  constexpr auto range_sig = "(Lwasmandroid/jit/DexWasmPeer;Lwasmandroid/jit/DexWasmProbe$RangeOp;IJ)I";
  const auto invoke = [&](Fixture& fixture, Object* op, bool range, bool override) {
    const auto receiver = Value::Ref(override ? fixture.override_peer : fixture.peer);
    if (range) {
      const std::array args{receiver, Value::Ref(op), Value::Int(11), Value::Long(0x123456789abcL)};
      return fixture.vm.CallVirtual(fixture.override_peer, "rangeInvokes", range_sig, args).i();
    }
    const std::array args{receiver, Value::Ref(op), Value::Int(11)};
    return fixture.vm.CallVirtual(fixture.override_peer, "shortInvokes", short_sig, args).i();
  };
  jit.vm.SetDexWasmCompileBudget(0us);
  for (bool range : {false, true}) {
    Check(invoke(jit, operation, range, false) == invoke(tier0, reference_op, range, false),
          "Warm static, virtual, direct, super and interface sites");
  }
  jit.vm.SetDexWasmCompileBudget(std::nullopt);
  runtime.FlushDexWasm();
  const std::array batch{
      &jit.MethodAt("shortInvokes", short_sig, false), &jit.MethodAt("rangeInvokes", range_sig, false),
      &jit.MethodAt("directSmall", "(I)I", false), &jit.MethodAt("directRange", kRange, false),
      &jit.MethodAt("managedStaticRange", kRange), &jit.MethodAt("managedRange", kRange, false, kPeer),
      &jit.MethodAt("virtualSmall", "(I)I", false, kPeer), &jit.MethodAt("small", "(I)I", false, kRangeImpl),
      &jit.MethodAt("range", kRange, false, kRangeImpl)};
  const auto before = jit.vm.GetTier1Stats();
  for (auto* method : batch) {
    runtime.PromoteDexWasm(*method, /*immediate=*/false);
    Check(!method->jit_slot, "Queued entries remain in Tier 0");
  }
  runtime.FlushDexWasm();
  const auto installed = jit.vm.GetTier1Stats();
  Check(installed.modules == before.modules + 1 && installed.compilations == before.compilations + batch.size(),
        "One module installs all queued exports");
  for (size_t i = 0; i < batch.size(); ++i) {
    Check(batch[i]->jit_kind == kDexWasmManaged && batch[i]->jit_slot == before.compilations + i + 1,
          "Each batch export occupies a shared-table slot");
  }
  for (bool range : {false, true}) {
    Check(invoke(jit, operation, range, false) == invoke(tier0, reference_op, range, false),
          "Managed-to-managed invoke families and wide range operands");
  }
  for (auto* target : std::span(batch).subspan(2))
    Check(target->DirectJitCalls() > 0, target->QualifiedName() + " was entered without the invoke bridge");
  Check(batch[5]->DirectJitCalls() >= 2 && batch[6]->DirectJitCalls() == 2,
        "Super and virtual sites both reach managed implementations");
  Check(invoke(jit, operation, true, true) == invoke(tier0, reference_op, true, true),
        "An uncached override uses polymorphic dispatch");
  Check(!jit.MethodAt("managedRange", kRange, false).DirectJitCalls(),
        "The receiver guard avoids entering the cached target for an override");

  runtime.call_depth = Runtime::kMaxCallDepth - 1;
  try {
    jit.Call("upgradeFast", "(I)I", {Value::Int(7)});
    Check(false, "A direct invoke exceeded the call-depth limit");
  } catch (const ManagedException&) {
    Check(jit.vm.ExceptionSummary().starts_with("Ljava/lang/StackOverflowError;"), "Depth guard raises Java exception");
    jit.vm.ClearException();
  }
  runtime.call_depth = 0;
}

void InlineLeaves(Fixture& jit) {
  auto& runtime = jit.runtime;
  constexpr auto signature = "(Lwasmandroid/jit/DexWasmPeer;I)I";
  auto& caller = jit.MethodAt("inlineLeaves", signature);
  auto& getter = jit.MethodAt("readStored", "()I", false, kPeer);
  auto& setter = jit.MethodAt("setStored", "(I)V", false, kPeer);
  auto& arithmetic = jit.MethodAt("leafStatic", "(I)I");
  Check(jit.Call("inlineLeaves", signature, {Value::Ref(jit.peer), Value::Int(5)}).i() == 31, "Warm leaf sites");
  for (auto* target : {&getter, &setter, &arithmetic}) {
    runtime.PromoteDexWasm(*target);
    Check(target->jit_kind == kDexWasmFast, "Getter, setter and arithmetic are fast leaves");
  }
  runtime.PromoteDexWasm(caller);
  const WasmBody body(Generated(jit, caller));
  Check(caller.jit_slot && !body.Count(0x11) && !body.Calls(10), "Leaf bodies need no table dispatch");
  Check(jit.Call("inlineLeaves", signature, {Value::Ref(jit.peer), Value::Int(-8)}).i() == -21 &&
            getter.DirectJitCalls() == 1 && setter.DirectJitCalls() == 1 && arithmetic.DirectJitCalls() == 1,
        "Static arithmetic and guarded field reads and writes execute inside the caller");
  Check(jit.Call("inlineLeaves", signature, {Value::Ref(jit.override_peer), Value::Int(1)}).i() == 38 &&
            getter.DirectJitCalls() == 1 && setter.DirectJitCalls() == 1,
        "Inlining falls back for a different receiver class");
}

void InlineObjects(Fixture& jit) {
  auto& runtime = jit.runtime;
  const auto peer = Value::Ref(jit.peer);
  const auto subclass = Value::Ref(jit.override_peer);
  const auto class_sig = "(Ljava/lang/Object;)Ljava/lang/Class;";
  const auto constant_sig = "(Z)Ljava/lang/Object;";
  const auto type_sig = "(Ljava/lang/Object;)Z";
  const auto cast_sig = "(Ljava/lang/Object;)Lwasmandroid/jit/DexWasmPeer;";
  auto* literal = jit.Call("constant", constant_sig, {Value{}}).ref();
  auto* mirror = jit.Call("constant", constant_sig, {Value::Int(1)}).ref();
  auto* peer_class = jit.Call("classOf", class_sig, {peer}).ref();
  Check(jit.Call("isPeer", type_sig, {peer}).i() == 1 && jit.Call("asPeer", cast_sig, {peer}).ref() == jit.peer,
        "Resolve type sites");
  for (auto* method : {&jit.MethodAt("constant", constant_sig), &jit.MethodAt("classOf", class_sig),
                       &jit.MethodAt("isPeer", type_sig), &jit.MethodAt("asPeer", cast_sig)}) {
    runtime.PromoteDexWasm(*method);
    Check(method->jit_slot, "Install compiled object operation");
  }
  const WasmBody constants(Generated(jit, jit.MethodAt("constant", constant_sig)));
  Check(!constants.Calls(0), "Resolved constant references require no operation bridge");
  jit.vm.Collect();
  Check(jit.Call("constant", constant_sig, {Value{}}).ref() == literal &&
            jit.Call("constant", constant_sig, {Value::Int(1)}).ref() == mirror,
        "Embedded literals and class mirrors remain rooted");
  auto& get_class = jit.MethodAt("getClass", "()Ljava/lang/Class;", false, "Ljava/lang/Object;");
  const auto calls = get_class.stats.invocations;
  Check(jit.Call("classOf", class_sig, {peer}).ref() == peer_class && get_class.stats.invocations == calls,
        "Object.getClass reads the cached mirror directly");
  Check(jit.Call("classOf", class_sig, {subclass}).ref() == jit.override_peer->type->mirror &&
            get_class.stats.invocations == calls + 1,
        "Object.getClass handles a different receiver and missing mirrors");
  Check(jit.Call("isPeer", type_sig, {peer}).i() == 1 && jit.Call("isPeer", type_sig, {subclass}).i() == 1 &&
            jit.Call("isPeer", type_sig, {Value{}}).i() == 0 &&
            jit.Call("isPeer", type_sig, {Value::Ref(jit.text)}).i() == 0 &&
            jit.Call("asPeer", cast_sig, {subclass}).ref() == jit.override_peer &&
            !jit.Call("asPeer", cast_sig, {Value{}}).ref(),
        "Null, exact-class and assignable-subclass paths");
  for (bool cast : {false, true}) {
    try {
      if (cast) jit.Call("asPeer", cast_sig, {Value::Ref(jit.text)});
      else jit.Call("classOf", class_sig, {Value{}});
      Check(false, "Expected type-operation exception");
    } catch (const ManagedException&) {
      Check(jit.vm.ExceptionSummary().starts_with(cast ? "Ljava/lang/ClassCastException;"
                                                       : "Ljava/lang/NullPointerException;"),
            "Type fast paths preserve exceptions");
      jit.vm.ClearException();
    }
  }
}

void NumericAndKotlinIntrinsics(Fixture& tier0, Fixture& jit) {
  constexpr auto int_sig = "(III)I";
  constexpr auto long_sig = "(IJJ)J";
  constexpr auto kotlin_sig = "(Ljava/lang/Object;Ljava/lang/Object;)I";
  using V = Value;
  const auto compare = [&](const char* name, const char* signature, std::initializer_list<V> args) {
    const auto expected = tier0.Call(name, signature, args).bits();
    const auto actual = jit.Call(name, signature, args).bits();
    Check(actual == expected || (std::string_view(name) == "mathDouble" && args.begin()->i() == 3 &&
              std::isnan(std::bit_cast<double>(actual)) && std::isnan(std::bit_cast<double>(expected))), name);
  };
  const auto exercise = [&] {
    for (int op = 0; op <= 5; ++op) {
      for (int32_t a : {INT32_MIN, -178, 0, 0x10000, INT32_MAX})
        compare("mathInt", int_sig, {V::Int(op), V::Int(a), V::Int(17)});
      for (int64_t a : {int64_t{INT64_MIN}, int64_t{-257}, int64_t{0}, int64_t{1} << 59, int64_t{INT64_MAX}})
        compare("mathLong", long_sig, {V::Int(op), V::Long(a), V::Long(-37)});
    }
    for (int op = 0; op <= 4; ++op) {
      for (const uint32_t bits : {0u, 0x80000000u, 0x7fc01111u, 0xbf800000u, 0x40a00000u, 0x7f800000u}) {
        compare("mathFloat", int_sig, {V::Int(op), V::Bits(bits), V::Bits(0x80000000u)});
        compare("mathFloat", int_sig, {V::Int(op), V::Bits(bits), V::Bits(0x7fc02222u)});
      }
      for (const uint64_t bits : {0ull, 0x8000000000000000ull, 0x7ff8000000000011ull,
                                 0xbff0000000000000ull, 0x4022000000000000ull, 0x7ff0000000000000ull}) {
        compare("mathDouble", long_sig, {V::Int(op), V::Bits(bits), V::Bits(0x8000000000000000ull)});
        compare("mathDouble", long_sig, {V::Int(op), V::Bits(bits), V::Bits(0x7ff8000000000022ull)});
      }
    }
  };
  jit.vm.SetDexWasmCompileBudget(0us);
  exercise();
  const auto object = V::Ref(jit.marker);
  Check(jit.Call("kotlinChecks", kotlin_sig, {object, object}).i() == 1, "Resolve Kotlin checks");
  jit.vm.SetDexWasmCompileBudget(std::nullopt);
  for (const auto& [name, sig] : {std::pair{"mathInt", int_sig}, {"mathLong", long_sig},
                                   {"mathFloat", int_sig}, {"mathDouble", long_sig}}) {
    auto& method = jit.MethodAt(name, sig);
    jit.runtime.PromoteDexWasm(method);
    Check(method.jit_slot, method.QualifiedName() + " did not compile");
  }
  const WasmBody ints(Generated(jit, jit.MethodAt("mathInt", int_sig)));
  const WasmBody longs(Generated(jit, jit.MethodAt("mathLong", long_sig)));
  const WasmBody floats(Generated(jit, jit.MethodAt("mathFloat", int_sig)));
  const WasmBody doubles(Generated(jit, jit.MethodAt("mathDouble", long_sig)));
  for (uint8_t op : {0x67, 0x68, 0x69}) Check(ints.Count(op), "Native i32 bit counting");
  for (uint8_t op : {0x79, 0x7a, 0x7b}) Check(longs.Count(op), "Native i64 bit counting");
  for (uint8_t op : {0x8b, 0x96, 0x97}) Check(floats.Count(op), "Native f32 math");
  for (uint8_t op : {0x99, 0x9f, 0xa4, 0xa5}) Check(doubles.Count(op), "Native f64 math");
  exercise();

  jit.runtime.PromoteDexWasm(jit.MethodAt("kotlinChecks", kotlin_sig));
  const auto kotlin = "Lkotlin/jvm/internal/Intrinsics;";
  auto& parameter = jit.MethodAt("checkNotNullParameter", "(Ljava/lang/Object;Ljava/lang/String;)V", true, kotlin);
  auto& expression = jit.MethodAt("checkNotNullExpressionValue", "(Ljava/lang/Object;Ljava/lang/String;)V", true, kotlin);
  const auto parameter_calls = parameter.ReportStats().invocations;
  const auto expression_calls = expression.ReportStats().invocations;
  Check(jit.Call("kotlinChecks", kotlin_sig, {object, object}).i() == 1 &&
            parameter.ReportStats().invocations == parameter_calls &&
            expression.ReportStats().invocations == expression_calls,
        "Kotlin non-null checks finish inside Wasm");
  Check(jit.Call("kotlinChecks", kotlin_sig, {V{}, object}).i() == 9 &&
            jit.Call("kotlinChecks", kotlin_sig, {object, V{}}).i() == 10 &&
            parameter.ReportStats().invocations == parameter_calls + 1 &&
            expression.ReportStats().invocations == expression_calls + 1,
        "Each null check invokes Kotlin's throw path");
}

void StructuredAndWideLoops(Fixture& tier0, Fixture& jit) {
  for (const auto& [name, sig] : {std::pair{"wideLoop", "(JI)J"}, {"doubleLoop", "(DI)D"},
                                   {"mixedWidths", "(JI)J"}, {"nestedLoops", "(II)I"}})
    jit.runtime.PromoteDexWasm(jit.MethodAt(name, sig));
  for (int count : {0, 1, 17, 53, 119}) {
    using V = Value;
    const auto compare = [&](const char* name, const char* signature, std::initializer_list<V> args) {
      Check(tier0.Call(name, signature, args).bits() == jit.Call(name, signature, args).bits(), name);
    };
    compare("wideLoop", "(JI)J", {V::Bits(0xdeadbeef12345678ull), V::Int(count)});
    compare("doubleLoop", "(DI)D", {V::Double(-12.375), V::Int(count)});
    compare("mixedWidths", "(JI)J", {V::Bits(0xdeadbeef12345678ull), V::Int(count)});
    for (int stop : {-3, 0, 7})
      compare("nestedLoops", "(II)I", {V::Int(count), V::Int(stop)});
  }
  const WasmBody wide(Generated(jit, jit.MethodAt("wideLoop", "(JI)J")));
  const WasmBody real(Generated(jit, jit.MethodAt("doubleLoop", "(DI)D")));
  const WasmBody mixed(Generated(jit, jit.MethodAt("mixedWidths", "(JI)J")));
  const WasmBody nested(Generated(jit, jit.MethodAt("nestedLoops", "(II)I")));
  Check(wide.locals[1] > 3 && real.locals[3], "Exclusive register pairs get i64 and f64 locals");
  Check(mixed.locals[1] == 4 && mixed.Count(0x84),
        "A register reused at both widths keeps its split representation");
  Check(wide.Count(0x03) == 1 && wide.Count(0x0d) && !wide.Count(0x0e),
        "A natural loop branches inside its structured Wasm loop");
  Check(nested.Count(0x03) >= 3 && nested.Count(0x0e) == 1,
        "Nested loops use structured branches and only the exception needs dispatch");
}

void LargeMethods(Fixture& jit) {
  constexpr uint16_t registers = 4'608;
  constexpr uint32_t units = 14'000;
  using CodeItem = art::StandardDexFile::CodeItem;
  constexpr auto header_bytes = CodeItem::InsnsOffset();
  std::vector<uint32_t> storage((header_bytes + units * sizeof(uint16_t) + 3) / 4);
  auto* bytes = reinterpret_cast<uint8_t*>(storage.data());
  std::memcpy(bytes + CodeItem::RegistersSizeOffset(), &registers, sizeof(registers));
  // The instruction count is the last word in a standard DEX code item header.
  std::memcpy(bytes + header_bytes - sizeof(units), &units, sizeof(units));
  auto* insns = reinterpret_cast<uint16_t*>(bytes + header_bytes);
  insns[0] = art::Instruction::CONST_16;
  insns[1] = 137;
  insns[units - 1] = art::Instruction::RETURN;

  auto& runtime = jit.runtime;
  Method method{&runtime.linker.Resolve(kProbe), "largeBody", "()I", "I", art::kAccStatic};
  method.code = reinterpret_cast<const art::dex::CodeItem*>(storage.data());
  runtime.GetCodeCache(method);
  Check(!runtime.ShouldPromoteDex(method, runtime.options.hotness_threshold) &&
            runtime.ShouldPromoteDex(method, units),
        "Large bodies require additional invocations");
  method.name = "<clinit>";
  method.jit_loop_credit = units;
  Check(!runtime.ShouldPromoteDex(method, 1), "One-shot initializers do not promote on backedges");
  method.name = "largeBody";
  runtime.PromoteDexWasm(method);
  Check(method.jit_slot && method.jit_entry->registers == registers && runtime.Invoke(method, nullptr, {}).i() == 137,
        "A large body and register file compile and execute through the ordinary entry point");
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
  Check(fixture.Call("workerParent", "(II)I", {Value::Int(5), Value{}}).i() == 99, "Resolve the lightweight worker path");
  for (const auto* method : {"workerParent", "workerChild"})
    runtime.PromoteDexWasm(fixture.MethodAt(method, "(II)I"));
  auto& child = fixture.MethodAt("workerChild", "(II)I");
  auto& inline_worker = fixture.MethodAt("inlineWorker", "(I)I");
  runtime.PromoteDexWasm(inline_worker);
  Check(child.jit_slot && fixture.MethodAt("workerParent", "(II)I").jit_slot, "Compile both frames before suspension");
  const auto stage = [&] { return vm.ReadStaticField(kProbe, "workerStage", "I").i(); };
  for (int mode = 0; mode <= 5; ++mode) {
    const int iterations = mode == 3 ? 2'000'000 : 100;
    fixture.Call("start", "(II)V", {Value::Int(mode), Value::Int(iterations)});
    vm.PumpManagedWorkers(8ms);
    Check(stage() == (mode == 3 ? 0 : 1), "Worker suspended before its final store");
    Check(std::ranges::any_of(runtime.workers, [&](const auto& worker) {
            return std::ranges::any_of(worker.frames, [&](const auto& frame) {
              return frame.method == (mode == 5 ? &inline_worker : &child);
            });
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
    DynamicInvokes(tier0, jit);
    LiveSpills(jit);
    InlineLeaves(jit);
    InlineObjects(jit);
    NumericAndKotlinIntrinsics(tier0, jit);
    StructuredAndWideLoops(tier0, jit);
    LargeMethods(jit);
    InvokesAndExceptions(tier0, jit);
    LoopsAndCollection(tier0, jit);
    CooperativeWorkers(jit);
    MainLoopBudget(tier0, jit);
    Check(!jit.runtime.jit_unwind && !jit.runtime.active_trace && !jit.runtime.register_top,
          "The compiled unwind channel and frame stack are empty");
    GuestExit(jit);
    const auto stats = jit.vm.GetTier1Stats();
    std::cout << "Verified 14 DEX-to-Wasm test groups with " << stats.compilations
              << " compiled methods in " << stats.modules << " modules\n";
  } catch (const ManagedException&) {
    std::cerr << jit.vm.ExceptionSummary() << '\n' << tier0.vm.ExceptionSummary() << '\n';
    return 1;
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
