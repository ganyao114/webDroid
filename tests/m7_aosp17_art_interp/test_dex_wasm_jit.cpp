#include "dex_wasm_jit.h"
#include "dex_wasm_cache.h"
#include "jni_bridge.h"
#include "dex/dex_file.h"
#include "dex/standard_dex_file.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <thread>

#include <emscripten/emscripten.h>

namespace {

using namespace wa::interp;
using namespace std::chrono_literals;

constexpr auto kProbe = "Lwasmandroid/jit/DexWasmProbe;";
constexpr auto kPeer = "Lwasmandroid/jit/DexWasmPeer;";
constexpr auto kCross = "(Lwasmandroid/jit/DexWasmPeer;I)I";
constexpr auto kRange = "(IIIJI)I";
constexpr auto kRangeImpl = "Lwasmandroid/jit/DexWasmProbe$RangeImplementation;";
constexpr uint32_t kTryAllocateImport = 10, kStringHashImport = 11, kStringEqualsImport = 12,
                   kWriteBarrierImport = 13, kManagedDispatchImport = 14;

EM_JS(int, TestDexWasmCache, (int mode), {
  if (mode === 0) {
    const records = Module['testDexRecords'] = new Map();
    Module['waJavaJitCache'] = { put(dex, method, bytes) {
      if (!records.has(dex)) records.set(dex, new Map());
      records.get(dex).set(method, bytes);
    } };
  } else if (mode === 1) {
    const seed = process.env.WA_TEST_JAVA_JIT_SEED;
    if (seed) {
      const records = [...Module['testDexRecords']].flatMap(([dex, methods]) => [...methods].map(([id, bytes]) =>
        [dex, id, Buffer.from(bytes).toString('base64')]));
      require('node:fs').writeFileSync(seed, JSON.stringify(records));
    }
    const restore = process.env.WA_TEST_JAVA_JIT_RELOAD;
    const records = restore ? new Map() : structuredClone(Module['testDexRecords']);
    if (restore) {
      for (const [dex, id, body] of JSON.parse(require('node:fs').readFileSync(restore, 'utf8'))) {
        if (!records.has(dex)) records.set(dex, new Map());
        records.get(dex).set(id, Buffer.from(body, 'base64'));
      }
    }
    Module['waJavaJitCache'] = { loaded: true, get: (dex, id) => records.get(dex)?.get(id),
      discard: (dex, id) => records.get(dex)?.delete(id), put() {} };
  } else if (mode === 2) {
    delete Module['waJavaJitCache'];
    delete Module['testDexRecords'];
  } else {
    return Module['testDexRecords'].size;
  }
  return 0;
});

EM_JS(double, PromotionCpuMicros, (), {
  const usage = process.threadCpuUsage?.() ?? process.cpuUsage();
  return usage.user + usage.system;
});

EM_JS(void, ReplaceTestDexWasmRecord, (uint32_t checksum, uint32_t dexSize, uint32_t method,
                                      const uint8_t* bytes, size_t size), {
  const cache = Module['waJavaJitCache'];
  const get = cache.get;
  const discard = cache.discard;
  const prefix = `${dexSize}:${checksum}:`;
  const matches = (dex, id) => id === method && dex.startsWith(prefix);
  const invalid = HEAPU8.slice(bytes >>> 0, (bytes >>> 0) + size);
  cache.get = (dex, id) => matches(dex, id) ? get(dex, id) && invalid : get(dex, id);
  cache.discard = (dex, id) => {
    discard(dex, id);
    if (matches(dex, id)) cache.get = get;
  };
});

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

  Fixture(char** args, bool jit, size_t max_call_depth = Options::kDefaultMaxCallDepth)
      : vm({.gc_interval = 1, .max_call_depth = max_call_depth, .hotness_threshold = 3, .wasm_jit = jit,
            .capture_exception_stack = true,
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
  size_t memory_copies = 0;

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
        case 0xfc: {
          const auto subop = u32();
          if (subop == 10) {
            ++memory_copies;
            u32();
            u32();
          } else if (subop == 11) {
            u32();
          }
          break;
        }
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

void UnaryArithmetic(Fixture& jit) {
  using I = art::Instruction;
  using CodeItem = art::StandardDexFile::CodeItem;
  struct Case {
    I::Code opcode;
    const char* signature;
    const char* shorty;
    Value input, expected;
  };
  const Case cases[] = {
      {I::NEG_INT, "(I)I", "II", Value::Int(29), Value::Int(-29)},
      {I::NOT_INT, "(I)I", "II", Value::Int(29), Value::Int(~29)},
      {I::NEG_LONG, "(J)J", "JJ", Value::Long(INT64_MIN), Value::Long(INT64_MIN)},
      {I::NOT_LONG, "(J)J", "JJ", Value::Long(INT64_MIN), Value::Long(INT64_MAX)},
      {I::NEG_FLOAT, "(F)F", "FF", Value::Float(0.0f), Value::Float(-0.0f)},
      {I::NEG_DOUBLE, "(D)D", "DD", Value::Double(1.75), Value::Double(-1.75)},
  };
  auto& runtime = jit.runtime;
  for (const auto& test : cases) {
    const uint16_t registers = test.shorty[0] == 'J' || test.shorty[0] == 'D' ? 2 : 1;
    constexpr uint32_t units = 2;
    constexpr auto header_bytes = CodeItem::InsnsOffset();
    std::array<uint32_t, (header_bytes + units * sizeof(uint16_t)) / 4> storage{};
    auto* bytes = reinterpret_cast<uint8_t*>(storage.data());
    std::memcpy(bytes + CodeItem::RegistersSizeOffset(), &registers, sizeof(registers));
    std::memcpy(bytes + CodeItem::InsSizeOffset(), &registers, sizeof(registers));
    std::memcpy(bytes + header_bytes - sizeof(units), &units, sizeof(units));
    const uint16_t insns[]{static_cast<uint16_t>(test.opcode),
                           static_cast<uint16_t>(registers == 2 ? I::RETURN_WIDE : I::RETURN)};
    std::memcpy(bytes + header_bytes, insns, sizeof(insns));
    Method method{&runtime.linker.Resolve(kProbe), "unary", test.signature, test.shorty, art::kAccStatic};
    method.code = reinterpret_cast<const art::dex::CodeItem*>(storage.data());
    runtime.PromoteDexWasm(method);
    Check(method.jit_slot, "Unary DEX opcode emits a valid Wasm function");
    Check(runtime.Invoke(method, nullptr, std::span(&test.input, 1)).bits() == test.expected.bits(),
          "Compiled unary DEX opcode preserves Java arithmetic");
  }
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

void CompactArrays(Fixture& tier0, Fixture& jit) {
  constexpr auto floats = "([FIIF)F";
  constexpr auto doubles = "([DIID)D";
  constexpr auto longs = "([JIIJ)J";
  constexpr auto subwords = "([B[C[SIII)I";
  constexpr auto matrix = "([[Ljava/lang/Object;[Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;";
  constexpr auto arrays = "(IJLjava/lang/Object;)J";
  auto check = [&](Fixture& fixture) {
    ScopedHandleScope roots(fixture.vm);
    auto& rt = fixture.runtime;
    const auto make = [&](const char* type) { return roots.Hold(rt.NewArray(rt.linker.Resolve(type), 3)); };
    auto* fa = make("[F");
    auto* da = make("[D");
    auto* la = make("[J");
    auto* ba = make("[B");
    auto* ca = make("[C");
    auto* sa = make("[S");
    const auto ref = Value::Ref(fixture.marker);
    for (int i = 0; i < 6; ++i) {
      const auto index = Value::Int(1);
      const auto f = Value::Bits(i % 2 ? 0x7fc01234u : 0x80000000u);
      const auto d = Value::Bits(i % 2 ? 0x7ff8000000abc123ull : 0x8000000000000000ull);
      const auto l = Value::Bits(0xfedcba9876543210ull + i);
      Check(fixture.Call("floatArray", floats, {Value::Ref(fa), index, index, f}).bits() == f.bits() &&
                fixture.Call("doubleArray", doubles, {Value::Ref(da), index, index, d}).bits() == d.bits(),
            "DEX float and double array ops preserve NaN payloads and negative zero");
      Check(fixture.Call("longArray", longs, {Value::Ref(la), index, index, l}).bits() == l.bits() &&
                la->GetArrayElement(1).bits() == l.bits() && la->GetArrayElement(0).bits() == 0,
            "DEX long array ops preserve all 64 bits");
      Check(fa->PrimitiveArrayBytes().size() == 12 && da->PrimitiveArrayBytes().size() == 24 &&
                fa->GetArrayElement(1).bits() == f.bits() && da->GetArrayElement(1).bits() == d.bits() &&
                fa->GetArrayElement(0).bits() == 0 && da->GetArrayElement(2).bits() == 0,
            "Float and double elements use exact strides without touching neighbors");

      const int32_t input = 0x1234ff81 + i;
      Check(fixture.Call("subwordArrays", subwords,
                        {Value::Ref(ba), Value::Ref(ca), Value::Ref(sa), index, index, Value::Int(input)}).i() ==
                int8_t(input) + 3 * uint16_t(input) + 5 * int16_t(input),
            "DEX narrow array loads extend from their stored widths");
      const int64_t wide = 0xfedcba987654321LL;
      const auto length = (input & 3) + 1;
      Check(fixture.Call("arrays", arrays, {Value::Int(input), Value::Long(wide), ref}).j() ==
                wide + input + 1024 + 3 * int8_t(input) + 5 * uint16_t(input) + 7 * int16_t(input) +
                    11 * (input & 1) + (length == 1 ? 0 : 13) + length,
            "DEX extends byte and short with sign and boolean and char with zeroes");

      auto* grid = make("[[Ljava/lang/Object;");
      Object* row;
      Object* child;
      {
        ScopedHandleScope temporary(fixture.vm);
        row = temporary.Hold(rt.NewArray(rt.linker.Resolve("[Ljava/lang/Object;"), 2));
        child = temporary.Hold(fixture.vm.NewString("held by a nested array"));
        Check(fixture.Call("matrix", matrix, {Value::Ref(grid), Value::Ref(row), Value::Ref(child)}).ref() == child,
              "DEX loads and stores packed reference and multidimensional arrays");
      }
      fixture.vm.Collect();
      Check(grid->ReferenceArray().size_bytes() == 3 * sizeof(Object*) && grid->ReferenceArray()[1] == row &&
                !grid->ReferenceArray()[0] && row->ReferenceArray()[1] == child && child->type &&
                child->text == u"held by a nested array", "Only the reference arrays retain the row and string");
    }
    constexpr uint64_t first[]{0xffffff80, 0xfffe, 0x81234567, 0xfedcba9876543210};
    constexpr uint64_t last[]{0xffffff85, 0x9876, 11281, 0x1234567890};
    for (int repeat = 0; repeat < 5; ++repeat) {
      auto* filled = roots.Hold(fixture.Call("fillArrays", "()[Ljava/lang/Object;").ref());
      Check(filled && filled->ArrayLength() == 4, "All fill-array-data results are returned");
      for (size_t i = 0; i < filled->ArrayLength(); ++i) {
        const auto* array = filled->ReferenceArray()[i];
        Check(array && array->ArrayLength() == 8 && array->PrimitiveArrayBytes().size() == (size_t{8} << i) &&
                  array->GetArrayElement(0).bits() == first[i] && array->GetArrayElement(7).bits() == last[i],
              "DEX fill-array-data initializes an entire contiguous 1-, 2-, 4- or 8-byte array");
      }
    }
  };
  check(tier0);
  check(jit);
  for (const auto& [name, sig] : {std::pair{"arrays", arrays}, {"floatArray", floats}, {"doubleArray", doubles},
                                 {"longArray", longs}, {"subwordArrays", subwords}, {"matrix", matrix},
                                 {"fillArrays", "()[Ljava/lang/Object;"}})
    jit.Compiled(name, sig);
  const WasmBody integer_ops(Generated(jit, jit.MethodAt("subwordArrays", subwords)));
  Check(integer_ops.Count(0x2c) && integer_ops.Count(0x2d) && integer_ops.Count(0x2e) &&
            integer_ops.Count(0x2f) && integer_ops.Count(0x3a) == 1 && integer_ops.Count(0x3b) == 2,
        "Wasm uses signed and unsigned subword loads and packed subword stores");
  const WasmBody float_ops(Generated(jit, jit.MethodAt("floatArray", floats)));
  const WasmBody double_ops(Generated(jit, jit.MethodAt("doubleArray", doubles)));
  Check(float_ops.Count(0x28) && float_ops.Count(0x36) && double_ops.Count(0x29) && double_ops.Count(0x37),
        "Float and double arrays use Wasm i32 and i64 memory lanes");
  Check(WasmBody(Generated(jit, jit.MethodAt("fillArrays", "()[Ljava/lang/Object;"))).memory_copies == 4,
        "Every payload width uses Wasm bulk memory");
}

void ArrayCopies(Fixture& tier0, Fixture& jit) {
  constexpr auto signature = "(Ljava/lang/Object;ILjava/lang/Object;II)V";
  for (auto* fixture : {&tier0, &jit}) {
    ScopedHandleScope roots(fixture->vm);
    auto& rt = fixture->runtime;
    const auto make = [&](const char* type) { return roots.Hold(rt.NewArray(rt.linker.Resolve(type), 5)); };
    const auto copy = [&](Object* src, int from, Object* dst, int to, int count) {
      fixture->Call("copyArray", signature,
                    {Value::Ref(src), Value::Int(from), Value::Ref(dst), Value::Int(to), Value::Int(count)});
    };
    const auto fails = [&](std::string_view type, Object* src, int from, Object* dst, int to, int count) {
      try {
        copy(src, from, dst, to, count);
      } catch (const ManagedException&) {
        Check(fixture->vm.ExceptionSummary().starts_with(type), type);
        fixture->vm.ClearException();
        return;
      }
      throw std::runtime_error("Expected an arraycopy exception");
    };
    auto* ints = make("[I");
    copy(ints, 5, ints, 5, 0);
    if (fixture == &jit) rt.PromoteDexWasm(fixture->MethodAt("copyArray", signature));
    const auto& builtin = fixture->MethodAt("arraycopy", signature, true, "Ljava/lang/System;");
    const auto calls = builtin.stats.invocations;
    copy(ints, 5, ints, 5, 0);
    for (auto type : {"[Z", "[B", "[S", "[C", "[I", "[F", "[J", "[D"}) {
      auto* array = make(type);
      for (int i = 0; i < 5; ++i) rt.StoreArrayElement(*array, i, Value::Int(i + 1));
      const auto first = array->GetArrayElement(0).bits();
      const auto fourth = array->GetArrayElement(3).bits();
      copy(array, 0, array, 1, 4);
      Check(array->GetArrayElement(1).bits() == first && array->GetArrayElement(4).bits() == fourth,
            "Overlapping arraycopy with a higher destination");
      copy(array, 1, array, 0, 4);
      Check(array->GetArrayElement(0).bits() == first && array->GetArrayElement(3).bits() == fourth,
            "Overlapping arraycopy with a lower destination");
      auto* target = make(type);
      copy(array, 0, target, 0, 5);
      Check(std::ranges::equal(array->PrimitiveArrayBytes(), target->PrimitiveArrayBytes()),
            "Arraycopy between two arrays preserves all bytes");
    }
    if (fixture == &jit) Check(builtin.stats.invocations == calls, "Packed copies bypass the invoke bridge");
    auto* direct = roots.Hold(rt.NewNonMovableArray(rt.linker.Resolve("[I"), 5));
    ints->IntArrayData()[2] = INT32_MIN;
    copy(ints, 2, direct, 3, 1);
    copy(direct, 3, ints, 0, 1);
    Check(ints->IntArrayData()[0] == INT32_MIN, "Arraycopy can read and write guest-backed arrays");
    auto* refs = make("[Ljava/lang/Object;");
    auto* strings = make("[Ljava/lang/String;");
    refs->SetReferenceElement(0, fixture->text);
    refs->SetReferenceElement(1, fixture->marker);
    copy(refs, 0, refs, 1, 2);
    Check(refs->ReferenceArray()[1] == fixture->text && refs->ReferenceArray()[2] == fixture->marker,
          "Overlapping reference arraycopy");
    fails("Ljava/lang/ArrayStoreException;", refs, 1, strings, 0, 2);
    Check(strings->ReferenceArray()[0] == fixture->text && !strings->ReferenceArray()[1],
          "Reference arraycopy keeps the assignable prefix on error");
    fails("Ljava/lang/ArrayStoreException;", ints, 0, make("[F"), 0, 0);
    fails("Ljava/lang/ArrayStoreException;", ints, 0, refs, 0, 1);
    fails("Ljava/lang/ArrayStoreException;", fixture->text, 0, refs, 0, 0);
    fails("Ljava/lang/NullPointerException;", nullptr, 0, ints, 0, 0);
    fails("Ljava/lang/NullPointerException;", ints, 0, nullptr, 0, 0);
    for (const auto [from, to, count] : {std::array{-1, 0, 1}, {0, -1, 0}, {0, 0, -1},
                                        {1, 0, INT32_MAX}, {0, 4, 2}, {6, 5, 0}})
      fails("Ljava/lang/ArrayIndexOutOfBoundsException;", ints, from, ints, to, count);
  }
  jit.Compiled("copyArray", signature);
  const WasmBody copy(Generated(jit, jit.MethodAt("copyArray", signature)));
  Check(copy.memory_copies == 1 && copy.Calls(1) == 1, "Compiled arraycopy has a memory.copy and one slow invoke");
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

  const auto expected = tier0.Call("upgradeFast", "(I)I", {Value::Int(7)}).i();
  runtime.call_depth = Options::kDefaultMaxCallDepth - 1;
  Check(jit.Call("upgradeFast", "(I)I", {Value::Int(7)}).i() == expected,
        "Compiled calls can exceed the default depth on a VM with a larger stack budget");
  runtime.call_depth = runtime.options.max_call_depth - 1;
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
  Check(caller.jit_slot && !body.Count(0x11) && !body.Calls(kManagedDispatchImport), "Leaf bodies need no table dispatch");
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

void StringHashAndEquals(Fixture& tier0, Fixture& jit) {
  constexpr auto owner = "Ljava/lang/String;";
  constexpr auto hash_sig = "(Ljava/lang/String;)I";
  constexpr auto equals_sig = "(Ljava/lang/String;Ljava/lang/Object;)Z";
  for (auto* fixture : {&tier0, &jit}) {
    ScopedHandleScope roots(fixture->vm);
    auto* hello = roots.Hold(fixture->vm.NewString("hello"));
    auto* equal = roots.Hold(fixture->vm.NewString("hello"));
    auto* different = roots.Hold(fixture->vm.NewString("HELLO"));
    auto* short_string = roots.Hold(fixture->vm.NewString("hi"));
    auto* empty = roots.Hold(fixture->vm.NewString(""));
    auto* another_empty = roots.Hold(fixture->vm.NewString(""));
    auto* zero_hash = roots.Hold(fixture->vm.NewString(std::string_view("\0", 1)));
    const auto hash = [&](Object* value) { return fixture->Call("stringHash", hash_sig, {Value::Ref(value)}).i(); };
    const auto equals = [&](Object* left, Object* right) {
      return fixture->Call("stringEquals", equals_sig, {Value::Ref(left), Value::Ref(right)}).i();
    };
    if (fixture == &jit) {
      fixture->runtime.PromoteDexWasm(fixture->MethodAt("stringHash", hash_sig));
      fixture->runtime.PromoteDexWasm(fixture->MethodAt("stringEquals", equals_sig));
    }
    const auto& hash_method = fixture->MethodAt("hashCode", "()I", false, owner);
    const auto& equals_method = fixture->MethodAt("equals", "(Ljava/lang/Object;)Z", false, owner);
    const auto hash_invocations = hash_method.stats.invocations;
    const auto equals_invocations = equals_method.stats.invocations;
    Check(hello->text_hash == 0 && hash(hello) == 99'162'322 && hello->text_hash == 99'162'322 &&
              hash(hello) == 99'162'322, "String caches a nonzero hash on first use");
    Check(hash(empty) == 0 && hash(empty) == 0 && zero_hash->text.size() == 1 &&
              hash(zero_hash) == 0 && hash(zero_hash) == 0, "Empty strings and nonempty hash-zero strings");
    Check(hello != equal && equals(hello, hello) && equals(hello, equal) && !equals(hello, different) &&
              !equals(hello, short_string) && !equals(hello, nullptr) && !equals(hello, fixture->marker) &&
              empty != another_empty && equals(empty, another_empty) && !equals(empty, zero_hash) &&
              !equals(empty, fixture->marker),
          "String.equals handles identity, content, null, class and length");
    if (fixture == &jit)
      Check(hash_method.stats.invocations == hash_invocations && equals_method.stats.invocations == equals_invocations,
            "The intrinsic paths compute or compare without a virtual invocation");
    for (const bool test_hash : {false, true}) {
      bool caught = false;
      try {
        if (test_hash) hash(nullptr);
        else equals(nullptr, nullptr);
      } catch (const ManagedException&) {
        caught = fixture->vm.ExceptionSummary().starts_with("Ljava/lang/NullPointerException;");
        fixture->vm.ClearException();
      }
      Check(caught, "A null String receiver throws");
    }
  }
  jit.Compiled("stringHash", hash_sig);
  jit.Compiled("stringEquals", equals_sig);
  Check(WasmBody(Generated(jit, jit.MethodAt("stringHash", hash_sig))).Calls(kStringHashImport) == 1 &&
            WasmBody(Generated(jit, jit.MethodAt("stringEquals", equals_sig))).Calls(kStringEqualsImport) == 1,
        "Wasm emits the hash-miss and equal-length text helpers");
}

void FastNewInstance(Fixture& tier0, Fixture& jit) {
  constexpr auto signature = "(Ljava/lang/Object;)I";
  for (auto* fixture : {&tier0, &jit}) {
    const auto args = {Value::Ref(fixture->marker)};
    Check(fixture->Call("allocateAndCollect", signature, args).i() == 71,
          "A fresh instance starts with zero fields and survives GC");
    auto& late = fixture->runtime.linker.Resolve("Lwasmandroid/jit/DexWasmProbe$LateAllocation;");
    Check(fixture->Call("allocateLate", "(Z)I", {Value{}}).i() == -1 &&
              late.init_state == InitState::Uninitialized, "Linking does not initialize the allocated class");
    auto& allocate = fixture->MethodAt("allocateAndCollect", signature);
    auto& allocate_late = fixture->MethodAt("allocateLate", "(Z)I");
    if (fixture == &jit) {
      fixture->runtime.PromoteDexWasm(allocate);
      fixture->runtime.PromoteDexWasm(allocate_late);
      Check(WasmBody(Generated(jit, allocate)).Calls(kTryAllocateImport) == 1 &&
                WasmBody(Generated(jit, allocate_late)).Calls(kTryAllocateImport) == 1,
            "Eligible classes emit an allocation attempt with a slow operation");
    }
    for (const bool collection_due : {false, true}) {
      fixture->vm.Collect();
      auto& rt = fixture->runtime;
      if (collection_due) {
        auto& filler = rt.linker.Resolve("Ljava/lang/Object;");
        while (!rt.heap.ShouldCollect(rt.options.gc_interval)) rt.heap.Allocate(rt, filler);
      }
      const auto before = rt.heap.Stats().collections;
      Check(fixture->Call("allocateAndCollect", signature, args).i() == 71 &&
                rt.heap.Stats().collections >= before + 1 + collection_due,
            "Allocation preserves the object across GC on both the fast and collection paths");
    }
    Check(fixture->Call("allocateLate", "(Z)I", {Value::Int(1)}).i() == 1 &&
              fixture->Call("allocateLate", "(Z)I", {Value::Int(1)}).i() == 1 &&
              late.init_state == InitState::Initialized, "Allocation initializes the target exactly once");
  }
  constexpr auto finalizable_sig = "()Ljava/lang/Object;";
  auto& finalizable = jit.MethodAt("allocateFinalizable", finalizable_sig);
  Check(jit.Call("allocateFinalizable", finalizable_sig).ref() != nullptr, "Warm the finalizable allocation");
  jit.runtime.PromoteDexWasm(finalizable);
  Check(WasmBody(Generated(jit, finalizable)).Calls(kTryAllocateImport) == 0 &&
            jit.Call("allocateFinalizable", finalizable_sig).ref() != nullptr,
        "An inherited finalizer uses the regular allocation path");
  jit.Compiled("allocateAndCollect", signature);
  jit.Compiled("allocateLate", "(Z)I");
  jit.Compiled("allocateFinalizable", finalizable_sig);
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

void RememberedStores(Fixture& jit) {
  constexpr auto kCell = "Lwasmandroid/jit/DexWasmProbe$Cell;";
  constexpr auto kFieldStore = "(Lwasmandroid/jit/DexWasmProbe$Cell;Ljava/lang/Object;)V";
  constexpr auto kArrayStore = "([Ljava/lang/Object;Ljava/lang/Object;)V";
  constexpr auto kObjectArg = "(Ljava/lang/Object;)V";
  auto& vm = jit.vm;
  auto& runtime = jit.runtime;
  auto& jni = JniBridge::From(vm.JniEnv());
  ScopedHandleScope roots(vm);
  const std::array empty{Value{}};
  auto* cell = roots.Hold(vm.NewObject(kCell, kObjectArg, empty));
  auto* inline_cell = roots.Hold(vm.NewObject(kCell, kObjectArg, empty));
  auto* array = roots.Hold(runtime.NewArray(runtime.linker.Resolve("[Ljava/lang/Object;"), 1));
  auto& plain = runtime.linker.Resolve("Ljava/lang/Object;");

  jit.Call("storeField", kFieldStore, {Value::Ref(cell), Value{}});
  jit.Call("storeArray", kArrayStore, {Value::Ref(array), Value{}});
  jit.Call("storeInline", kFieldStore, {Value::Ref(inline_cell), Value{}});
  jit.Call("storeStatic", kObjectArg, {Value{}});
  auto& setter = jit.MethodAt("store", kObjectArg, false, kCell);
  runtime.PromoteDexWasm(setter);
  for (const auto [name, signature] : {std::pair{"storeField", kFieldStore}, {"storeArray", kArrayStore},
                                       {"storeInline", kFieldStore}}) {
    auto& method = jit.MethodAt(name, signature);
    runtime.PromoteDexWasm(method);
    Check(method.jit_slot && WasmBody(Generated(jit, method)).Calls(kWriteBarrierImport) == 1,
          method.QualifiedName() + " emits a direct store with a guarded write barrier");
  }
  runtime.PromoteDexWasm(jit.MethodAt("storeStatic", kObjectArg));

  const auto before = vm.Collect();
  jit.Call("storeField", kFieldStore, {Value::Ref(cell), Value::Ref(jit.marker)});
  jit.Call("storeArray", kArrayStore, {Value::Ref(array), Value{}});
  Check(!cell->dirty_old && !array->dirty_old, "Compiled stores remember only old-to-young edges");
  vm.SetGcPaused(true);
  auto* field_target = runtime.heap.Allocate(runtime, plain);
  auto* array_target = runtime.heap.Allocate(runtime, plain);
  auto* inline_target = runtime.heap.Allocate(runtime, plain);
  auto* static_target = runtime.heap.Allocate(runtime, plain);
  const auto field_weak = jni.Weak(field_target);
  const auto array_weak = jni.Weak(array_target);
  const auto inline_weak = jni.Weak(inline_target);
  const auto static_weak = jni.Weak(static_target);
  const auto direct_calls = setter.DirectJitCalls();
  jit.Call("storeField", kFieldStore, {Value::Ref(cell), Value::Ref(field_target)});
  jit.Call("storeArray", kArrayStore, {Value::Ref(array), Value::Ref(array_target)});
  jit.Call("storeInline", kFieldStore, {Value::Ref(inline_cell), Value::Ref(inline_target)});
  jit.Call("storeStatic", kObjectArg, {Value::Ref(static_target)});
  vm.SetGcPaused(false);
  jit.Compiled("storeField", kFieldStore);
  jit.Compiled("storeArray", kArrayStore);
  jit.Compiled("storeInline", kFieldStore);
  jit.Compiled("storeStatic", kObjectArg);
  Check(setter.DirectJitCalls() == direct_calls + 1, "The inlined setter runs inside its compiled caller");
  runtime.heap.VerifyRememberedSet();

  for (const bool first_minor : {true, false}) {
    while (!runtime.heap.ShouldCollect(runtime.options.gc_interval)) runtime.heap.Allocate(runtime, plain);
    vm.CollectIfNeeded();
    Check(jni.Read(field_weak) == field_target && jni.Read(array_weak) == array_target &&
              jni.Read(inline_weak) == inline_target && jni.Read(static_weak) == static_target &&
              cell->dirty_old == first_minor &&
              array->dirty_old == first_minor && inline_cell->dirty_old == first_minor,
          "Compiled stores keep young targets alive through both minor collections");
    runtime.heap.VerifyRememberedSet();
    runtime.linker.VerifyYoungRoots();
  }
  Check(vm.HeapStats().minor_count == before.minor_count + 2, "Both collections use the minor collector");
  jit.Call("storeStatic", kObjectArg, {Value{}});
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
    // Each fixture suspends explicitly, including the loop that expires its
    // budget from JNI. Leave time to reach that point on a busy test runner.
    vm.PumpManagedWorkers(250ms);
    Check(stage() == (mode == 3 ? 0 : 1), "Worker suspended before its final store in mode " + std::to_string(mode));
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

void PersistentCache(char** argv) {
  const auto prepare = [](Fixture& fixture) {
    Check(fixture.Call("catchRoots", "(I)I", {Value{}}).i() == 137, "Resolve exception and GC sites");
    Check(fixture.Call("inlineLeaves", kCross, {Value::Ref(fixture.peer), Value::Int(5)}).i() == 31,
          "Resolve cross-DEX field and method sites");
    const double started = PromotionCpuMicros();
    for (auto* target : {&fixture.MethodAt("readStored", "()I", false, kPeer),
                         &fixture.MethodAt("setStored", "(I)V", false, kPeer),
                         &fixture.MethodAt("leafStatic", "(I)I"), &fixture.MethodAt("catchRoots", "(I)I"),
                         &fixture.MethodAt("inlineLeaves", kCross)}) {
      fixture.runtime.PromoteDexWasm(*target);
      Check(target->jit_slot, "Install the persisted method");
    }
    for (const auto* owner : {kProbe, kPeer}) {
      for (auto& [name, method] : fixture.runtime.linker.Resolve(owner).methods)
        fixture.runtime.PromoteDexWasm(method, /*immediate=*/false);
      fixture.runtime.FlushDexWasm();
    }
    return (PromotionCpuMicros() - started) / 1000;
  };

  // Prime the Wasm compiler and the C++ emitter before measuring a fresh VM.
  {
    Fixture priming(argv, true);
    prepare(priming);
  }
  Fixture direct(argv, true);
  const auto direct_cpu = prepare(direct);
  const auto baseline = direct.vm.GetTier1Stats();

  Fixture cold(argv, true);
  TestDexWasmCache(0);
  const auto cold_cpu = prepare(cold);
  const auto cold_stats = cold.vm.GetTier1Stats();
  Check(cold_stats.compilations == baseline.compilations && !TestDexWasmCache(3),
        "Cold compilation defers serialization until flush");
  cold.vm.FlushDexWasmCache();
  Check(TestDexWasmCache(3) >= 2, "Serialize methods from the two fixture DEX files");

  Fixture warm(argv, true);
  Check(&warm.runtime != &cold.runtime && warm.peer != cold.peer &&
            warm.MethodAt("catchRoots", "(I)I").code != cold.MethodAt("catchRoots", "(I)I").code,
        "Reload in an independently allocated VM and DEX heap");
  TestDexWasmCache(1);
  const auto warm_cpu = prepare(warm);
  const auto stats = warm.vm.GetTier1Stats();
  std::cout << "Java Wasm cache " << baseline.compile_ms << " ms direct, " << cold_stats.compile_ms
            << " ms cold, " << stats.compile_ms << " ms warm with " << stats.cache_hits << " hits\n";
  std::cout << "Java Wasm promotion CPU " << direct_cpu << " ms direct, " << cold_cpu
            << " ms cold, " << warm_cpu << " ms warm\n";
  Check(stats.cache_hits >= 5 && stats.compilations < baseline.compilations,
        "Hydrate saved methods without repeating DEX compilation");
  warm.vm.Collect();
  Check(warm.Call("catchRoots", "(I)I", {Value{}}).i() == 137 &&
            warm.Call("catchRoots", "(I)I", {Value::Int(3)}).i() == 3,
        "Cached handlers and safepoints preserve catch-only roots in the new VM");
  Check(warm.Call("inlineLeaves", kCross, {Value::Ref(warm.peer), Value::Int(-8)}).i() == -21 &&
            warm.Call("inlineLeaves", kCross, {Value::Ref(warm.override_peer), Value::Int(1)}).i() == 38,
        "Cached field and invoke bindings use the warm VM and preserve receiver guards");
  warm.Compiled("catchRoots", "(I)I");
  warm.Compiled("inlineLeaves", kCross);

  Fixture damaged(argv, true);
  TestDexWasmCache(1);
  auto& valid = damaged.MethodAt("leafStatic", "(I)I");
  auto& invalid = damaged.MethodAt("intMath", "(III)I");
  const auto& dex = invalid.owner->dex->GetHeader();
  // A valid record envelope with a body that the Wasm engine will reject.
  const auto unusable = EncodeDexWasmCacheRecord(kDexWasmFast, false, std::array<uint8_t, 2>{0, 0xff}, {}, {}, {});
  ReplaceTestDexWasmRecord(dex.checksum_, dex.file_size_, invalid.index, unusable.data(), unusable.size());
  damaged.runtime.PromoteDexWasm(invalid, /*immediate=*/false);
  damaged.runtime.PromoteDexWasm(valid, /*immediate=*/false);
  damaged.runtime.FlushDexWasm();
  Check(valid.jit_slot && !invalid.jit_slot && !invalid.jit_attempted && damaged.vm.GetTier1Stats().cache_hits == 1,
        "An engine rejection leaves the other restored method installed");
  damaged.runtime.PromoteDexWasm(invalid);
  Check(invalid.jit_slot && damaged.vm.GetTier1Stats().compilations == 1, "Recompile the rejected method");
  TestDexWasmCache(2);
}

}  // namespace

int main(int argc, char** argv) {
  const bool cache_only = argc == 6 && std::string_view(argv[5]) == "--persistent-cache";
  if (argc != 5 && !cache_only) return 2;
  setenv("WA_GC_VERIFY_REMEMBERED_SET", "1", 1);
  Fixture tier0(argv, false);
  Fixture jit(argv, true, 1024);
  try {
    if (cache_only) {
      PersistentCache(argv);
      return 0;
    }
    Arithmetic(tier0, jit);
    UnaryArithmetic(jit);
    MemoryAndTypes(jit);
    CompactArrays(tier0, jit);
    ArrayCopies(tier0, jit);
    DynamicInvokes(tier0, jit);
    LiveSpills(jit);
    InlineLeaves(jit);
    InlineObjects(jit);
    StringHashAndEquals(tier0, jit);
    FastNewInstance(tier0, jit);
    NumericAndKotlinIntrinsics(tier0, jit);
    StructuredAndWideLoops(tier0, jit);
    LargeMethods(jit);
    InvokesAndExceptions(tier0, jit);
    LoopsAndCollection(tier0, jit);
    RememberedStores(jit);
    CooperativeWorkers(jit);
    MainLoopBudget(tier0, jit);
    PersistentCache(argv);
    Check(!jit.runtime.jit_unwind && !jit.runtime.active_trace && !jit.runtime.register_top,
          "The compiled unwind channel and frame stack are empty");
    GuestExit(jit);
    const auto stats = jit.vm.GetTier1Stats();
    std::cout << "Verified 20 DEX-to-Wasm test groups with " << stats.compilations
              << " compiled methods in " << stats.modules << " modules\n";
  } catch (const ManagedException&) {
    std::cerr << jit.vm.ExceptionSummary() << '\n' << tier0.vm.ExceptionSummary() << '\n';
    return 1;
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
