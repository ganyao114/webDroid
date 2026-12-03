#include "dex_wasm_jit.h"

#ifdef __EMSCRIPTEN__

#include "dex_execution.h"
#include "dex_wasm_cache.h"

#include <cassert>
#include <cmath>
#include <cstring>
#include <limits>
#include <type_traits>

#include <emscripten/emscripten.h>

#include "dex/code_item_accessors-inl.h"
#include "dex/dex_file-inl.h"
#include "dex/dex_file_exception_helpers.h"
#include "dex/dex_instruction-inl.h"

namespace wa::interp {
namespace {

static_assert(sizeof(void*) == 4);
static_assert(std::is_standard_layout_v<Value>);
static_assert(std::is_standard_layout_v<Object>);

using I = art::Instruction;
using DexExit = Runtime::DexExit;
using Binding = DexWasmBindingKind;

enum class Status : int32_t { Returned, Unwind, Interpret, Checkpoint };
enum class CacheMode : int { Disabled, Record, Restore };

static_assert(std::is_standard_layout_v<DexWasmFrame>);
static_assert(std::is_standard_layout_v<DexWasmEntry>);
static_assert(std::is_trivially_copyable_v<DexWasmFrame>);

template<class Operation>
decltype(auto) WithShadow(DexWasmFrame& frame, Operation run) {
  if (frame.shadow) return run(*frame.shadow);
  ShadowFrame shadow(*frame.runtime, frame.Slots(), *frame.Target().owner);
  return run(shadow);
}

template<class Operation>
int32_t Bridge(DexWasmFrame* frame, uint32_t pc, Operation run) noexcept {
  frame->pc = pc;
  auto& vm = *frame->runtime;
  try {
    run();
    if (vm.dex_exit == DexExit::Returned) return static_cast<int32_t>(Status::Returned);
  } catch (const ManagedException&) {
    vm.dex_exit = DexExit::Exception;
  } catch (const WorkerSuspended&) {
    vm.dex_exit = DexExit::WorkerSuspended;
  } catch (const ForegroundDispatchPaused&) {
    vm.dex_exit = DexExit::ForegroundPaused;
  } catch (const LoopSuspended&) {
    vm.dex_exit = DexExit::LoopSuspended;
  } catch (...) {
    vm.dex_exit = DexExit::Returned;
    vm.jit_unwind = std::current_exception();
  }
  return static_cast<int32_t>(Status::Unwind);
}

Value InterpretWasmFrame(DexWasmFrame& frame) {
  frame.ClearDeadReferences(frame.Slots());
  frame.flags |= DexWasmFrame::kInterpreting;
  return WithShadow(frame, [&](ShadowFrame& shadow) {
    struct RestoreRoots {
      Runtime::ActiveTraceFrame& trace;
      const RootScope* roots;
      ~RestoreRoots() { trace.frame_roots = roots; }
    } restore{frame.trace, std::exchange(frame.trace.frame_roots, &shadow.Roots())};
    return frame.runtime->InterpretFrame(frame.Target(), shadow, frame.pc, {}, /*entry_checkpoint=*/false);
  });
}

void TraceWasmUnwind(DexWasmFrame& frame) {
  auto& vm = *frame.runtime;
  if (vm.dex_exit == DexExit::Exception && vm.options.capture_exception_stack &&
      !(frame.flags & DexWasmFrame::kExceptionTraced)) {
    vm.AppendExceptionFrame(frame.Target(), frame.pc);
  }
}

extern "C" {

EMSCRIPTEN_KEEPALIVE int32_t wa_art_jit_operation(DexWasmFrame* frame, uint32_t pc) {
  return Bridge(frame, pc, [&] {
    WithShadow(*frame, [&](ShadowFrame& shadow) { ExecuteDexOperation(*frame->runtime, shadow, frame->Target(), pc); });
  });
}

EMSCRIPTEN_KEEPALIVE int32_t wa_art_jit_invoke_site(DexWasmFrame* frame, uint32_t pc) {
  return Bridge(frame, pc, [&] {
    WithShadow(*frame, [&](ShadowFrame& shadow) { ExecuteDexInvoke(*frame->runtime, shadow, frame->Target(), pc); });
  });
}

EMSCRIPTEN_KEEPALIVE int32_t wa_art_jit_divide_by_zero(DexWasmFrame* frame, uint32_t pc) {
  return Bridge(frame, pc, [&] { frame->runtime->Fail("Ljava/lang/ArithmeticException;", "/ by zero"); });
}

EMSCRIPTEN_KEEPALIVE int32_t wa_art_jit_checkpoint(DexWasmFrame* frame, uint32_t pc) {
  return Bridge(frame, pc, [&] { frame->runtime->CheckForegroundBudget(); });
}

EMSCRIPTEN_KEEPALIVE int32_t wa_art_jit_catch(DexWasmFrame* frame, uint32_t pc) {
  auto& vm = *frame->runtime;
  if (vm.dex_exit != DexExit::Exception || !vm.exception || vm.UnwindingSuspendedDispatch() || vm.process_exit) return -1;
  try {
    TraceWasmUnwind(*frame);
    frame->flags |= DexWasmFrame::kExceptionTraced;
    const auto& method = frame->Target();
    uint32_t handler_pc = pc;
    if (!WithShadow(*frame, [&](ShadowFrame& shadow) {
          shadow.Result() = {};
          return FindDexHandler(vm, shadow, *method.owner->dex, method.code_cache->code, handler_pc);
        })) return -1;
    vm.dex_exit = DexExit::Returned;
    frame->flags &= ~DexWasmFrame::kExceptionTraced;
    const auto& handlers = method.jit_entry->handlers;
    const auto handler = std::ranges::lower_bound(handlers, handler_pc, {}, &std::pair<uint32_t, uint32_t>::first);
    return handler->second;
  } catch (const ManagedException&) {
    return -1;
  } catch (...) {
    vm.dex_exit = DexExit::Returned;
    vm.jit_unwind = std::current_exception();
    return -1;
  }
}

EMSCRIPTEN_KEEPALIVE int32_t wa_art_jit_resume_fast(DexWasmFrame* frame, uint32_t pc, Method* target, int32_t status) {
  return Bridge(frame, pc, [&] {
    auto& vm = *frame->runtime;
    Runtime::CallDepth depth(vm.call_depth);
    ++target->stats.invocations;
    const auto result = vm.ResumeDexWasmFast(*target, vm.jit_throw_pc, status == static_cast<int32_t>(Status::Checkpoint));
    if (vm.dex_exit != DexExit::Returned) return;
    ++vm.tier1.calls;
    ++target->stats.tier1_hits;
    ++target->stats.returned;
    frame->Slots()[frame->Target().jit_entry->registers] = result;
  });
}

EMSCRIPTEN_KEEPALIVE int32_t wa_art_jit_finish_managed(DexWasmFrame* frame, int32_t status) {
  if (status == static_cast<int32_t>(Status::Interpret)) {
    status = Bridge(frame, frame->pc, [&] {
      frame->Slots()[frame->Target().jit_entry->registers] = InterpretWasmFrame(*frame);
    });
  } else {
    try {
      TraceWasmUnwind(*frame);
    } catch (...) {
      frame->runtime->dex_exit = DexExit::Returned;
      frame->runtime->jit_unwind = std::current_exception();
    }
  }
  // Successful entries are accounted for together in generated code.
  if (status != static_cast<int32_t>(Status::Returned)) ++frame->Target().stats.invocations;
  return status;
}

EMSCRIPTEN_KEEPALIVE void wa_art_jit_rollover(DexWasmEntry* entry) {
  ++entry->direct_return_wraps;
}

EMSCRIPTEN_KEEPALIVE Object* wa_art_jit_try_allocate(Runtime* vm, Class* type) {
  if (type->init_state != InitState::Initialized) return nullptr;
  return vm->heap.TryAllocate(*vm, *type);
}

EMSCRIPTEN_KEEPALIVE int32_t wa_art_jit_string_hash(Object* string) {
  return string->StringHashCode();
}

EMSCRIPTEN_KEEPALIVE int32_t wa_art_jit_string_equals(const Object* left, const Object* right) {
  return left->text == right->text;
}

EMSCRIPTEN_KEEPALIVE void wa_art_jit_write_barrier(Object* holder, Object* value) noexcept {
  if (value) holder->heap->WriteBarrier(holder, value);
}

}  // extern "C"

float FloatRemainder(float lhs, float rhs) { return std::fmod(lhs, rhs); }
double DoubleRemainder(double lhs, double rhs) { return std::fmod(lhs, rhs); }

EM_JS(int, SharedDexMemory, (), {
  return typeof SharedArrayBuffer !== 'undefined' && wasmMemory.buffer instanceof SharedArrayBuffer;
});

EM_JS_DEPS(wa_art_jit_imports, "$getWasmTableEntry,$addFunction,$removeFunction");
EM_JS(uint32_t, CreateDexWasmTable, (Runtime* runtime, const uintptr_t* helpers,
                                   const uint8_t* bridge, size_t bridge_size), {
  let dispatchSlot = 0;
  try {
    const table = new WebAssembly.Table({initial: 512, element: 'anyfunc'});
    const env = {memory: wasmMemory, table};
    const names = ['rt_op', 'rt_invoke_site', 'rt_divide_by_zero', 'rt_checkpoint', 'rt_catch',
                   'rt_resume_fast', 'rt_finish_managed', 'rt_rollover', 'fmodf', 'fmod',
                   'rt_try_allocate', 'rt_string_hash', 'rt_string_equals', 'rt_write_barrier'];
    for (let i = 0; i < names.length; ++i)
      env[names[i]] = getWasmTableEntry(HEAPU32[(helpers >>> 2) + i]);
    const dispatchModule = Module['javaJitDispatcher'] || (Module['javaJitDispatcher'] =
        new WebAssembly.Module(HEAPU8.subarray(bridge >>> 0, (bridge >>> 0) + bridge_size)));
    const {invoke, managed} = new WebAssembly.Instance(dispatchModule, {env}).exports;
    env.rt_managed = managed;
    dispatchSlot = addFunction(invoke);
    if (!Module['javaJitTables']) Module['javaJitTables'] = new Map();
    const dexes = new Map();
    const dexKey = (signature, checksum, size) => {
      let key = dexes.get(signature);
      if (key === undefined) {
        key = `${size}:${checksum}:`;
        const start = signature >>> 0;
        for (let i = start; i < start + 20; ++i) key += HEAPU8[i].toString(16).padStart(2, '0');
        dexes.set(signature, key);
      }
      return key;
    };
    Module['javaJitTables'].set(runtime, {table, imports: {env}, dispatchSlot, end: 1, dexKey});
    return dispatchSlot;
  } catch {
    if (dispatchSlot) removeFunction(dispatchSlot);
    return 0;
  }
});

EM_JS(bool, InstallDexWasm, (Runtime* runtime, uint32_t first, uint32_t count,
                             const uint8_t* bytes, size_t size), {
  const state = Module['javaJitTables'].get(runtime);
  const {table, imports} = state;
  try {
    const module = new WebAssembly.Module(HEAPU8.subarray(bytes >>> 0, (bytes >>> 0) + size));
    const end = first + count;
    if (end > table.length) table.grow(Math.max(table.length, end - table.length));
    // The active element segment installs the entire batch in the call table.
    new WebAssembly.Instance(module, imports);
    state.end = end;
    return true;
  } catch {
    return false;
  }
});

EM_JS(int, DexWasmCacheMode, (), {
  const cache = Module['waJavaJitCache'];
  return cache ? cache.loaded ? 2 : 1 : 0;
});

EM_JS(size_t, ReadDexWasmCache, (Runtime* runtime, const uint8_t* signature, uint32_t checksum,
    uint32_t dexSize, uint32_t method, uint8_t* out, size_t capacity), {
  try {
    const key = Module['javaJitTables'].get(runtime).dexKey(signature, checksum, dexSize);
    const bytes = Module['waJavaJitCache'].get(key, method);
    if (!(bytes instanceof Uint8Array)) return 0;
    if (bytes.length <= (capacity >>> 0)) HEAPU8.set(bytes, out >>> 0);
    return bytes.length;
  } catch {
    return 0;
  }
});

EM_JS(bool, SaveDexWasmCache, (Runtime* runtime, const uint8_t* signature, uint32_t checksum,
    uint32_t dexSize, uint32_t method, const uint8_t* bytes, size_t size), {
  try {
    const key = Module['javaJitTables'].get(runtime).dexKey(signature, checksum, dexSize);
    Module['waJavaJitCache'].put(key, method, HEAPU8.slice(bytes >>> 0, (bytes >>> 0) + size));
    return true;
  } catch {
    return false;
  }
});

EM_JS(void, DiscardDexWasmCache, (Runtime* runtime, const uint8_t* signature, uint32_t checksum,
    uint32_t dexSize, uint32_t method), {
  const key = Module['javaJitTables'].get(runtime).dexKey(signature, checksum, dexSize);
  Module['waJavaJitCache'].discard(key, method);
});

EM_JS(void, ReleaseDexWasmTable, (Runtime* runtime), {
  const tables = Module['javaJitTables'];
  const state = tables?.get(runtime);
  if (!state) return;
  for (let i = 1; i < state.end; ++i) state.table.set(i, null);
  removeFunction(state.dispatchSlot);
  tables.delete(runtime);
});

enum WasmOp : uint8_t {
  Unreachable = 0x00, Nop = 0x01, Block = 0x02, Loop = 0x03, If = 0x04, Else = 0x05, End = 0x0b,
  Br = 0x0c, BrIf = 0x0d, BrTable = 0x0e, Return = 0x0f, Call = 0x10, CallIndirect = 0x11,
  Drop = 0x1a, Select = 0x1b, LocalGet = 0x20, LocalSet = 0x21, LocalTee = 0x22,
  LoadI32 = 0x28, LoadI64 = 0x29, Load8S = 0x2c, Load8U = 0x2d, Load16S = 0x2e, Load16U = 0x2f,
  StoreI32 = 0x36, StoreI64 = 0x37, Store8 = 0x3a, Store16 = 0x3b,
  ConstI32 = 0x41, ConstI64 = 0x42,
  I32Eqz = 0x45, I32Eq = 0x46, I32Ne = 0x47, I32LtS = 0x48, I32LtU = 0x49,
  I32GtS = 0x4a, I32GtU = 0x4b, I32LeS = 0x4c, I32LeU = 0x4d, I32GeS = 0x4e,
  I64Eqz = 0x50, I64Eq = 0x51, I64LtS = 0x53, I64GtS = 0x55,
  F32Ne = 0x5c, F32Lt = 0x5d, F32Gt = 0x5e, F32Le = 0x5f, F32Ge = 0x60,
  F64Ne = 0x62, F64Lt = 0x63, F64Gt = 0x64, F64Le = 0x65, F64Ge = 0x66,
  I32Clz = 0x67, I32Ctz = 0x68, I32Popcnt = 0x69,
  I32Add = 0x6a, I32Sub = 0x6b, I32Mul = 0x6c, I32DivS = 0x6d, I32RemS = 0x6f,
  I32And = 0x71, I32Or = 0x72, I32Xor = 0x73, I32Shl = 0x74, I32ShrS = 0x75, I32ShrU = 0x76,
  I64Clz = 0x79, I64Ctz = 0x7a, I64Popcnt = 0x7b,
  I64Add = 0x7c, I64Sub = 0x7d, I64Mul = 0x7e, I64DivS = 0x7f, I64RemS = 0x81,
  I64And = 0x83, I64Or = 0x84, I64Xor = 0x85, I64Shl = 0x86, I64ShrS = 0x87, I64ShrU = 0x88,
  F32Abs = 0x8b, F32Neg = 0x8c, F32Sqrt = 0x91, F32Add = 0x92, F32Sub = 0x93, F32Mul = 0x94,
  F32Div = 0x95, F32Min = 0x96, F32Max = 0x97,
  F64Abs = 0x99, F64Neg = 0x9a, F64Sqrt = 0x9f, F64Add = 0xa0, F64Sub = 0xa1, F64Mul = 0xa2,
  F64Div = 0xa3, F64Min = 0xa4, F64Max = 0xa5,
  WrapI64 = 0xa7, ExtendI32S = 0xac, ExtendI32U = 0xad,
  F32ConvertI32S = 0xb2, F32ConvertI64S = 0xb4, DemoteF64 = 0xb6,
  F64ConvertI32S = 0xb7, F64ConvertI64S = 0xb9, PromoteF32 = 0xbb,
  I32FromF32 = 0xbc, I64FromF64 = 0xbd, F32FromI32 = 0xbe, F64FromI64 = 0xbf,
  I32Extend8S = 0xc0, I32Extend16S = 0xc1, NumericPrefix = 0xfc,
};

constexpr uint8_t kI32 = 0x7f, kI64 = 0x7e, kF32 = 0x7d, kF64 = 0x7c, kVoid = 0x40;
enum class Function : uint8_t {
  Operation, Invoke, DivideByZero, Checkpoint, Catch, ResumeFast, FinishManaged, Rollover,
  Fmodf, Fmod, TryAllocate, StringHash, StringEquals, WriteBarrier, ManagedDispatch
};
enum FunctionType : uint8_t {
  EntryType, HelperType, ResumeFastType, UnaryVoidType, F32BinaryType, F64BinaryType, ManagedDispatchType,
  UnaryI32Type, BinaryVoidType
};

constexpr std::array kImportNames{
    "rt_op", "rt_invoke_site", "rt_divide_by_zero", "rt_checkpoint", "rt_catch", "rt_resume_fast",
    "rt_finish_managed", "rt_rollover", "fmodf", "fmod", "rt_try_allocate", "rt_string_hash",
    "rt_string_equals", "rt_write_barrier", "rt_managed"};
constexpr std::array kImportTypes{
    HelperType, HelperType, HelperType, HelperType, HelperType, ResumeFastType,
    HelperType, UnaryVoidType, F32BinaryType, F64BinaryType, HelperType, UnaryI32Type, HelperType,
    BinaryVoidType, ManagedDispatchType};

struct Bytes {
  std::vector<uint8_t> data;

  void Byte(uint8_t value) { data.push_back(value); }
  void U32(uint32_t value) {
    while (value >= 0x80) {
      Byte(static_cast<uint8_t>(value) | 0x80);
      value >>= 7;
    }
    Byte(value);
  }
  void Signed(int64_t value) {
    for (;;) {
      const uint8_t low = value & 0x7f;
      value >>= 7;
      const bool done = (value == 0 && !(low & 0x40)) || (value == -1 && (low & 0x40));
      Byte(done ? low : low | 0x80);
      if (done) return;
    }
  }
  void Name(std::string_view name) {
    U32(name.size());
    data.insert(data.end(), name.begin(), name.end());
  }
  void Append(const Bytes& bytes) { data.insert(data.end(), bytes.data.begin(), bytes.data.end()); }
  void Section(uint8_t kind, const Bytes& content) {
    Byte(kind);
    U32(content.data.size());
    Append(content);
  }
};

void Signature(Bytes& types, std::initializer_list<uint8_t> parameters, uint8_t result) {
  types.Byte(0x60);
  types.U32(parameters.size());
  for (const auto parameter : parameters) types.Byte(parameter);
  types.U32(1);
  types.Byte(result);
}

void TableImport(Bytes& imports) {
  imports.Name("env");
  imports.Name("table");
  imports.Byte(1);
  imports.Byte(0x70);  // funcref
  imports.Byte(0);
  imports.U32(0);
}

uint32_t Address(const void* address) { return reinterpret_cast<uintptr_t>(address); }

// Compute offsets in VM metadata using real objects, since fields may belong
// to types that are not standard-layout.
template<class Owner, class Member>
uint32_t MemberOffset(const Owner& example, Member Owner::* member) {
  return Address(&(example.*member)) - Address(&example);
}

void MemoryImport(Bytes& imports, bool shared_memory) {
  imports.Name("env");
  imports.Name("memory");
  imports.Byte(2);
  imports.Byte(shared_memory ? 3 : 0);
  imports.U32(0);
  if (shared_memory) imports.U32(65536);
}

void ExportFunction(Bytes& exports, std::string_view name, uint32_t index) {
  exports.Name(name);
  exports.Byte(0);
  exports.U32(index);
}

class WasmWriter {
 public:
  void Op(WasmOp op) { body_.Byte(op); }
  void Get(uint32_t local) { Op(LocalGet); body_.U32(local); }
  void Set(uint32_t local) { Op(LocalSet); body_.U32(local); }
  void Tee(uint32_t local) { Op(LocalTee); body_.U32(local); }
  void Int(uint32_t value) { Op(ConstI32); body_.Signed(std::bit_cast<int32_t>(value)); }
  void Long(uint64_t value) { Op(ConstI64); body_.Signed(std::bit_cast<int64_t>(value)); }
  void Memory(WasmOp op, uint32_t alignment, uint32_t offset) {
    Op(op);
    body_.U32(alignment);
    body_.U32(offset);
  }
  void Load(uint32_t offset) { Memory(LoadI32, 2, offset); }
  void LoadWide(uint32_t offset) { Memory(LoadI64, 3, offset); }
  void LoadByte(uint32_t offset) { Memory(Load8U, 0, offset); }
  void Store(uint32_t offset) { Memory(StoreI32, 2, offset); }
  void StoreWide(uint32_t offset) { Memory(StoreI64, 3, offset); }
  void Begin(WasmOp op, uint8_t type = kVoid) { Op(op); body_.Byte(type); ++nested_; }
  void Close() { Op(End); --nested_; }
  void BranchTo(WasmOp op, uint32_t depth) { Op(op); body_.U32(depth); }
  void CallCompiled() { Op(CallIndirect); body_.U32(EntryType); body_.U32(0); }
  void CallFunction(uint32_t index) { Op(Call); body_.U32(index); }
  void CopyMemory() { Op(NumericPrefix); body_.U32(10); body_.U32(0); body_.U32(0); }
  void FillMemory() { Op(NumericPrefix); body_.U32(11); body_.U32(0); }

  Bytes body_;
  uint32_t nested_ = 0;
};

// The host trampoline avoids a JS frame in the middle of calls that can
// suspend. The second entry keeps managed frame setup out of each call site.
Bytes MakeDispatchModule(Runtime& runtime, bool shared_memory) {
  Bytes module{{0, 'a', 's', 'm', 1, 0, 0, 0}};
  Bytes types;
  types.U32(4);
  Signature(types, {kI32, kI32, kI32}, kI32);
  Signature(types, {kI32, kI32}, kI32);
  Signature(types, {kI32, kI32, kI32, kI32}, kI32);
  Signature(types, {kI32, kI32, kI32, kI32, kI32}, kI32);
  module.Section(1, types);
  Bytes imports;
  imports.U32(3);
  imports.Name("env");
  imports.Name("rt_finish_managed");
  imports.Byte(0);
  imports.U32(HelperType);
  MemoryImport(imports, shared_memory);
  TableImport(imports);
  module.Section(2, imports);
  module.Section(3, Bytes{{2, 2, 3}});
  Bytes exports{{2}};
  ExportFunction(exports, "invoke", 1);
  ExportFunction(exports, "managed", 2);
  module.Section(7, exports);

  const Bytes trampoline{{0, LocalGet, 1, LocalGet, 2, LocalGet, 3, LocalGet, 0, CallIndirect, EntryType, 0, End}};
  WasmWriter w;
  constexpr uint32_t target = 0, slot = 1, frame = 2, bounded = 3, vm = 4;
  constexpr uint32_t slots = 5, current = 6, caller = 7, depth = 8, status = 9;
  const auto active = MemberOffset(runtime, &Runtime::active_trace);
  const auto call_depth = MemberOffset(runtime, &Runtime::call_depth);
  const auto top = MemberOffset(runtime, &Runtime::jit_frame_top);
  const auto store = [&](uint32_t offset, auto value) {
    w.Get(frame);
    value();
    w.Store(offset);
  };
  constexpr auto trace = offsetof(DexWasmFrame, trace);
  w.body_.data = {1, 5, kI32};
  w.Get(frame);
  w.Int(sizeof(DexWasmFrame));
  w.Op(I32Add);
  w.Set(slots);
  w.Get(frame);
  w.Int(trace);
  w.Op(I32Add);
  w.Set(current);
  w.Get(vm);
  w.Load(active);
  w.Set(caller);
  w.Get(vm);
  w.Get(vm);
  w.Load(call_depth);
  w.Int(1);
  w.Op(I32Add);
  w.Tee(depth);
  w.Store(call_depth);

  store(offsetof(DexWasmFrame, runtime), [&] { w.Get(vm); });
  store(offsetof(DexWasmFrame, slots), [&] { w.Get(slots); });
  store(offsetof(DexWasmFrame, shadow), [&] { w.Int(0); });
  store(offsetof(DexWasmFrame, pc), [&] { w.Int(0); });
  store(offsetof(DexWasmFrame, flags), [&] { w.Int(0); });
  store(trace + offsetof(Runtime::ActiveTraceFrame, method), [&] { w.Get(target); });
  store(trace + offsetof(Runtime::ActiveTraceFrame, dex_pc), [&] {
    w.Get(frame);
    w.Int(offsetof(DexWasmFrame, pc));
    w.Op(I32Add);
  });
  store(trace + offsetof(Runtime::ActiveTraceFrame, caller), [&] { w.Get(caller); });
  store(trace + offsetof(Runtime::ActiveTraceFrame, frame_roots), [&] { w.Int(0); });
  store(trace + offsetof(Runtime::ActiveTraceFrame, depth), [&] { w.Get(depth); });
  store(trace + offsetof(Runtime::ActiveTraceFrame, jit_frame), [&] { w.Get(frame); });
  w.Get(vm);
  w.Get(current);
  w.Store(active);

  w.Get(frame);
  w.Get(slots);
  w.Get(bounded);
  w.Get(slot);
  w.CallCompiled();
  w.Tee(status);
  w.Begin(If);
  w.Get(frame);
  w.Get(status);
  w.CallFunction(0);
  w.Set(status);
  w.Close();

  w.Get(vm);
  w.Get(caller);
  w.Store(active);
  w.Get(vm);
  w.Get(frame);
  w.Store(top);
  w.Get(vm);
  w.Get(depth);
  w.Int(1);
  w.Op(I32Sub);
  w.Store(call_depth);
  w.Get(status);
  w.Op(End);

  Bytes code{{2}};
  for (const Bytes* body : {&trampoline, static_cast<const Bytes*>(&w.body_)}) {
    code.U32(body->data.size());
    code.Append(*body);
  }
  module.Section(10, code);
  return module;
}

constexpr auto kFastExcluded = art::kAccSynchronized | art::kAccDeclaredSynchronized;
constexpr uint32_t kStaticInitialized = 1, kStaticManaged = 2;
constexpr std::array kStorageTypes{'I', 'J', 'L', 'Z', 'B', 'C', 'S'};
constexpr std::array kArrayLoads{LoadI32, LoadI64, LoadI32, Load8U, Load8S, Load16U, Load16S};
constexpr std::array kArrayStores{StoreI32, StoreI64, StoreI32, Store8, Store8, Store16, Store16};

struct Constant {
  uint32_t reg;
  uint64_t bits;
  bool wide;
};

Constant DecodeConstant(const I& insn) {
  switch (insn.Opcode()) {
    case I::CONST_4: return {insn.VRegA_11n(), uint32_t(insn.VRegB_11n()), false};
    case I::CONST_16: return {insn.VRegA_21s(), uint32_t(insn.VRegB_21s()), false};
    case I::CONST: return {insn.VRegA_31i(), uint32_t(insn.VRegB_31i()), false};
    case I::CONST_HIGH16: return {insn.VRegA_21h(), uint32_t(insn.VRegB_21h()) << 16, false};
    case I::CONST_WIDE_16: return {insn.VRegA_21s(), uint64_t(insn.VRegB_21s()), true};
    case I::CONST_WIDE_32: return {insn.VRegA_31i(), uint64_t(insn.VRegB_31i()), true};
    case I::CONST_WIDE: return {insn.VRegA_51l(), insn.VRegB_51l(), true};
    case I::CONST_WIDE_HIGH16: return {insn.VRegA_21h(), uint64_t(insn.VRegB_21h()) << 48, true};
    default: std::unreachable();
  }
}

struct Unary {
  char from;
  char to;
  WasmOp op;
};
constexpr std::array kUnary{
    Unary{'I', 'I', I32Sub}, Unary{'I', 'I', I32Xor}, Unary{'J', 'J', I64Sub}, Unary{'J', 'J', I64Xor},
    Unary{'F', 'F', F32Neg}, Unary{'D', 'D', F64Neg},
    Unary{'I', 'J', ExtendI32S}, Unary{'I', 'F', F32ConvertI32S}, Unary{'I', 'D', F64ConvertI32S},
    Unary{'J', 'I', WrapI64}, Unary{'J', 'F', F32ConvertI64S}, Unary{'J', 'D', F64ConvertI64S},
    Unary{'F', 'I', NumericPrefix}, Unary{'F', 'J', NumericPrefix}, Unary{'F', 'D', PromoteF32},
    Unary{'D', 'I', NumericPrefix}, Unary{'D', 'J', NumericPrefix}, Unary{'D', 'F', DemoteF64},
    Unary{'I', 'B', I32Extend8S}, Unary{'I', 'C', I32And}, Unary{'I', 'S', I32Extend16S},
};

enum BinaryOp { Add, Sub, Mul, Div, Rem, And, Or, Xor, Shl, Shr, Ushr };
constexpr std::array kIntOps{I32Add, I32Sub, I32Mul, I32DivS, I32RemS,
                            I32And, I32Or, I32Xor, I32Shl, I32ShrS, I32ShrU};
constexpr std::array kLongOps{I64Add, I64Sub, I64Mul, I64DivS, I64RemS,
                             I64And, I64Or, I64Xor, I64Shl, I64ShrS, I64ShrU};
constexpr std::array kFloatOps{F32Add, F32Sub, F32Mul, F32Div};
constexpr std::array kDoubleOps{F64Add, F64Sub, F64Mul, F64Div};

struct Arithmetic {
  char type;
  BinaryOp op;
  uint32_t dest, lhs, rhs;
  std::optional<int32_t> literal;

  char RhsType() const { return op >= Shl ? 'I' : type; }
};

Arithmetic DecodeArithmetic(const I& insn) {
  auto opcode = insn.Opcode();
  if (opcode >= I::ADD_INT_LIT16) {
    const bool lit8 = opcode >= I::ADD_INT_LIT8;
    return {'I', static_cast<BinaryOp>(opcode - (lit8 ? I::ADD_INT_LIT8 : I::ADD_INT_LIT16)),
            lit8 ? insn.VRegA_22b() : insn.VRegA_22s(), lit8 ? insn.VRegB_22b() : insn.VRegB_22s(),
            0, lit8 ? insn.VRegC_22b() : insn.VRegC_22s()};
  }
  const bool two = opcode >= I::ADD_INT_2ADDR;
  const auto dest = two ? insn.VRegA_12x() : insn.VRegA_23x();
  const auto lhs = two ? dest : insn.VRegB_23x();
  const auto rhs = two ? insn.VRegB_12x() : insn.VRegC_23x();
  if (two) opcode = static_cast<I::Code>(opcode - (I::ADD_INT_2ADDR - I::ADD_INT));
  if (opcode < I::ADD_LONG) return {'I', static_cast<BinaryOp>(opcode - I::ADD_INT), dest, lhs, rhs, {}};
  if (opcode < I::ADD_FLOAT) return {'J', static_cast<BinaryOp>(opcode - I::ADD_LONG), dest, lhs, rhs, {}};
  if (opcode < I::ADD_DOUBLE) return {'F', static_cast<BinaryOp>(opcode - I::ADD_FLOAT), dest, lhs, rhs, {}};
  return {'D', static_cast<BinaryOp>(opcode - I::ADD_DOUBLE), dest, lhs, rhs, {}};
}

char CompareType(I::Code op) {
  if (op == I::CMP_LONG) return 'J';
  return op <= I::CMPG_FLOAT ? 'F' : 'D';
}

int32_t ReadOffset(const I& insn) {
  const auto op = insn.Opcode();
  if (op >= I::IF_EQZ) return insn.VRegB_21t();
  if (op >= I::IF_EQ) return insn.VRegC_22t();
  return insn.GetTargetOffset();
}

struct SwitchCases {
  int32_t first_key = 0;
  std::span<const int32_t> keys;
  std::span<const int32_t> targets;
};

struct FieldAccess {
  Field* resolved;
  char type;
  uint32_t reg;
  bool is_static, is_put;
};

enum class Intrinsic {
  None, StringLength, StringCharAt, StringIsEmpty, StringHash, StringEquals, ArrayCopy,
  GetClass, Abs, Min, Max, Sqrt, BitCast, Clz, Ctz, Popcnt, CheckNotNull
};

struct InvokeSite {
  const InvokeCache& cache;
  I::Code op;
  std::string_view shorty;
  Intrinsic intrinsic;
};

struct Operand {
  uint32_t reg;
  char type;
};

enum RegisterLane : uint8_t { kBits = 1, kReference = 2, kBoth = kBits | kReference };

struct RegisterAccess {
  uint32_t reg;
  uint8_t lanes;
  bool defines;
};

// The worklist retains sparse live-in sets. A dense scratch set makes killed
// definitions and the union of normal and exceptional edges inexpensive.
class RegisterSet {
 public:
  explicit RegisterSet(uint32_t registers) : words_((registers * 2 + 63) / 64) {}

  void Clear() { std::ranges::fill(words_, 0); }
  void Add(std::span<const uint32_t> lanes, uint32_t limit = UINT32_MAX) {
    for (const auto lane : lanes) {
      if (lane >= limit) break;
      words_[lane / 64] |= uint64_t{1} << (lane % 64);
    }
  }
  void Apply(RegisterAccess access) {
    const auto lane = access.reg * 2;
    const auto mask = uint64_t{access.lanes} << (lane % 64);
    if (access.defines) words_[lane / 64] &= ~mask;
    else words_[lane / 64] |= mask;
  }
  void CopyTo(std::vector<uint32_t>& lanes) const {
    lanes.clear();
    AppendTo(lanes);
  }
  void AppendTo(std::vector<uint32_t>& lanes) const {
    for (uint32_t i = 0; i < words_.size(); ++i) {
      for (auto word = words_[i]; word; word &= word - 1)
        lanes.push_back(i * 64 + std::countr_zero(word));
    }
  }

 private:
  std::vector<uint64_t> words_;
};

class Compiler : private WasmWriter {
 public:
  Compiler(Runtime& runtime, Method& method, bool capture = false)
      : runtime_(runtime), method_(method), cache_(*method.code_cache), code_(cache_.code),
        dex_(*method.owner->dex), size_(code_.InsnsSizeInCodeUnits()), registers_(code_.RegistersSize()),
        string_class_(runtime.linker.FindLinkedClass("Ljava/lang/String;")),
        block_by_pc_(size_, -1), try_by_pc_(size_, -1), backedge_(size_),
        access_offsets_(size_ + 1), spill_at_(size_, -1), emitted_spills_(size_),
        narrow_access_(registers_), wide_access_(registers_),
        uses_bits_(registers_), uses_ref_(registers_), locals_(registers_), dirty_(registers_ + 2),
        fast_(!(method.flags & kFastExcluded)), capture_(capture) {}

  std::optional<DexWasmFunction> Compile();

 private:
  static constexpr uint32_t kFrame = 0, kSlots = 1, kBounded = 2, kParameterCount = 3;
  static constexpr uint32_t kTemp0 = 3, kTemp1 = 4, kTemp2 = 5, kResultRef = 6, kCaught = 7, kBlock = 8;
  static constexpr uint32_t kCallee = 9, kCalleeSlot = 10, kCalleeFrame = 11, kCalleeSlots = 12;
  static constexpr uint32_t kArgumentOffset = 13, kCondition = 14, kCalleeEntry = 15, kFirstRegister = 16;
  static constexpr uint32_t kNoLocal = UINT32_MAX;

  struct Register {
    uint32_t bits = kNoLocal;
    uint32_t ref = kNoLocal;
    uint32_t wide = kNoLocal;
    bool double_wide = false;
  };

  struct BasicBlock {
    std::vector<uint32_t> successors;
    std::vector<uint32_t> predecessors;
    std::vector<uint32_t> live_in;
  };

  bool Analyze();
  bool Inspect(uint32_t pc, const I& insn);
  bool AddTarget(uint32_t pc, int32_t delta);
  std::optional<SwitchCases> ReadSwitch(uint32_t pc, const I& insn) const;
  const I::ArrayDataPayload* ReadArrayData(uint32_t pc, const I& insn) const;
  std::optional<FieldAccess> ReadField(uint32_t pc, const I& insn) const;
  std::optional<InvokeSite> ReadInvoke(uint32_t pc, const I& insn) const;
  Object* ResolvedLiteral(uint32_t pc, I::Code op) const;
  bool MarkLocal(uint32_t reg, char type, bool materialize = true);
  bool Access(uint32_t reg, char type, bool defines, bool materialize = true);
  bool Use(uint32_t reg, char type) { return Access(reg, type, false); }
  bool Define(uint32_t reg, char type, bool materialize = true) { return Access(reg, type, true, materialize); }
  bool Safepoint(uint32_t pc) const;
  void AnalyzeLiveness();
  void AnalyzeLoops();
  uint32_t BlockEnd(uint32_t block) const { return block + 1 < blocks_.size() ? blocks_[block + 1] : size_; }
  std::span<const RegisterAccess> Accesses(uint32_t pc) const {
    return std::span(accesses_).subspan(access_offsets_[pc], access_offsets_[pc + 1] - access_offsets_[pc]);
  }
  void MarkDirty(uint32_t pc);
  bool MarkInvoke(const InvokeSite& site);
  std::optional<char> FilledComponent(const I& insn) const;
  bool HasMoveResult(uint32_t pc) const;

  void EmitRegion(uint32_t begin, uint32_t end, bool root);
  void EmitBlock(uint32_t block);
  void EmitInstruction(uint32_t pc, const I& insn);
  void EmitReturn(std::optional<Operand> result);
  void EmitUnary(const I& insn);
  void EmitArithmetic(uint32_t pc, const I& insn);
  void EmitCompare(const I& insn);
  void EmitConditional(uint32_t pc, const I& insn);
  void EmitSwitch(uint32_t pc, const I& insn);
  void EmitSparse(uint32_t pc, uint32_t key, std::span<const int32_t> keys, std::span<const int32_t> targets);
  void Jump(uint32_t pc, uint32_t target);
  void JumpIf(uint32_t pc, uint32_t target);
  uint32_t ForwardDepth(uint32_t target) const { return nested_ - forward_labels_[block_by_pc_[target]]; }
  uint32_t DispatchDepth() const { return nested_ - dispatch_label_; }

  void EmitField(uint32_t pc, const FieldAccess& field, const I& insn);
  void EmitWriteBarrier(uint32_t holder, Operand value);
  void EmitArrayLength(uint32_t pc, const I& insn);
  void EmitArray(uint32_t pc, const I& insn);
  void EmitFillArray(uint32_t pc, const I& insn);
  void EmitNewInstance(uint32_t pc, const I& insn);
  void EmitObjectOperation(uint32_t pc, const I& insn);
  void EmitInvoke(uint32_t pc, const InvokeSite& site);
  void EmitIntrinsic(uint32_t pc, const InvokeSite& site);
  void EmitArrayCopy(uint32_t pc, const InvokeRegisters& args);
  void SetInvokeResult(uint32_t pc, char type);
  bool EmitDirectInvoke(uint32_t pc, const InvokeSite& site);
  bool EmitInlinedInvoke(uint32_t pc, const InvokeSite& site);
  void EmitOperation(uint32_t pc, std::optional<Operand> result);
  void GuardClassLayout(uint32_t receiver_class, const Class& owner, Binding binding, uint32_t pc, const void* target);
  void EmitSlowInvoke(uint32_t pc);
  void LoadResult(uint32_t slots, uint32_t result_index);

  void EmitCheckpoint(uint32_t pc, bool entry, bool guard = true);
  void FlushLive(uint32_t pc, bool guaranteed = false);
  void FlushRegister(uint32_t reg, bool bits, bool ref);
  void SetFramePc(uint32_t pc);
  void GuardCallDepth();
  void GuardInlineCheckpoint();
  void HandleUnwind(uint32_t pc, bool branch_to_dispatch = true);
  void SideExit(uint32_t pc, Status status = Status::Interpret);

  void Read(uint32_t reg, char type);
  void Write(uint32_t reg, char type);
  void ReadTyped(uint32_t reg, char type);
  void WriteTyped(uint32_t reg, char type);
  void SetLocal(uint32_t local);
  void LoadRegister(uint32_t reg, char type);
  void ReadMemory(uint32_t pointer, uint32_t offset, char type);
  void WriteMemory(uint32_t pointer, uint32_t offset, Operand value);
  void Narrow(char type);
  void Clear(uint32_t local);
  void CountDirect();
  void IncrementCheckpoints();

  void Pointer(const void* address, Binding kind, uint32_t pc = 0, uint32_t argument = 0,
               const void* target = nullptr);
  void RuntimePointer(const void* address) { Pointer(address, Binding::Runtime, Address(address) - Address(&runtime_)); }
  void Require(Binding kind, uint32_t pc, uint32_t argument, const void* target = nullptr) {
    if (capture_) captures_.push_back({kDexWasmNoPatch, kind, pc, argument, target});
  }

  void Exit(Status status) { Int(static_cast<int32_t>(status)); Op(Return); }
  void CallHelper(Function function);
  void CallAt(Function function, uint32_t pc) {
    Get(kFrame);
    Int(pc);
    CallHelper(function);
  }
  void ObjectClass(uint32_t object) { Get(object); Load(offsetof(Object, type)); }
  uint32_t ClassKind() const { return MemberOffset(*method_.owner, &Class::kind); }

  static uint32_t Bits(uint32_t reg) { return reg * sizeof(Value) + Value::BitsOffset(); }
  static uint32_t Ref(uint32_t reg) { return reg * sizeof(Value) + Value::ReferenceOffset(); }

  Runtime& runtime_;
  Method& method_;
  MethodCodeCache& cache_;
  const art::CodeItemDataAccessor& code_;
  const art::DexFile& dex_;
  uint32_t size_, registers_;
  const Class* string_class_;
  std::vector<int32_t> block_by_pc_;
  std::vector<int32_t> try_by_pc_;
  std::vector<std::vector<uint32_t>> catches_;
  std::vector<bool> backedge_;
  std::vector<uint32_t> blocks_;
  std::vector<BasicBlock> cfg_;
  std::vector<uint32_t> loop_ends_;
  std::vector<uint32_t> forward_labels_, loop_labels_;
  std::vector<uint32_t> dispatch_targets_, dispatch_ids_;
  std::vector<uint32_t> access_offsets_;
  std::vector<RegisterAccess> accesses_;
  std::vector<int32_t> spill_at_;
  std::vector<bool> emitted_spills_;
  std::vector<uint32_t> live_lanes_;
  // A trailing offset closes the last range.
  std::vector<uint32_t> live_offsets_;
  std::vector<std::pair<uint32_t, uint32_t>> handlers_;
  std::vector<bool> narrow_access_;
  std::vector<uint8_t> wide_access_;
  std::vector<bool> uses_bits_, uses_ref_;
  std::vector<Register> locals_;
  std::vector<uint8_t> dirty_, written_;
  uint32_t result_bits_ = 0, wide_temp_ = 0, wide_rhs_ = 0;
  uint32_t first_double_ = 0, local_end_ = 0, inline_locals_ = 0, instruction_nesting_ = 0;
  bool fast_;
  bool capture_;
  std::vector<DexWasmCapture> captures_;
  bool definitions_in_slots_ = false;
  bool has_monitors_ = false;
  bool has_backedge_ = false;
  uint32_t dispatch_label_ = 0;
};

void Compiler::Pointer(const void* address, Binding kind, uint32_t pc, uint32_t argument, const void* target) {
  if (!capture_) {
    Int(Address(address));
    return;
  }
  Op(ConstI32);
  const size_t offset = body_.data.size();
  captures_.push_back({static_cast<uint32_t>(offset), kind, pc, argument, target});
  body_.data.resize(offset + 5);
  WriteDexWasmAddress(body_.data.data() + offset, Address(address));
}

bool Compiler::MarkLocal(uint32_t reg, char type, bool materialize) {
  const bool wide = IsWide(type) || type == 'W';
  if (reg >= registers_ || (wide && reg + 1 >= registers_)) return false;
  if (wide) wide_access_[reg] |= type == 'J' ? 1 : type == 'D' ? 2 : 4;
  else narrow_access_[reg] = true;
  if (!materialize) return true;
  if (IsReference(type)) uses_ref_[reg] = true;
  else {
    uses_bits_[reg] = true;
    if (wide) uses_bits_[reg + 1] = true;
  }
  return true;
}

bool Compiler::Access(uint32_t reg, char type, bool defines, bool materialize) {
  if (!MarkLocal(reg, type, materialize && type != '?')) return false;
  const uint8_t lanes = defines || type == '?' ? kBoth : IsReference(type) ? kReference : kBits;
  accesses_.push_back({reg, lanes, defines});
  if (IsWide(type) || type == 'W') accesses_.push_back({reg + 1, lanes, defines});
  return true;
}

bool Compiler::AddTarget(uint32_t pc, int32_t delta) {
  const int64_t target = int64_t{pc} + delta;
  if (target < 0 || target >= size_ || !cache_.instruction_widths[target]) return false;
  block_by_pc_[target] = 0;
  has_backedge_ |= delta <= 0;
  backedge_[pc] = delta <= 0 || backedge_[pc];
  return true;
}

std::optional<SwitchCases> Compiler::ReadSwitch(uint32_t pc, const I& insn) const {
  const int64_t target = int64_t{pc} + insn.VRegB_31t();
  if (target < 0 || target + 2 > size_ || (target & 1) || cache_.instruction_widths[target]) return {};
  const auto& payload = code_.InstructionAt(target);
  const uint32_t count = payload.Fetch16(1);
  if (insn.Opcode() == I::PACKED_SWITCH) {
    if (payload.Fetch16(0) != I::kPackedSwitchSignature || target + 4 + 2 * count > size_) return {};
    const auto& cases = *reinterpret_cast<const I::PackedSwitchPayload*>(&payload);
    if (count && int64_t{cases.first_key} + count - 1 > INT32_MAX) return {};
    return SwitchCases{cases.first_key, {}, {cases.targets, count}};
  }
  if (payload.Fetch16(0) != I::kSparseSwitchSignature || target + 2 + 4 * count > size_) return {};
  const auto& cases = *reinterpret_cast<const I::SparseSwitchPayload*>(&payload);
  return SwitchCases{0, {cases.GetKeys(), count}, {cases.GetTargets(), count}};
}

const I::ArrayDataPayload* Compiler::ReadArrayData(uint32_t pc, const I& insn) const {
  const int64_t target = int64_t{pc} + insn.VRegB_31t();
  if (target < 0 || target + 4 > size_ || (target & 1) || cache_.instruction_widths[target]) return nullptr;
  const auto& payload = code_.InstructionAt(target);
  if (payload.Fetch16(0) != I::kArrayDataSignature) return nullptr;
  const auto& data = *reinterpret_cast<const I::ArrayDataPayload*>(&payload);
  const auto width = data.element_width;
  const uint64_t bytes = uint64_t{data.element_count} * width;
  if (width > 8 || !std::has_single_bit(width) || bytes >= UINT32_MAX || target + 4 + (bytes + 1) / 2 > size_)
    return nullptr;
  return &data;
}

std::optional<FieldAccess> Compiler::ReadField(uint32_t pc, const I& insn) const {
  const auto op = insn.Opcode();
  const bool is_static = op >= I::SGET;
  const auto field_index = is_static ? insn.VRegB_21c() : insn.VRegC_22c();
  if (field_index >= dex_.NumFieldIds()) return {};
  const char type = dex_.GetFieldTypeDescriptorView(field_index).front();
  const auto& member = cache_.members[cache_.site_indices[pc]];
  return FieldAccess{static_cast<Field*>(member.resolved), type,
                     is_static ? insn.VRegA_21c() : insn.VRegA_22c(), is_static,
                     is_static ? op >= I::SPUT : op >= I::IPUT};
}

// Verify the non-null path before treating a library DEX method as a no-op.
bool IsKotlinNullCheck(const Method& target) {
  if (target.signature != "(Ljava/lang/Object;Ljava/lang/String;)V" || !target.code_cache ||
      target.code_cache->code.TriesSize() || (target.flags & kFastExcluded)) return false;
  const auto& code = target.code_cache->code;
  if (!code.InsnsSizeInCodeUnits()) return false;
  const auto& check = code.InstructionAt(0);
  const auto op = check.Opcode();
  if ((op != I::IF_EQZ && op != I::IF_NEZ) || check.VRegA_21t() != code.RegistersSize() - code.InsSize())
    return false;
  const uint32_t nonnull = op == I::IF_EQZ ? 2 : check.VRegB_21t();
  return nonnull < code.InsnsSizeInCodeUnits() && target.code_cache->instruction_widths[nonnull] &&
      code.InstructionAt(nonnull).Opcode() == I::RETURN_VOID;
}

std::optional<InvokeSite> DescribeInvoke(const Method& method, const Class* string_class, uint32_t pc,
                                         const I& insn) {
  const auto& cache = *method.code_cache;
  const auto& dex = *method.owner->dex;
  const auto& site = cache.invokes[cache.site_indices[pc]];
  const bool range = site.operands.range;
  const auto op = static_cast<I::Code>(insn.Opcode() - (range ? I::INVOKE_VIRTUAL_RANGE - I::INVOKE_VIRTUAL : 0));
  const auto index = range ? insn.VRegB_3rc() : insn.VRegB_35c();
  if (index >= dex.NumMethodIds()) return {};
  const auto& id = dex.GetMethodId(index);
  const auto shorty = dex.GetMethodShortyView(id);
  const auto owner = dex.GetMethodDeclaringClassDescriptorView(id);
  const auto name = dex.GetMethodNameView(id);
  const Method* resolved = site.declaration;
  auto intrinsic = Intrinsic::None;
  if (op == I::INVOKE_VIRTUAL && owner == "Ljava/lang/String;" && string_class) {
    if (name == "length" && shorty == "I") intrinsic = Intrinsic::StringLength;
    if (name == "isEmpty" && shorty == "Z") intrinsic = Intrinsic::StringIsEmpty;
    if (name == "charAt" && shorty == "CI") intrinsic = Intrinsic::StringCharAt;
    if (name == "hashCode" && shorty == "I") intrinsic = Intrinsic::StringHash;
    if (name == "equals" && shorty == "ZL") {
      const auto* params = dex.GetProtoParameters(dex.GetProtoId(id.proto_idx_));
      if (params && params->Size() == 1 &&
          dex.GetTypeDescriptorView(params->GetTypeItem(0).type_idx_) == "Ljava/lang/Object;")
        intrinsic = Intrinsic::StringEquals;
    }
  } else if (op == I::INVOKE_VIRTUAL && owner == "Ljava/lang/Object;" && name == "getClass" &&
             resolved && resolved->builtin && site.receivers.front().target == resolved &&
             resolved->signature == "()Ljava/lang/Class;") {
    intrinsic = Intrinsic::GetClass;
  } else if (op == I::INVOKE_STATIC && resolved && resolved->owner->init_state == InitState::Initialized) {
    if (owner == "Lkotlin/jvm/internal/Intrinsics;" &&
        (name == "checkNotNullParameter" || name == "checkNotNullExpressionValue") && IsKotlinNullCheck(*resolved)) {
      intrinsic = Intrinsic::CheckNotNull;
    } else if (resolved->builtin && !resolved->code && !(resolved->flags & kFastExcluded)) {
      if (owner == "Ljava/lang/System;" && name == "arraycopy" &&
          resolved->signature == "(Ljava/lang/Object;ILjava/lang/Object;II)V") {
        intrinsic = Intrinsic::ArrayCopy;
      } else if (owner == "Ljava/lang/Math;" && shorty.size() >= 2) {
        const bool numeric = std::string_view("IJFD").find(shorty[0]) != std::string_view::npos;
        if (numeric && shorty[0] == shorty[1]) {
          if (name == "abs" && shorty.size() == 2) intrinsic = Intrinsic::Abs;
          if (name == "sqrt" && shorty == "DD") intrinsic = Intrinsic::Sqrt;
          if (shorty.size() == 3 && shorty[0] == shorty[2]) {
            if (name == "min") intrinsic = Intrinsic::Min;
            if (name == "max") intrinsic = Intrinsic::Max;
          }
        }
      } else if ((owner == "Ljava/lang/Float;" &&
                  ((name == "floatToRawIntBits" && shorty == "IF") ||
                   (name == "intBitsToFloat" && shorty == "FI"))) ||
                 (owner == "Ljava/lang/Double;" &&
                  ((name == "doubleToRawLongBits" && shorty == "JD") ||
                   (name == "longBitsToDouble" && shorty == "DJ")))) {
        intrinsic = Intrinsic::BitCast;
      } else if ((owner == "Ljava/lang/Integer;" && shorty == "II") ||
                 (owner == "Ljava/lang/Long;" && shorty == "IJ")) {
        if (name == "numberOfLeadingZeros") intrinsic = Intrinsic::Clz;
        if (name == "numberOfTrailingZeros") intrinsic = Intrinsic::Ctz;
        if (name == "bitCount") intrinsic = Intrinsic::Popcnt;
      }
    }
  }
  return InvokeSite{site, op, shorty, intrinsic};
}

std::optional<InvokeSite> Compiler::ReadInvoke(uint32_t pc, const I& insn) const {
  return DescribeInvoke(method_, string_class_, pc, insn);
}

Object* Compiler::ResolvedLiteral(uint32_t pc, I::Code op) const {
  void* resolved = cache_.members[cache_.site_indices[pc]].resolved;
  if (op == I::CONST_CLASS) return resolved ? static_cast<Class*>(resolved)->mirror : nullptr;
  return static_cast<Object*>(resolved);
}

bool Compiler::MarkInvoke(const InvokeSite& site) {
  const auto& args = site.cache.operands;
  size_t pos = 0;
  if (site.op != I::INVOKE_STATIC) {
    if (!args.size() || !Use(args[pos++], 'L')) return false;
  }
  for (char type : site.shorty.substr(1)) {
    const auto words = IsWide(type) ? 2u : 1u;
    if (pos + words > args.size() || (words == 2 && args[pos + 1] != args[pos] + 1) ||
        !Use(args[pos], type)) return false;
    pos += words;
  }
  return pos == args.size();
}

std::optional<char> Compiler::FilledComponent(const I& insn) const {
  const uint32_t index = insn.Opcode() == I::FILLED_NEW_ARRAY_RANGE ? insn.VRegB_3rc() : insn.VRegB_35c();
  if (index >= dex_.NumTypeIds()) return {};
  const auto descriptor = dex_.GetTypeDescriptorView(art::dex::TypeIndex(index));
  if (descriptor.size() < 2 || descriptor.front() != '[' || IsWide(descriptor[1])) return {};
  return descriptor[1];
}

bool Compiler::HasMoveResult(uint32_t pc) const {
  const uint32_t next = pc + cache_.instruction_widths[pc];
  if (next >= size_ || !cache_.instruction_widths[next]) return false;
  const auto op = code_.InstructionAt(next).Opcode();
  return op >= I::MOVE_RESULT && op <= I::MOVE_RESULT_OBJECT;
}

bool Compiler::Inspect(uint32_t pc, const I& insn) {
  const auto op = insn.Opcode();
  switch (op) {
    case I::NOP: case I::RETURN_VOID: return true;
    case I::MOVE ... I::MOVE_OBJECT_16: {
      const char type = op < I::MOVE_WIDE ? 'I' : op < I::MOVE_OBJECT ? 'W' : 'L';
      return Define(insn.VRegA(), type) && Use(insn.VRegB(), type);
    }
    case I::MOVE_RESULT ... I::MOVE_RESULT_OBJECT: {
      const char type = op == I::MOVE_RESULT ? 'I' : op == I::MOVE_RESULT_WIDE ? 'W' : 'L';
      accesses_.push_back({registers_, kBoth, true});
      accesses_.push_back({registers_, IsReference(type) ? kReference : kBits, false});
      return Define(insn.VRegA_11x(), type);
    }
    case I::MOVE_EXCEPTION:
      accesses_.push_back({registers_ + 1, kReference, true});
      accesses_.push_back({registers_ + 1, kReference, false});
      return Define(insn.VRegA_11x(), 'L');
    case I::RETURN_WIDE: return Use(insn.VRegA_11x(), method_.shorty.front());
    case I::RETURN_OBJECT: return Use(insn.VRegA_11x(), 'L');
    case I::THROW:
      fast_ = false;
      return Use(insn.VRegA_11x(), 'L');
    case I::RETURN: return Use(insn.VRegA_11x(), method_.shorty.front());
    case I::CONST_4 ... I::CONST_WIDE_HIGH16: {
      const auto constant = DecodeConstant(insn);
      // Zero also represents null. Its definition still kills the old reference.
      return Define(constant.reg, constant.wide ? 'W' : 'I', constant.bits || constant.wide);
    }
    case I::CONST_STRING: case I::CONST_STRING_JUMBO: case I::CONST_CLASS:
      if (!ResolvedLiteral(pc, op)) fast_ = false;
      return Define(insn.VRegA(), 'L');
    case I::NEW_INSTANCE:
      fast_ = false;
      return Define(insn.VRegA(), 'L');
    case I::MONITOR_ENTER: case I::MONITOR_EXIT:
      fast_ = false;
      has_monitors_ = true;
      return Use(insn.VRegA(), 'L');
    case I::CHECK_CAST: case I::FILL_ARRAY_DATA:
      fast_ = false;
      return Use(insn.VRegA(), 'L');
    case I::INSTANCE_OF:
      fast_ = false;
      return Define(insn.VRegA_22c(), 'I') && Use(insn.VRegB_22c(), 'L');
    case I::ARRAY_LENGTH: return Define(insn.VRegA_12x(), 'I') && Use(insn.VRegB_12x(), 'L');
    case I::NEW_ARRAY:
      fast_ = false;
      return Define(insn.VRegA_22c(), 'L') && Use(insn.VRegB_22c(), 'I');
    case I::FILLED_NEW_ARRAY: case I::FILLED_NEW_ARRAY_RANGE: {
      fast_ = false;
      const auto component = FilledComponent(insn);
      if (!component) return false;
      const InvokeRegisters operands(insn, op == I::FILLED_NEW_ARRAY_RANGE);
      if (!operands.range && operands.size() > I::kMaxVarArgRegs) return false;
      for (size_t i = 0; i < operands.size(); ++i) if (!Use(operands[i], *component)) return false;
      accesses_.push_back({registers_, kBoth, true});
      return true;
    }
    case I::GOTO ... I::GOTO_32: return AddTarget(pc, ReadOffset(insn));
    case I::PACKED_SWITCH: case I::SPARSE_SWITCH: {
      const auto cases = ReadSwitch(pc, insn);
      if (!cases || !Use(insn.VRegA_31t(), 'I') || !std::ranges::is_sorted(cases->keys) ||
          std::ranges::adjacent_find(cases->keys) != cases->keys.end()) return false;
      for (const auto delta : cases->targets) if (!AddTarget(pc, delta)) return false;
      return true;
    }
    case I::IF_EQ ... I::IF_LEZ: {
      const bool zero = op >= I::IF_EQZ;
      const auto condition = zero ? op - I::IF_EQZ : op - I::IF_EQ;
      const char type = condition < 2 ? '?' : 'I';
      return Use(insn.VRegA(), type) && (zero || Use(insn.VRegB(), type)) && AddTarget(pc, ReadOffset(insn));
    }
    case I::CMPL_FLOAT ... I::CMP_LONG:
      return Define(insn.VRegA_23x(), 'I') && Use(insn.VRegB_23x(), CompareType(op)) &&
          Use(insn.VRegC_23x(), CompareType(op));
    case I::AGET ... I::APUT_SHORT: {
      const bool put = op >= I::APUT;
      const char type = kStorageTypes[op - (put ? I::APUT : I::AGET)];
      const uint32_t reg = insn.VRegA_23x();
      if (op == I::APUT_OBJECT) fast_ = false;
      if (!Use(insn.VRegB_23x(), 'L') || !Use(insn.VRegC_23x(), 'I')) return false;
      if (!MarkLocal(reg, type)) return false;
      // The interpreter checks the component at run time. If the encoding
      // and the actual component disagree it may use either lane or width.
      accesses_.push_back({reg, kBoth, !put});
      if (put && reg + 1 < registers_) accesses_.push_back({reg + 1, kBits, false});
      return true;
    }
    case I::IGET ... I::SPUT_SHORT: {
      const auto field = ReadField(pc, insn);
      if (!field) return false;
      if (!field->resolved || (field->is_static && field->resolved->owner->init_state != InitState::Initialized))
        fast_ = false;
      return Access(field->reg, field->type, !field->is_put) && (field->is_static || Use(insn.VRegB_22c(), 'L'));
    }
    case I::INVOKE_VIRTUAL ... I::INVOKE_INTERFACE:
    case I::INVOKE_VIRTUAL_RANGE ... I::INVOKE_INTERFACE_RANGE: {
      const auto site = ReadInvoke(pc, insn);
      if (!site) return false;
      if (site->intrinsic == Intrinsic::None || site->intrinsic == Intrinsic::ArrayCopy) fast_ = false;
      if (HasMoveResult(pc)) accesses_.push_back({registers_, kBoth, true});
      return MarkInvoke(*site);
    }
    case I::NEG_INT ... I::INT_TO_SHORT: {
      const auto& unary = kUnary[op - I::NEG_INT];
      return Define(insn.VRegA_12x(), unary.to) && Use(insn.VRegB_12x(), unary.from);
    }
    case I::ADD_INT ... I::USHR_INT_LIT8: {
      const auto arith = DecodeArithmetic(insn);
      return Define(arith.dest, arith.type) && Use(arith.lhs, arith.type) &&
          (arith.literal || Use(arith.rhs, arith.RhsType()));
    }
    default: return false;
  }
}

bool Compiler::Analyze() {
  const auto& widths = cache_.instruction_widths;
  if (!size_ || !widths[0]) return false;
  uint32_t reg = registers_ - code_.InsSize();
  if (!method_.IsStatic() && !MarkLocal(reg++, 'L')) return false;
  for (char type : std::string_view(method_.shorty).substr(1)) {
    if (!MarkLocal(reg, type)) return false;
    reg += IsWide(type) ? 2 : 1;
  }

  block_by_pc_[0] = 0;
  uint32_t previous_end = 0;
  for (uint32_t pc = 0; pc < size_; ++pc) {
    access_offsets_[pc] = accesses_.size();
    if (!widths[pc]) continue;
    const auto& insn = code_.InstructionAt(pc);
    if (!Inspect(pc, insn)) return false;
    if (pc != previous_end) block_by_pc_[pc] = 0;
    const uint32_t next = pc + widths[pc];
    const bool next_is_instruction = next < size_ && widths[next];
    // An aligned payload may be preceded by an unreachable nop spacer.
    if (insn.CanFlowThrough() && !next_is_instruction && insn.Opcode() != I::NOP) return false;
    if (next_is_instruction && (!insn.CanFlowThrough() || insn.IsBranch() || insn.IsSwitch()))
      block_by_pc_[next] = 0;
    previous_end = next;
  }
  access_offsets_.back() = accesses_.size();

  std::vector<bool> is_handler(size_);
  for (const auto& item : code_.TryItems()) {
    const uint32_t begin = item.start_addr_;
    const uint32_t count = item.insn_count_;
    if (begin >= size_ || count > size_ - begin) return false;
    std::fill_n(try_by_pc_.begin() + begin, count, catches_.size());
    auto& targets = catches_.emplace_back();
    for (art::CatchHandlerIterator handler(code_, item); handler.HasNext(); handler.Next()) {
      const auto pc = handler.GetHandlerAddress();
      if (pc >= size_ || !widths[pc]) return false;
      targets.push_back(pc);
      block_by_pc_[pc] = 0;
      is_handler[pc] = true;
    }
  }
  for (uint32_t pc = 0; pc < size_; ++pc) {
    if (block_by_pc_[pc] < 0) continue;
    block_by_pc_[pc] = blocks_.size();
    if (is_handler[pc]) handlers_.emplace_back(pc, blocks_.size());
    blocks_.push_back(pc);
  }
  for (auto& targets : catches_)
    for (auto& pc : targets) pc = block_by_pc_[pc];

  fast_ &= !has_backedge_ && handlers_.empty();
  AnalyzeLiveness();
  AnalyzeLoops();

  uint32_t next_local = kFirstRegister;
  const auto wide_only = [&](uint32_t slot) {
    return wide_access_[slot] && (!slot || !wide_access_[slot - 1]) && !wide_access_[slot + 1] &&
        !narrow_access_[slot] && !narrow_access_[slot + 1];
  };
  for (uint32_t slot = 0; slot < registers_; ++slot) {
    if (wide_only(slot)) {
      ++slot;
      continue;
    }
    if (uses_bits_[slot]) locals_[slot].bits = next_local++;
    if (uses_ref_[slot]) locals_[slot].ref = next_local++;
  }
  result_bits_ = next_local++;
  wide_temp_ = next_local++;
  wide_rhs_ = next_local++;
  for (uint32_t slot = 0; slot < registers_; ++slot) {
    if (!wide_only(slot)) continue;
    if ((wide_access_[slot] & 3) == 2) locals_[slot].double_wide = true;
    else locals_[slot].wide = next_local++;
  }
  first_double_ = next_local;
  for (auto& local : locals_) if (local.double_wide) local.wide = next_local++;
  local_end_ = next_local;
  return true;
}

bool Compiler::Safepoint(uint32_t pc) const {
  return pc == 0 || backedge_[pc] || code_.InstructionAt(pc).IsThrow() ||
      code_.InstructionAt(pc).Opcode() == I::NOP;
}

void Compiler::AnalyzeLiveness() {
  cfg_.resize(blocks_.size());
  const auto& widths = cache_.instruction_widths;
  const auto canonicalize = [](std::vector<uint32_t>& edges) {
    std::ranges::sort(edges);
    edges.erase(std::unique(edges.begin(), edges.end()), edges.end());
  };
  for (uint32_t block = 0; block < blocks_.size(); ++block) {
    auto& successors = cfg_[block].successors;
    uint32_t last = blocks_[block];
    for (uint32_t pc = last; pc < BlockEnd(block); ++pc) {
      if (!widths[pc]) continue;
      last = pc;
      if (try_by_pc_[pc] >= 0 && Safepoint(pc)) {
        for (const auto handler : catches_[try_by_pc_[pc]]) cfg_[handler].predecessors.push_back(block);
      }
    }
    const auto& insn = code_.InstructionAt(last);
    const auto next = last + widths[last];
    if (insn.CanFlowThrough() && next < size_ && widths[next]) successors.push_back(block_by_pc_[next]);
    if (insn.IsBranch()) successors.push_back(block_by_pc_[last + ReadOffset(insn)]);
    if (insn.IsSwitch()) {
      for (const auto delta : ReadSwitch(last, insn)->targets) successors.push_back(block_by_pc_[last + delta]);
    }
    canonicalize(successors);
    for (const auto target : successors) cfg_[target].predecessors.push_back(block);
  }

  RegisterSet live(registers_ + 2);
  std::vector<uint32_t> scratch;
  const auto transfer = [&](uint32_t block, bool record_safepoints) {
    live.Clear();
    for (const auto target : cfg_[block].successors) live.Add(cfg_[target].live_in);
    for (uint32_t pc = BlockEnd(block); pc-- > blocks_[block];) {
      if (!widths[pc]) continue;
      for (auto access : Accesses(pc)) if (access.defines) live.Apply(access);
      for (auto access : Accesses(pc)) if (!access.defines) live.Apply(access);
      if (!Safepoint(pc)) continue;
      // A throwing instruction has not committed its destination. Result
      // and caught values are installed by the handler before dispatch.
      if (try_by_pc_[pc] >= 0) {
        for (const auto handler : catches_[try_by_pc_[pc]]) live.Add(cfg_[handler].live_in, registers_ * 2);
      }
      if (record_safepoints) {
        spill_at_[pc] = live_offsets_.size();
        live_offsets_.push_back(live_lanes_.size());
        live.AppendTo(live_lanes_);
      }
    }
  };
  std::vector<uint32_t> work;
  std::vector<bool> queued(blocks_.size(), true);
  for (uint32_t block = 0; block < blocks_.size(); ++block) {
    canonicalize(cfg_[block].predecessors);
    work.push_back(block);
  }
  while (!work.empty()) {
    const auto block = work.back();
    work.pop_back();
    queued[block] = false;
    transfer(block, false);
    live.CopyTo(scratch);
    if (scratch == cfg_[block].live_in) continue;
    scratch.swap(cfg_[block].live_in);
    for (const auto pred : cfg_[block].predecessors) {
      if (queued[pred]) continue;
      queued[pred] = true;
      work.push_back(pred);
    }
  }
  for (uint32_t block = 0; block < blocks_.size(); ++block) transfer(block, true);
  live_offsets_.push_back(live_lanes_.size());
}

void Compiler::AnalyzeLoops() {
  const uint32_t count = blocks_.size();
  std::vector<uint32_t> last_latch(count);
  std::vector<bool> handler_entries(count);
  for (const auto& entry : handlers_) handler_entries[entry.second] = true;
  for (uint32_t block = 0; block < count; ++block) {
    for (const auto target : cfg_[block].successors) {
      if (target <= block) last_latch[target] = block + 1;
    }
  }

  loop_ends_.resize(count);
  forward_labels_.resize(count);
  loop_labels_.resize(count);
  for (uint32_t header = count; header-- > 0;) {
    const uint32_t end = last_latch[header];
    if (!end) continue;
    bool single_entry = true;
    for (uint32_t block = header + 1; block < end; ++block) {
      if (handler_entries[block] || (last_latch[block] && !loop_ends_[block]) ||
          std::ranges::any_of(cfg_[block].predecessors,
                              [&](uint32_t from) { return from < header || from >= end; })) {
        single_entry = false;
        break;
      }
    }
    if (single_entry) loop_ends_[header] = end;
  }

  dispatch_ids_.resize(count);
  for (uint32_t block = 0; block < count; ++block) {
    if (handler_entries[block] || (last_latch[block] && !loop_ends_[block]))
      dispatch_targets_.push_back(block);
  }
  if (dispatch_targets_.empty()) return;
  if (dispatch_targets_.front() != 0) dispatch_targets_.insert(dispatch_targets_.begin(), 0);
  for (uint32_t i = 0; i < dispatch_targets_.size(); ++i) dispatch_ids_[dispatch_targets_[i]] = i;
  for (auto& entry : handlers_) entry.second = dispatch_ids_[entry.second];
}

void Compiler::MarkDirty(uint32_t pc) {
  const auto update = [&](uint32_t reg, uint8_t lanes) {
    if (definitions_in_slots_) dirty_[reg] &= ~lanes;
    else dirty_[reg] |= lanes;
  };
  for (const auto access : Accesses(pc)) {
    if (access.defines) update(access.reg, access.lanes);
  }
  // A wide array load writes its high destination on the typed path.
  if (const auto& insn = code_.InstructionAt(pc); insn.Opcode() == I::AGET_WIDE)
    update(insn.VRegA_23x() + 1, kBoth);
}

void Compiler::CallHelper(Function function) {
  CallFunction(static_cast<uint32_t>(function));
}

void Compiler::Read(uint32_t reg, char type) {
  const auto word = [&](uint32_t local) {
    if (local == kNoLocal) Int(0);
    else Get(local);
  };
  if (IsReference(type)) {
    word(locals_[reg].ref);
  } else if (locals_[reg].wide != kNoLocal) {
    Get(locals_[reg].wide);
    if (locals_[reg].double_wide) Op(I64FromF64);
    if (!IsWide(type)) Op(WrapI64);
  } else if (reg && locals_[reg - 1].wide != kNoLocal) {
    Get(locals_[reg - 1].wide);
    if (locals_[reg - 1].double_wide) Op(I64FromF64);
    Long(32);
    Op(I64ShrU);
    Op(WrapI64);
  } else {
    word(locals_[reg].bits);
    if (IsWide(type)) {
      Op(ExtendI32U);
      word(locals_[reg + 1].bits);
      Op(ExtendI32U);
      Long(32);
      Op(I64Shl);
      Op(I64Or);
    }
  }
}

void Compiler::SetLocal(uint32_t local) {
  if (local == kNoLocal) Op(Drop);
  else Set(local);
}

void Compiler::Clear(uint32_t local) {
  if (local == kNoLocal) return;
  Int(0);
  Set(local);
}

void Compiler::Narrow(char type) {
  switch (type) {
    case 'Z': Int(1); Op(I32And); break;
    case 'B': Op(I32Extend8S); break;
    case 'C': Int(0xffff); Op(I32And); break;
    case 'S': Op(I32Extend16S); break;
  }
}

void Compiler::Write(uint32_t reg, char type) {
  if (IsReference(type)) {
    SetLocal(locals_[reg].ref);
    Clear(locals_[reg].bits);
  } else if (IsWide(type)) {
    if (locals_[reg].wide != kNoLocal) {
      if (locals_[reg].double_wide) Op(F64FromI64);
      Set(locals_[reg].wide);
      return;
    }
    Tee(wide_temp_);
    Op(WrapI64);
    Set(locals_[reg].bits);
    Get(wide_temp_);
    Long(32);
    Op(I64ShrU);
    Op(WrapI64);
    Set(locals_[reg + 1].bits);
    Clear(locals_[reg].ref);
    Clear(locals_[reg + 1].ref);
  } else {
    Narrow(type);
    SetLocal(locals_[reg].bits);
    Clear(locals_[reg].ref);
  }
}

void Compiler::ReadTyped(uint32_t reg, char type) {
  if (type == 'D' && locals_[reg].double_wide) {
    Get(locals_[reg].wide);
    return;
  }
  Read(reg, type);
  if (type == 'F') Op(F32FromI32);
  if (type == 'D') Op(F64FromI64);
}

void Compiler::WriteTyped(uint32_t reg, char type) {
  if (type == 'D' && locals_[reg].double_wide) {
    Set(locals_[reg].wide);
    return;
  }
  if (type == 'F') Op(I32FromF32);
  if (type == 'D') Op(I64FromF64);
  Write(reg, type);
}

void Compiler::LoadRegister(uint32_t reg, char type) {
  Get(kSlots);
  if (IsReference(type)) Load(Ref(reg));
  else {
    Load(Bits(reg));
    if (IsWide(type)) {
      Op(ExtendI32U);
      Get(kSlots);
      Load(Bits(reg + 1));
      Op(ExtendI32U);
      Long(32);
      Op(I64Shl);
      Op(I64Or);
    }
  }
  Write(reg, type);
}

void Compiler::ReadMemory(uint32_t pointer, uint32_t offset, char type) {
  Get(pointer);
  if (IsReference(type)) Load(offset + Value::ReferenceOffset());
  else if (IsWide(type)) LoadWide(offset + Value::BitsOffset());
  else Load(offset + Value::BitsOffset());
}

void Compiler::WriteMemory(uint32_t pointer, uint32_t offset, Operand value) {
  Get(pointer);
  if (IsReference(value.type)) Long(0);
  else {
    Read(value.reg, value.type);
    if (!IsWide(value.type)) {
      Narrow(value.type);
      Op(ExtendI32U);
    }
  }
  StoreWide(offset + Value::BitsOffset());
  Get(pointer);
  if (IsReference(value.type)) Read(value.reg, value.type);
  else Int(0);
  Store(offset + Value::ReferenceOffset());
}

void Compiler::FlushRegister(uint32_t reg, bool bits, bool ref) {
  if (bits) {
    if (reg == registers_) {
      Get(kSlots);
      Get(result_bits_);
      StoreWide(Bits(reg));
    } else if (reg < registers_ && (fast_ || uses_bits_[reg])) {
      Get(kSlots);
      Read(reg, 'I');
      // Fast entries reuse a slot that may previously have held a wide result.
      if (fast_) {
        Op(ExtendI32U);
        StoreWide(Bits(reg));
      } else {
        Store(Bits(reg));
      }
    }
  }
  if (ref && (reg >= registers_ || fast_ || uses_ref_[reg])) {
    Get(kSlots);
    if (reg == registers_) Get(kResultRef);
    else if (reg == registers_ + 1) Get(kCaught);
    else Read(reg, 'L');
    Store(Ref(reg));
  }
}

void Compiler::FlushLive(uint32_t pc, bool guaranteed) {
  emitted_spills_[pc] = true;
  const auto spill = spill_at_[pc];
  const auto begin = live_offsets_[spill];
  const auto live = std::span(live_lanes_).subspan(begin, live_offsets_[spill + 1] - begin);
  const bool commit = guaranteed || nested_ == instruction_nesting_;
  for (const auto lane : live) {
    const uint32_t reg = lane / 2;
    const uint8_t bit = 1 << (lane % 2);
    if (fast_ || (dirty_[reg] & bit)) FlushRegister(reg, bit == kBits, bit == kReference);
    // A guard may bypass the flush. Keep pending stores on its other path.
    if (commit) dirty_[reg] &= ~bit;
  }
}

void Compiler::SetFramePc(uint32_t pc) {
  Get(kFrame);
  Int(pc);
  Store(offsetof(DexWasmFrame, pc));
}

void Compiler::LoadResult(uint32_t slots, uint32_t result_index) {
  Get(slots);
  LoadWide(Bits(result_index));
  Set(result_bits_);
  Get(slots);
  Load(Ref(result_index));
  Set(kResultRef);
}

void Compiler::HandleUnwind(uint32_t pc, bool branch_to_dispatch) {
  Begin(If);
  if (try_by_pc_[pc] >= 0) {
    CallAt(Function::Catch, pc);
    Tee(kBlock);
    Int(0);
    Op(I32LtS);
    Begin(If);
    Exit(Status::Unwind);
    Close();
    Get(kSlots);
    Load(Ref(registers_ + 1));
    Set(kCaught);
    Long(0);
    Set(result_bits_);
    Clear(kResultRef);
    if (branch_to_dispatch) BranchTo(Br, DispatchDepth());
  } else {
    Exit(Status::Unwind);
  }
  Close();
}

void Compiler::SideExit(uint32_t pc, Status status) {
  FlushLive(pc);
  if (fast_) {
    RuntimePointer(&runtime_.jit_throw_pc);
    Int(pc);
    Store(0);
  } else {
    SetFramePc(pc);
  }
  Exit(status);
}

void Compiler::IncrementCheckpoints() {
  RuntimePointer(&runtime_.worker_checkpoints);
  Get(kTemp2);
  Store(0);
}

void Compiler::EmitCheckpoint(uint32_t pc, bool entry, bool guard) {
  if (guard) {
    Get(kBounded);
    Begin(If);
  }
  RuntimePointer(&runtime_.worker_checkpoints);
  Load(0);
  Int(1);
  Op(I32Add);
  Set(kTemp2);
  if (!fast_) IncrementCheckpoints();
  Get(kTemp2);
  Int(0xff);
  Op(I32And);
  Op(I32Eqz);
  Begin(If);
  if (fast_) {
    // Tier 0 counts the pending checkpoint after restoring its entry frame.
    SideExit(pc, Status::Checkpoint);
  } else {
    FlushLive(pc);
    CallAt(Function::Checkpoint, pc);
    HandleUnwind(pc, !entry);
  }
  Close();
  if (fast_) IncrementCheckpoints();
  if (guard) Close();
}

void Compiler::EmitReturn(std::optional<Operand> result) {
  if (result) {
    WriteMemory(kSlots, registers_ * sizeof(Value), *result);
  } else {
    Get(kSlots);
    Long(0);
    StoreWide(Bits(registers_));
    Get(kSlots);
    Int(0);
    Store(Ref(registers_));
  }
  Exit(Status::Returned);
}

void Compiler::EmitUnary(const I& insn) {
  const auto op = insn.Opcode();
  const auto& unary = kUnary[op - I::NEG_INT];
  if (op == I::NEG_INT) Int(0);
  if (op == I::NEG_LONG) Long(0);
  ReadTyped(insn.VRegB_12x(), unary.from);
  if (op == I::NOT_INT) Int(UINT32_MAX);
  if (op == I::NOT_LONG) Long(UINT64_MAX);
  if (unary.op == NumericPrefix) {
    // i32/i64.trunc_sat_f32/f64_s give Java's NaN and overflow results.
    Op(NumericPrefix);
    body_.U32((unary.to == 'J' ? 4 : 0) + (unary.from == 'D' ? 2 : 0));
  } else if (unary.op != Nop && op < I::INT_TO_BYTE) {
    Op(unary.op);
  }
  WriteTyped(insn.VRegA_12x(), unary.to);
}

void Compiler::EmitArithmetic(uint32_t pc, const I& insn) {
  const auto arith = DecodeArithmetic(insn);
  const auto lhs = [&] { ReadTyped(arith.lhs, arith.type); };
  const auto rhs = [&] {
    if (arith.literal) Int(*arith.literal);
    else ReadTyped(arith.rhs, arith.RhsType());
    if (arith.type == 'J' && arith.op >= Shl) Op(ExtendI32U);
  };

  if (arith.type == 'I' || arith.type == 'J') {
    const bool wide = arith.type == 'J';
    const auto& ops = wide ? kLongOps : kIntOps;
    if (arith.op == Div || arith.op == Rem) {
      const auto left = wide ? wide_temp_ : kTemp0;
      const auto right = wide ? wide_rhs_ : kTemp1;
      const auto constant = [&](int32_t value) {
        if (wide) Long(value);
        else Int(value);
      };
      rhs();
      Tee(right);
      Op(wide ? I64Eqz : I32Eqz);
      Begin(If);
      if (fast_) {
        SideExit(pc);
      } else {
        FlushLive(pc);
        CallAt(Function::DivideByZero, pc);
        HandleUnwind(pc);
        // The helper always throws.
        Op(Unreachable);
      }
      Close();
      lhs();
      Set(left);
      Get(right);
      constant(-1);
      Op(wide ? I64Eq : I32Eq);
      Begin(If, wide ? kI64 : kI32);
      constant(0);
      if (arith.op == Div) {
        Get(left);
        Op(wide ? I64Sub : I32Sub);
      }
      Op(Else);
      Get(left);
      Get(right);
      Op(ops[arith.op]);
      Close();
    } else {
      if (arith.literal && arith.op == Sub) {
        rhs();
        lhs();
      } else {
        lhs();
        rhs();
      }
      Op(ops[arith.op]);
    }
  } else {
    lhs();
    rhs();
    if (arith.op == Rem) CallHelper(arith.type == 'F' ? Function::Fmodf : Function::Fmod);
    else Op((arith.type == 'F' ? kFloatOps : kDoubleOps)[arith.op]);
  }
  WriteTyped(arith.dest, arith.type);
}

void Compiler::EmitCompare(const I& insn) {
  const auto op = insn.Opcode();
  const char type = CompareType(op);
  const auto operands = [&] {
    ReadTyped(insn.VRegB_23x(), type);
    ReadTyped(insn.VRegC_23x(), type);
  };
  if (type == 'J') {
    operands();
    Op(I64GtS);
    operands();
    Op(I64LtS);
  } else {
    const bool single = type == 'F';
    const bool greater_on_nan = op == I::CMPG_FLOAT || op == I::CMPG_DOUBLE;
    operands();
    if (greater_on_nan) {
      Op(single ? F32Le : F64Le);
      Op(I32Eqz);
    } else {
      Op(single ? F32Gt : F64Gt);
    }
    operands();
    if (greater_on_nan) {
      Op(single ? F32Lt : F64Lt);
    } else {
      Op(single ? F32Ge : F64Ge);
      Op(I32Eqz);
    }
  }
  Op(I32Sub);
  Write(insn.VRegA_23x(), 'I');
}

void Compiler::Jump(uint32_t pc, uint32_t target) {
  if (target > pc) {
    if (target != pc + cache_.instruction_widths[pc]) BranchTo(Br, ForwardDepth(target));
    return;
  }
  EmitCheckpoint(pc, false);
  const auto header = block_by_pc_[target];
  if (loop_labels_[header]) {
    BranchTo(Br, nested_ - loop_labels_[header]);
  } else {
    Int(dispatch_ids_[header]);
    Set(kBlock);
    BranchTo(Br, DispatchDepth());
  }
}

void Compiler::JumpIf(uint32_t pc, uint32_t target) {
  if (target > pc) {
    BranchTo(BrIf, ForwardDepth(target));
    return;
  }
  const auto label = loop_labels_[block_by_pc_[target]];
  if (label) {
    Tee(kCondition);
    Get(kBounded);
    Op(I32And);
    Begin(If);
    EmitCheckpoint(pc, false, /*guard=*/false);
    Close();
    Get(kCondition);
    BranchTo(BrIf, nested_ - label);
  } else {
    Begin(If);
    Jump(pc, target);
    Close();
  }
}

void Compiler::EmitConditional(uint32_t pc, const I& insn) {
  const auto op = insn.Opcode();
  const auto target = pc + ReadOffset(insn);
  if (target == pc + cache_.instruction_widths[pc]) return;
  const bool zero = op >= I::IF_EQZ;
  const auto condition = zero ? op - I::IF_EQZ : op - I::IF_EQ;
  const uint32_t lhs = insn.VRegA();
  const auto rhs = [&](char type) {
    if (zero) Int(0);
    else Read(insn.VRegB(), type);
  };
  Read(lhs, 'I');
  rhs('I');
  if (condition < 2) {
    Op(I32Eq);
    Read(lhs, 'L');
    rhs('L');
    Op(I32Eq);
    Op(I32And);
    if (condition == 1) Op(I32Eqz);
  } else {
    constexpr std::array predicates{I32LtS, I32GeS, I32GtS, I32LeS};
    Op(predicates[condition - 2]);
  }
  JumpIf(pc, target);
}

void Compiler::EmitSparse(uint32_t pc, uint32_t key, std::span<const int32_t> keys,
                          std::span<const int32_t> targets) {
  if (keys.empty()) return;
  const auto middle = keys.size() / 2;
  Read(key, 'I');
  Int(keys[middle]);
  if (keys.size() == 1) {
    Op(I32Eq);
    JumpIf(pc, pc + targets.front());
    return;
  }
  Op(I32LtS);
  Begin(If);
  EmitSparse(pc, key, keys.first(middle), targets.first(middle));
  Op(Else);
  EmitSparse(pc, key, keys.subspan(middle), targets.subspan(middle));
  Close();
}

void Compiler::EmitSwitch(uint32_t pc, const I& insn) {
  const auto cases = *ReadSwitch(pc, insn);
  const auto key = insn.VRegA_31t();
  if (insn.Opcode() == I::SPARSE_SWITCH) {
    EmitSparse(pc, key, cases.keys, cases.targets);
    return;
  }

  // Each backward destination gets a trampoline to its budget check. The
  // table's forward entries branch directly to the destination's block.
  std::vector<int32_t> backward;
  for (const auto delta : cases.targets) if (delta <= 0) backward.push_back(delta);
  std::ranges::sort(backward);
  backward.erase(std::unique(backward.begin(), backward.end()), backward.end());
  for (size_t i = 0; i < backward.size(); ++i) Begin(Block);
  Read(key, 'I');
  Int(cases.first_key);
  Op(I32Sub);
  Op(BrTable);
  body_.U32(cases.targets.size());
  for (const auto delta : cases.targets) {
    const auto depth = delta <= 0
        ? std::ranges::lower_bound(backward, delta) - backward.begin()
        : ForwardDepth(pc + delta);
    body_.U32(depth);
  }
  body_.U32(ForwardDepth(pc + cache_.instruction_widths[pc]));
  for (const auto delta : backward) {
    Close();
    Jump(pc, pc + delta);
  }
}

void Compiler::EmitOperation(uint32_t pc, std::optional<Operand> result) {
  if (fast_) {
    SideExit(pc);
    return;
  }
  FlushLive(pc);
  CallAt(Function::Operation, pc);
  HandleUnwind(pc);
  if (result) LoadRegister(result->reg, result->type);
  const auto op = code_.InstructionAt(pc).Opcode();
  if (op == I::FILLED_NEW_ARRAY || op == I::FILLED_NEW_ARRAY_RANGE) LoadResult(kSlots, registers_);
  definitions_in_slots_ |= nested_ == instruction_nesting_;
}

void Compiler::GuardClassLayout(uint32_t receiver_class, const Class& owner, Binding binding,
                                uint32_t pc, const void* target) {
  Begin(Block);
  Get(receiver_class);
  Pointer(&owner, binding, pc, 0, target);
  Op(I32Eq);
  BranchTo(BrIf, 0);
  Get(receiver_class);
  Load(MemberOffset(owner, &Class::jit_super_depth));
  Int(owner.jit_super_depth);
  Op(I32LeU);
  BranchTo(BrIf, 1);
  Get(receiver_class);
  Load(MemberOffset(owner, &Class::jit_superclasses));
  Load(owner.jit_super_depth * sizeof(Class*));
  Pointer(&owner, binding, pc, 0, target);
  Op(I32Ne);
  BranchTo(BrIf, 1);
  Close();
}

void Compiler::EmitField(uint32_t pc, const FieldAccess& field, const I& insn) {
  const Operand value{field.reg, field.type};
  const auto result = field.is_put ? std::nullopt : std::optional(value);
  if (!field.resolved || (field.is_static ? field.resolved->owner->init_state != InitState::Initialized
                                        : field.resolved->owner->IsInterface()) ||
      (field.is_static && field.is_put && IsReference(field.type) && field.resolved->owner->dex)) {
    EmitOperation(pc, result);
    return;
  }

  uint32_t offset = 0;
  if (field.is_static) {
    Pointer(&field.resolved->value, Binding::StaticField, pc, 0, field.resolved);
    Set(kTemp0);
  } else {
    Begin(Block);
    Begin(Block);
    Read(insn.VRegB_22c(), 'L');
    Tee(kTemp0);
    Op(I32Eqz);
    BranchTo(BrIf, 0);
    ObjectClass(kTemp0);
    Set(kTemp1);
    GuardClassLayout(kTemp1, *field.resolved->owner, Binding::FieldOwner, pc, field.resolved);
    if (field.is_put && IsReference(field.type)) EmitWriteBarrier(kTemp0, value);
    Get(kTemp0);
    Load(offsetof(Object, jit_fields_data));
    Set(kTemp0);
    offset = field.resolved->slot * sizeof(Value);
  }
  if (field.is_put) WriteMemory(kTemp0, offset, value);
  else {
    ReadMemory(kTemp0, offset, field.type);
    Write(field.reg, field.type);
  }
  if (!field.is_static) {
    BranchTo(Br, 1);
    Close();
    EmitOperation(pc, result);
    Close();
  }
}

void Compiler::EmitWriteBarrier(uint32_t holder, Operand value) {
  Get(holder);
  Load(offsetof(Object, heap_index));
  RuntimePointer(runtime_.heap.OldEndAddress());
  Load(0);
  Op(I32LtU);
  Get(holder);
  LoadByte(offsetof(Object, dirty_old));
  Op(I32Eqz);
  Op(I32And);
  Begin(If);
  Get(holder);
  Read(value.reg, value.type);
  CallHelper(Function::WriteBarrier);
  Close();
}

void Compiler::EmitArrayLength(uint32_t pc, const I& insn) {
  Begin(Block);
  Begin(Block);
  Read(insn.VRegB_12x(), 'L');
  Tee(kTemp0);
  Op(I32Eqz);
  BranchTo(BrIf, 0);
  ObjectClass(kTemp0);
  LoadByte(ClassKind());
  Int('[');
  Op(I32Ne);
  BranchTo(BrIf, 0);
  Get(kTemp0);
  Load(offsetof(Object, jit_elements_len));
  Write(insn.VRegA_12x(), 'I');
  BranchTo(Br, 1);
  Close();
  EmitOperation(pc, Operand{insn.VRegA_12x(), 'I'});
  Close();
}

void Compiler::EmitArray(uint32_t pc, const I& insn) {
  const bool put = insn.Opcode() >= I::APUT;
  const auto storage = insn.Opcode() - (put ? I::APUT : I::AGET);
  const auto type = kStorageTypes[storage];
  const bool reference = IsReference(type);
  const auto element_shift = reference ? 2 : PrimitiveShift(type);
  const Operand value{insn.VRegA_23x(), type};
  const auto index = insn.VRegC_23x();

  Begin(Block);
  Begin(Block);
  Read(insn.VRegB_23x(), 'L');
  Tee(kTemp0);
  Op(I32Eqz);
  BranchTo(BrIf, 0);
  ObjectClass(kTemp0);
  if (put && reference) Tee(kTemp1);
  LoadByte(MemberOffset(*method_.owner, &Class::array_element_kind));
  Int(type);
  Op(I32Ne);
  Begin(If);
  // The file verifier checks encoding and register bounds. A mismatched
  // component would make Tier 0 read/write a different kind of register.
  SideExit(pc);
  Close();

  Read(index, 'I');
  Get(kTemp0);
  Load(offsetof(Object, jit_elements_len));
  Op(I32LtU);
  Op(I32Eqz);
  BranchTo(BrIf, 0);
  if (put && reference) {
    Read(value.reg, type);
    Tee(kTemp2);
    Begin(If);
    ObjectClass(kTemp2);
    Get(kTemp1);
    Load(MemberOffset(*method_.owner, &Class::component));
    Tee(kTemp1);
    Op(I32Ne);
    if (const auto* object_class = runtime_.linker.FindLinkedClass("Ljava/lang/Object;")) {
      Get(kTemp1);
      Pointer(object_class, Binding::ObjectClass);
      Op(I32Ne);
      Op(I32And);
    }
    BranchTo(BrIf, 1);  // Subtypes and covariant arrays are checked in the runtime.
    Close();
  }
  if (put && reference) EmitWriteBarrier(kTemp0, value);
  Get(kTemp0);
  Load(offsetof(Object, jit_elements_data));
  if (!reference) {
    Tee(kTemp0);
    Op(I32Eqz);
    BranchTo(BrIf, 0);
    Get(kTemp0);
  }
  Read(index, 'I');
  if (element_shift != 0) {
    Int(element_shift);
    Op(I32Shl);
  }
  Op(I32Add);
  if (put) {
    Read(value.reg, type);
    if (type == 'Z') Narrow(type);
    Memory(kArrayStores[storage], element_shift, 0);
  } else {
    Memory(kArrayLoads[storage], element_shift, 0);
    Write(value.reg, reference || IsWide(type) ? type : 'I');
  }
  BranchTo(Br, 1);
  Close();
  EmitOperation(pc, put ? std::nullopt : std::optional(value));
  Close();
}

void Compiler::EmitFillArray(uint32_t pc, const I& insn) {
  const auto* payload = ReadArrayData(pc, insn);
  if (!payload) {
    EmitOperation(pc, {});
    return;
  }
  const auto width = payload->element_width;
  const auto count = payload->element_count;
  const bool check_boolean = width == 1 &&
      std::ranges::any_of(std::span(payload->data, count), [](uint8_t byte) { return byte > 1; });
  Begin(Block);
  Begin(Block);
  Read(insn.VRegA_31t(), 'L');
  Tee(kTemp0);
  Op(I32Eqz);
  BranchTo(BrIf, 0);
  ObjectClass(kTemp0);
  if (check_boolean) Tee(kTemp1);
  LoadByte(MemberOffset(*method_.owner, &Class::primitive_array_shift));
  Int(std::countr_zero(width));
  Op(I32Ne);
  BranchTo(BrIf, 0);
  Get(kTemp0);
  Load(offsetof(Object, jit_elements_len));
  Int(count);
  Op(I32LtU);
  BranchTo(BrIf, 0);
  if (count != 0) {
    // The runtime normalizes boolean payloads with noncanonical bytes.
    if (check_boolean) {
      Get(kTemp1);
      Load(MemberOffset(*method_.owner, &Class::component));
      LoadByte(ClassKind());
      Int('Z');
      Op(I32Eq);
      BranchTo(BrIf, 0);
    }
    Get(kTemp0);
    Load(offsetof(Object, jit_elements_data));
    Tee(kTemp0);
    Op(I32Eqz);
    BranchTo(BrIf, 0);
    Get(kTemp0);
    Pointer(payload->data, Binding::DexData, Address(payload->data) - Address(code_.Insns()));
    Int(count * width);
    CopyMemory();
  }
  BranchTo(Br, 1);
  Close();
  EmitOperation(pc, {});
  Close();
}

const Class* NewInstanceType(Runtime& runtime, const Method& method, const I& insn, const void* resolved) {
  if (resolved) return static_cast<const Class*>(resolved);
  const auto index = insn.VRegB_21c();
  const auto& dex = *method.owner->dex;
  return index < dex.NumTypeIds() ? runtime.linker.FindLinkedClass(dex.GetTypeDescriptorView(art::dex::TypeIndex(index)))
                                  : nullptr;
}

bool CanInlineAllocation(const Class* type, const Class* string_class) {
  if (!type || type->kind != 'L' || type == string_class || (type->flags & (art::kAccAbstract | art::kAccInterface)))
    return false;
  static const auto finalize = MemberKey("finalize", "()V");
  const auto* method = type->FindVirtual(finalize);
  return !method || !method->owner->super;
}

void Compiler::EmitNewInstance(uint32_t pc, const I& insn) {
  const Operand result{insn.VRegA_21c(), 'L'};
  const auto* type = NewInstanceType(runtime_, method_, insn, cache_.members[cache_.site_indices[pc]].resolved);
  if (!CanInlineAllocation(type, string_class_)) {
    EmitOperation(pc, result);
    return;
  }

  Begin(Block);
  Begin(Block);
  RuntimePointer(&runtime_);
  Pointer(type, Binding::NewInstance, pc, 0, type);
  CallHelper(Function::TryAllocate);
  Tee(kTemp0);
  Op(I32Eqz);
  BranchTo(BrIf, 0);
  Get(kTemp0);
  Write(result.reg, 'L');
  BranchTo(Br, 1);
  Close();
  EmitOperation(pc, result);
  Close();
}

void Compiler::EmitObjectOperation(uint32_t pc, const I& insn) {
  switch (const auto op = insn.Opcode(); op) {
    case I::CONST_STRING: case I::CONST_STRING_JUMBO: case I::CONST_CLASS:
      if (auto* literal = ResolvedLiteral(pc, op)) {
        const void* type = op == I::CONST_CLASS ? cache_.members[cache_.site_indices[pc]].resolved : nullptr;
        Pointer(literal, Binding::Literal, pc, 0, type);
        Write(insn.VRegA(), 'L');
      } else {
        EmitOperation(pc, Operand{uint32_t(insn.VRegA()), 'L'});
      }
      break;
    case I::NEW_INSTANCE:
      EmitNewInstance(pc, insn);
      break;
    case I::NEW_ARRAY:
      EmitOperation(pc, Operand{insn.VRegA_22c(), 'L'});
      break;
    case I::FILL_ARRAY_DATA:
      EmitFillArray(pc, insn);
      break;
    case I::CHECK_CAST: case I::INSTANCE_OF: {
      const auto* target = static_cast<const Class*>(cache_.members[cache_.site_indices[pc]].resolved);
      const bool instance = op == I::INSTANCE_OF;
      const auto result = instance ? std::optional(Operand{insn.VRegA_22c(), 'I'}) : std::nullopt;
      if (!target) {
        EmitOperation(pc, result);
        break;
      }
      Begin(Block);
      Read(instance ? insn.VRegB_22c() : insn.VRegA_21c(), 'L');
      Tee(kTemp0);
      Op(I32Eqz);
      if (instance) {
        Begin(If);
        Int(0);
        Write(result->reg, 'I');
        BranchTo(Br, 1);
        Close();
      } else {
        BranchTo(BrIf, 0);
      }
      ObjectClass(kTemp0);
      Pointer(target, Binding::Type, pc, 0, target);
      Op(I32Eq);
      if (instance) {
        Begin(If);
        Int(1);
        Write(result->reg, 'I');
        BranchTo(Br, 1);
        Close();
      } else {
        BranchTo(BrIf, 0);
      }
      EmitOperation(pc, result);
      Close();
      break;
    }
    default: EmitOperation(pc, {}); break;
  }
}

void Compiler::EmitSlowInvoke(uint32_t pc) {
  if (fast_) {
    SideExit(pc);
    return;
  }
  FlushLive(pc);
  CallAt(Function::Invoke, pc);
  HandleUnwind(pc);
  if (HasMoveResult(pc)) LoadResult(kSlots, registers_);
  definitions_in_slots_ |= nested_ == instruction_nesting_;
}

void Compiler::GuardCallDepth() {
  RuntimePointer(&runtime_.call_depth);
  Load(0);
  RuntimePointer(&runtime_.options.max_call_depth);
  Load(0);
  Op(I32LtU);
  Op(I32Eqz);
  BranchTo(BrIf, 0);
}

void Compiler::GuardInlineCheckpoint() {
  Get(kBounded);
  Begin(If);
  RuntimePointer(&runtime_.worker_checkpoints);
  Load(0);
  Int(1);
  Op(I32Add);
  Tee(kTemp2);
  Int(0xff);
  Op(I32And);
  Op(I32Eqz);
  BranchTo(BrIf, 1);
  IncrementCheckpoints();
  Close();
}

void Compiler::SetInvokeResult(uint32_t pc, char type) {
  if (!HasMoveResult(pc)) {
    Op(Drop);
    return;
  }
  if (IsReference(type)) {
    Set(kResultRef);
    Long(0);
    Set(result_bits_);
  } else {
    if (!IsWide(type)) Op(ExtendI32U);
    Set(result_bits_);
    Clear(kResultRef);
  }
}

void Compiler::EmitArrayCopy(uint32_t pc, const InvokeRegisters& args) {
  Begin(Block);
  Begin(Block);
  GuardCallDepth();
  for (const auto [argument, local] : {std::pair{0, kTemp0}, std::pair{2, kTemp1}}) {
    Read(args[argument], 'L');
    Tee(local);
    Op(I32Eqz);
    BranchTo(BrIf, 0);
  }
  ObjectClass(kTemp0);
  Tee(kTemp2);
  ObjectClass(kTemp1);
  Op(I32Ne);
  BranchTo(BrIf, 0);
  Get(kTemp2);
  LoadByte(MemberOffset(*method_.owner, &Class::primitive_array_shift));
  Tee(kTemp2);
  Int(Class::kNotPrimitiveArray);
  Op(I32Eq);
  BranchTo(BrIf, 0);

  Read(args[4], 'I');
  Tee(kCondition);
  Read(args[1], 'I');
  Op(I32Or);
  Read(args[3], 'I');
  Op(I32Or);
  Int(0);
  Op(I32LtS);
  BranchTo(BrIf, 0);
  // Both terms are nonnegative Java ints, so their unsigned sum cannot wrap.
  const auto check_range = [&](uint32_t array, uint32_t position) {
    Read(args[position], 'I');
    Get(kCondition);
    Op(I32Add);
    Get(array);
    Load(offsetof(Object, jit_elements_len));
    Op(I32GtU);
    BranchTo(BrIf, 0);
  };
  check_range(kTemp0, 1);
  check_range(kTemp1, 3);
  Get(kCondition);
  Op(I32Eqz);
  BranchTo(BrIf, 1);

  for (const auto array : {kTemp0, kTemp1}) {
    Get(array);
    Load(offsetof(Object, jit_elements_data));
    Tee(array);
    Op(I32Eqz);
    BranchTo(BrIf, 0);
  }
  const auto address = [&](uint32_t array, uint32_t position) {
    Get(array);
    Read(args[position], 'I');
    Get(kTemp2);
    Op(I32Shl);
    Op(I32Add);
  };
  address(kTemp1, 3);
  address(kTemp0, 1);
  Get(kCondition);
  Get(kTemp2);
  Op(I32Shl);
  CopyMemory();
  BranchTo(Br, 1);
  Close();
  EmitSlowInvoke(pc);
  Close();
}

void Compiler::EmitIntrinsic(uint32_t pc, const InvokeSite& site) {
  const auto kind = site.intrinsic;
  const auto type = site.shorty.front();
  const auto arg = [&](uint32_t index, char value_type) { Read(site.cache.operands[index], value_type); };
  if (kind == Intrinsic::ArrayCopy) {
    EmitArrayCopy(pc, site.cache.operands);
    return;
  }
  if (kind == Intrinsic::CheckNotNull) {
    Begin(Block);
    Begin(Block);
    GuardCallDepth();
    arg(0, 'L');
    Op(I32Eqz);
    BranchTo(BrIf, 0);
    GuardInlineCheckpoint();
    BranchTo(Br, 1);
    Close();
    EmitSlowInvoke(pc);
    Close();
    return;
  }
  if (site.op == I::INVOKE_STATIC) {
    Begin(Block);
    Begin(Block);
    GuardCallDepth();
    const char input_type = site.shorty[1];
    const bool wide = IsWide(input_type);
    const bool floating = input_type == 'F' || input_type == 'D';
    const bool single = input_type == 'F';
    const auto rhs = wide ? 2u : 1u;
    const auto typed = [&](uint32_t index) { ReadTyped(site.cache.operands[index], input_type); };
    const auto zero = [&] {
      if (wide) Long(0);
      else Int(0);
    };
    switch (kind) {
      case Intrinsic::BitCast: arg(0, input_type); break;
      case Intrinsic::Clz: case Intrinsic::Ctz: case Intrinsic::Popcnt: {
        const auto ordinal = static_cast<uint8_t>(kind) - static_cast<uint8_t>(Intrinsic::Clz);
        arg(0, input_type);
        Op(static_cast<WasmOp>((wide ? I64Clz : I32Clz) + ordinal));
        if (wide) Op(WrapI64);
        break;
      }
      case Intrinsic::Abs:
        if (floating) {
          typed(0);
          Op(single ? F32Abs : F64Abs);
        } else {
          zero();
          typed(0);
          Op(wide ? I64Sub : I32Sub);
          typed(0);
          typed(0);
          zero();
          Op(wide ? I64LtS : I32LtS);
          Op(Select);
        }
        break;
      case Intrinsic::Min: case Intrinsic::Max: {
        const bool min = kind == Intrinsic::Min;
        if (floating) {
          // Preserve Java's input NaN payload as well as signed zero.
          const auto nan = single ? F32Ne : F64Ne;
          const auto result = single ? kF32 : kF64;
          typed(0);
          typed(0);
          Op(nan);
          Begin(If, result);
          typed(0);
          Op(Else);
          typed(rhs);
          typed(rhs);
          Op(nan);
          Begin(If, result);
          typed(rhs);
          Op(Else);
          typed(0);
          typed(rhs);
          Op(single ? (min ? F32Min : F32Max) : (min ? F64Min : F64Max));
          Close();
          Close();
        } else {
          typed(0);
          typed(rhs);
          typed(0);
          typed(rhs);
          Op(wide ? (min ? I64LtS : I64GtS) : (min ? I32LtS : I32GtS));
          Op(Select);
        }
        break;
      }
      case Intrinsic::Sqrt:
        typed(0);
        Op(F64Sqrt);
        break;
      default: std::unreachable();
    }
    if (floating && kind != Intrinsic::BitCast) Op(single ? I32FromF32 : I64FromF64);
    SetInvokeResult(pc, type);
    BranchTo(Br, 1);
    Close();
    EmitSlowInvoke(pc);
    Close();
    return;
  }

  Begin(Block);
  Begin(Block);
  arg(0, 'L');
  Tee(kTemp0);
  Op(I32Eqz);
  BranchTo(BrIf, 0);
  GuardCallDepth();
  ObjectClass(kTemp0);
  if (kind == Intrinsic::GetClass) {
    const auto& receiver = site.cache.receivers.front();
    Tee(kTemp1);
    Pointer(receiver.receiver, Binding::InlineReceiver, pc, 0, receiver.receiver);
    Op(I32Ne);
    BranchTo(BrIf, 0);
    Get(kTemp1);
    Load(MemberOffset(*method_.owner, &Class::mirror));
    Tee(kTemp1);
    Op(I32Eqz);
    BranchTo(BrIf, 0);
    Get(kTemp1);
  } else {
    Pointer(string_class_, Binding::StringClass);
    Op(I32Ne);
    BranchTo(BrIf, 0);
    if (kind == Intrinsic::StringCharAt) {
      arg(1, 'I');
      Get(kTemp0);
      Load(offsetof(Object, jit_text_len));
      Op(I32LtU);
      Op(I32Eqz);
      BranchTo(BrIf, 0);
      Get(kTemp0);
      Load(offsetof(Object, jit_text_data));
      arg(1, 'I');
      Int(1);
      Op(I32Shl);
      Op(I32Add);
      Memory(Load16U, 1, 0);
    } else if (kind == Intrinsic::StringHash) {
      Get(kTemp0);
      Load(offsetof(Object, text_hash));
      Tee(kTemp1);
      Begin(If, kI32);
      Get(kTemp1);
      Op(Else);
      Get(kTemp0);
      CallHelper(Function::StringHash);
      Close();
    } else if (kind == Intrinsic::StringEquals) {
      Begin(Block, kI32);
      Int(1);
      Get(kTemp0);
      arg(1, 'L');
      Tee(kTemp1);
      Op(I32Eq);
      BranchTo(BrIf, 0);
      Op(Drop);

      Int(0);
      Get(kTemp1);
      Op(I32Eqz);
      BranchTo(BrIf, 0);
      ObjectClass(kTemp1);
      Pointer(string_class_, Binding::StringClass);
      Op(I32Ne);
      BranchTo(BrIf, 0);
      Get(kTemp0);
      Load(offsetof(Object, jit_text_len));
      Get(kTemp1);
      Load(offsetof(Object, jit_text_len));
      Op(I32Ne);
      BranchTo(BrIf, 0);
      Op(Drop);

      Get(kTemp0);
      Get(kTemp1);
      CallHelper(Function::StringEquals);
      Close();
    } else {
      Get(kTemp0);
      Load(offsetof(Object, jit_text_len));
      if (kind == Intrinsic::StringIsEmpty) Op(I32Eqz);
    }
  }
  SetInvokeResult(pc, type);
  BranchTo(Br, 1);
  Close();
  EmitSlowInvoke(pc);
  Close();
}

bool Compiler::EmitDirectInvoke(uint32_t pc, const InvokeSite& site) {
  if (fast_) return false;
  const bool is_static = site.op == I::INVOKE_STATIC;
  const auto& receiver = site.cache.receivers.front();
  const Method* known = is_static ? site.cache.declaration : receiver.target;
  const auto eligible = [](const Method* method) {
    return method && method->code && !(method->flags & kFastExcluded) && !method->IsNative() && !method->IsAbstract();
  };
  const bool polymorphic = !is_static && site.cache.receivers[1].receiver;
  const auto* declaration = site.cache.declaration;
  const bool use_vtable = site.op == I::INVOKE_VIRTUAL && declaration &&
      declaration->virtual_slot != SIZE_MAX && !site.cache.owner->IsInterface();
  if (known && !eligible(known) && !polymorphic) return false;
  if (polymorphic && std::ranges::none_of(site.cache.receivers, [&](const auto& entry) {
        return eligible(entry.target);
      })) return false;

  const auto method_load = [&](auto member, bool byte = false) {
    Get(kCallee);
    const auto offset = MemberOffset(method_, member);
    if (byte) LoadByte(offset);
    else Load(offset);
  };
  const auto guard_nonzero = [&] { Op(I32Eqz); BranchTo(BrIf, 0); };
  const auto change_depth = [&](WasmOp op) {
    RuntimePointer(&runtime_.call_depth);
    RuntimePointer(&runtime_.call_depth);
    Load(0);
    Int(1);
    Op(op);
    Store(0);
  };

  Begin(Block);
  Begin(Block);
  Clear(kCalleeFrame);
  Clear(kTemp2);  // Nonzero only when a fast callee needs to resume in C++.
  Begin(Block);
  GuardCallDepth();
  if (is_static) {
    if (known) {
      uint32_t facts = 0;
      if (known->owner->init_state == InitState::Initialized) facts |= kStaticInitialized;
      if (known->jit_kind == kDexWasmManaged) facts |= kStaticManaged;
      Pointer(known, Binding::StaticCallee, pc, facts, known);
      Set(kCallee);
    } else {
      Pointer(&site.cache.declaration, Binding::InvokeDeclarationSlot, pc);
      Load(0);
      Tee(kCallee);
      guard_nonzero();
    }
    if (!known || known->owner->init_state != InitState::Initialized) {
      method_load(&Method::owner);
      Load(MemberOffset(*method_.owner, &Class::init_state));
      Int(static_cast<uint32_t>(InitState::Initialized));
      Op(I32Ne);
      BranchTo(BrIf, 0);
    }
  } else {
    Read(site.cache.operands[0], 'L');
    Tee(kTemp0);
    guard_nonzero();
    ObjectClass(kTemp0);
    if (use_vtable) {
      Set(kTemp0);
      GuardClassLayout(kTemp0, *site.cache.owner, Binding::VirtualOwner, pc, &site.cache);
      Get(kTemp0);
      Load(MemberOffset(*site.cache.owner, &Class::jit_virtual_methods));
      Load(declaration->virtual_slot * sizeof(Method*));
      Set(kCallee);
    } else if (polymorphic) {
      Set(kTemp0);
      Begin(Block);
      for (uint32_t i = 0; i < site.cache.receivers.size(); ++i) {
        const auto& entry = site.cache.receivers[i];
        Get(kTemp0);
        Pointer(&entry.receiver, Binding::InvokeReceiverSlot, pc, i);
        Load(0);
        Op(I32Eq);
        Begin(If);
        Pointer(&entry.target, Binding::InvokeTargetSlot, pc, i);
        Load(0);
        Set(kCallee);
        BranchTo(Br, 1);
        Close();
      }
      BranchTo(Br, 1);
      Close();
    } else {
      Pointer(&receiver.receiver, Binding::InvokeReceiverSlot, pc);
      Load(0);
      Op(I32Ne);
      BranchTo(BrIf, 0);
      Pointer(&receiver.target, Binding::InvokeTargetSlot, pc);
      Load(0);
      Set(kCallee);
    }
  }
  method_load(&Method::jit_slot);
  Tee(kCalleeSlot);
  guard_nonzero();
  method_load(&Method::jit_entry);
  Tee(kCalleeEntry);
  LoadByte(offsetof(DexWasmEntry, inline_eligible));
  guard_nonzero();

  method_load(&Method::jit_kind, true);
  Int(kDexWasmFast);
  Op(I32Eq);
  Begin(If, kI32);
  Clear(kCalleeFrame);
  RuntimePointer(&runtime_.jit_fast_slots_data);
  Load(0);
  Op(Else);
  RuntimePointer(&runtime_.jit_frame_top);
  Load(0);
  Set(kTemp0);
  RuntimePointer(&runtime_.jit_frame_end);
  Load(0);
  Get(kTemp0);
  Op(I32Sub);
  Get(kCalleeEntry);
  Load(offsetof(DexWasmEntry, frame_bytes));
  Tee(kTemp1);
  Op(I32LtU);
  Begin(If);
  RuntimePointer(&runtime_.jit_frame_requested);
  Get(kTemp1);
  Store(0);
  BranchTo(Br, 2);
  Close();
  RuntimePointer(&runtime_.jit_frame_top);
  Get(kTemp0);
  Get(kTemp1);
  Op(I32Add);
  Store(0);
  Get(kTemp0);
  Tee(kCalleeFrame);
  Int(sizeof(DexWasmFrame));
  Op(I32Add);
  Tee(kCalleeSlots);
  Int(0);
  Get(kTemp1);
  Int(sizeof(DexWasmFrame));
  Op(I32Sub);
  FillMemory();
  Get(kCalleeSlots);
  Close();
  Set(kCalleeSlots);

  if (site.cache.operands.size()) {
    Get(kCalleeSlots);
    Get(kCalleeEntry);
    Load(offsetof(DexWasmEntry, first_arg));
    Op(I32Add);
    Set(kArgumentOffset);
    uint32_t offset = 0;
    uint32_t pos = 0;
    const auto argument = [&](char type) {
      const auto reg = site.cache.operands[pos];
      Get(kArgumentOffset);
      Read(reg, type);
      if (IsWide(type)) {
        Tee(wide_temp_);
        Op(WrapI64);
        Store(offset + Value::BitsOffset());
        Get(kArgumentOffset);
        Get(wide_temp_);
        Long(32);
        Op(I64ShrU);
        Op(WrapI64);
        Store(offset + sizeof(Value) + Value::BitsOffset());
        offset += 2 * sizeof(Value);
        pos += 2;
      } else {
        Narrow(type);
        Store(offset + (IsReference(type) ? Value::ReferenceOffset() : Value::BitsOffset()));
        offset += sizeof(Value);
        ++pos;
      }
    };
    if (!is_static) argument('L');
    for (const char type : site.shorty.substr(1)) argument(type);
  }

  Get(kCalleeFrame);
  BranchTo(BrIf, 0);
  change_depth(I32Add);
  Int(0);
  Get(kCalleeSlots);
  Get(kBounded);
  Get(kCalleeSlot);
  CallCompiled();
  Set(kTemp2);
  change_depth(I32Sub);
  Get(kTemp2);
  Op(I32Eqz);
  BranchTo(BrIf, 1);
  Close();

  FlushLive(pc, is_static && known && known->jit_kind == kDexWasmManaged);
  Get(kCalleeFrame);
  Begin(If);
  SetFramePc(pc);
  Get(kCallee);
  Get(kCalleeSlot);
  Get(kCalleeFrame);
  Get(kBounded);
  RuntimePointer(&runtime_);
  CallHelper(Function::ManagedDispatch);
  HandleUnwind(pc);
  BranchTo(Br, 1);
  Close();

  Get(kTemp2);
  Begin(If, kI32);
  Get(kFrame);
  Int(pc);
  Get(kCallee);
  Get(kTemp2);
  CallHelper(Function::ResumeFast);
  Op(Else);
  CallAt(Function::Invoke, pc);
  Close();
  HandleUnwind(pc);
  if (HasMoveResult(pc)) LoadResult(kSlots, registers_);
  BranchTo(Br, 1);
  Close();

  CountDirect();
  if (HasMoveResult(pc)) {
    Get(kCalleeSlots);
    Get(kCalleeEntry);
    Load(offsetof(DexWasmEntry, frame_bytes));
    Op(I32Add);
    Int(sizeof(DexWasmFrame) + 2 * sizeof(Value));
    Op(I32Sub);
    Set(kTemp0);
    LoadResult(kTemp0, 0);
  }
  Close();
  return true;
}

void Compiler::CountDirect() {
  RuntimePointer(&runtime_.tier1.calls);
  RuntimePointer(&runtime_.tier1.calls);
  LoadWide(0);
  Long(1);
  Op(I64Add);
  StoreWide(0);
  const auto offset = offsetof(DexWasmEntry, direct_returns);
  Get(kCalleeEntry);
  Get(kCalleeEntry);
  Load(offset);
  Int(1);
  Op(I32Add);
  Tee(kTemp0);
  Store(offset);
  Get(kTemp0);
  Op(I32Eqz);
  Begin(If);
  Get(kCalleeEntry);
  CallHelper(Function::Rollover);
  Close();
}

bool Compiler::EmitInlinedInvoke(uint32_t pc, const InvokeSite& site) {
  const bool is_static = site.op == I::INVOKE_STATIC;
  const auto& receiver = site.cache.receivers.front();
  auto* target = is_static ? site.cache.declaration : receiver.target;
  if (fast_ || !target || target->jit_kind != kDexWasmFast || !target->jit_entry->inline_eligible ||
      target->shorty != site.shorty || (is_static && target->owner->init_state != InitState::Initialized)) return false;
  if (!is_static && site.cache.receivers[1].receiver) return false;
  const auto& code = target->code_cache->code;
  if (code.InsnsSizeInCodeUnits() > 12) return false;

  Compiler leaf(runtime_, *target);
  const auto first_arg = code.RegistersSize() - code.InsSize();
  uint32_t reg = first_arg;
  if (!is_static && !leaf.MarkLocal(reg++, 'L')) return false;
  for (const char type : site.shorty.substr(1)) {
    if (!leaf.MarkLocal(reg, type)) return false;
    reg += IsWide(type) ? 2 : 1;
  }

  const auto& widths = target->code_cache->instruction_widths;
  bool receiver_written = false;
  for (uint32_t at = 0; at < widths.size(); at += widths[at]) {
    if (!widths[at]) return false;
    const auto& insn = code.InstructionAt(at);
    const auto op = insn.Opcode();
    const bool last = at + widths[at] == widths.size();
    if (last != insn.IsReturn()) return false;
    switch (op) {
      case I::NOP:
      case I::MOVE ... I::MOVE_OBJECT_16:
      case I::RETURN_VOID ... I::RETURN_OBJECT:
      case I::CONST_4 ... I::CONST_WIDE_HIGH16:
      case I::CMPL_FLOAT ... I::CMP_LONG:
      case I::NEG_INT ... I::INT_TO_SHORT:
        break;
      case I::CONST_STRING ... I::CONST_CLASS:
        if (!leaf.ResolvedLiteral(at, op)) return false;
        break;
      case I::ADD_INT ... I::USHR_INT_LIT8: {
        const auto arith = DecodeArithmetic(insn);
        if (insn.IsThrow() || arith.op == Rem) return false;
        break;
      }
      case I::IGET ... I::SPUT_SHORT: {
        const auto field = leaf.ReadField(at, insn);
        if (!field || !field->resolved) return false;
        if (field->is_static) {
          if (field->resolved->owner->init_state != InitState::Initialized) return false;
          if (field->is_put && IsReference(field->type) && field->resolved->owner->dex) return false;
        } else if (is_static || receiver_written || insn.VRegB_22c() != first_arg ||
                   !runtime_.linker.IsAssignable(*field->resolved->owner, *receiver.receiver)) {
          return false;
        }
        break;
      }
      default: return false;
    }
    const size_t before = leaf.accesses_.size();
    if (!leaf.Inspect(at, insn)) return false;
    for (auto access : std::span(leaf.accesses_).subspan(before)) {
      receiver_written |= access.defines && access.reg == first_arg;
    }
  }

  uint32_t next = local_end_;
  for (uint32_t slot = 0; slot < leaf.registers_; ++slot) {
    if (leaf.uses_bits_[slot]) leaf.locals_[slot].bits = next++;
    if (leaf.uses_ref_[slot]) leaf.locals_[slot].ref = next++;
  }
  inline_locals_ = std::max(inline_locals_, next - local_end_);

  Begin(Block);
  Begin(Block);
  GuardCallDepth();
  if (!is_static) {
    Read(site.cache.operands[0], 'L');
    Tee(kTemp0);
    Op(I32Eqz);
    BranchTo(BrIf, 0);
    ObjectClass(kTemp0);
    Pointer(receiver.receiver, Binding::InlineReceiver, pc, 0, receiver.receiver);
    Op(I32Ne);
    BranchTo(BrIf, 0);
  }
  GuardInlineCheckpoint();
  for (uint32_t slot = 0; slot < first_arg; ++slot) {
    Clear(leaf.locals_[slot].bits);
    Clear(leaf.locals_[slot].ref);
  }
  uint32_t pos = 0;
  reg = first_arg;
  const auto argument = [&](char type) {
    Read(site.cache.operands[pos], type);
    std::swap(locals_, leaf.locals_);
    Write(reg, type);
    std::swap(locals_, leaf.locals_);
    pos += IsWide(type) ? 2 : 1;
    reg += IsWide(type) ? 2 : 1;
  };
  if (!is_static) argument('L');
  for (const char type : site.shorty.substr(1)) argument(type);

  std::swap(locals_, leaf.locals_);
  std::swap(uses_bits_, leaf.uses_bits_);
  for (uint32_t at = 0; at < widths.size(); at += widths[at]) {
    const auto& insn = code.InstructionAt(at);
    const auto op = insn.Opcode();
    if (insn.IsReturn()) {
      if (op != I::RETURN_VOID && HasMoveResult(pc)) {
        const auto type = site.shorty.front();
        Read(insn.VRegA_11x(), type);
        Narrow(type);
        SetInvokeResult(pc, type);
      }
    } else if (op >= I::CONST_STRING && op <= I::CONST_CLASS) {
      const void* type = op == I::CONST_CLASS ? leaf.cache_.members[leaf.cache_.site_indices[at]].resolved : nullptr;
      Pointer(leaf.ResolvedLiteral(at, op), Binding::InlineLiteral, pc, at, type);
      Write(insn.VRegA(), 'L');
    } else if (op >= I::IGET && op <= I::SPUT_SHORT) {
      const auto field = *leaf.ReadField(at, insn);
      uint32_t offset = 0;
      if (field.is_static) {
        Pointer(&field.resolved->value, Binding::InlineStaticField, pc, at, field.resolved);
      } else {
        Require(Binding::InlineInstanceField, pc, at, field.resolved);
        Read(first_arg, 'L');
        if (field.is_put && IsReference(field.type)) {
          Tee(kTemp0);
          EmitWriteBarrier(kTemp0, {field.reg, field.type});
        }
        Load(offsetof(Object, jit_fields_data));
        offset = field.resolved->slot * sizeof(Value);
      }
      Set(kTemp0);
      if (field.is_put) {
        WriteMemory(kTemp0, offset, {field.reg, field.type});
      } else {
        ReadMemory(kTemp0, offset, field.type);
        Write(field.reg, field.type);
      }
    } else if (op != I::NOP) {
      EmitInstruction(at, insn);
    }
  }
  std::swap(uses_bits_, leaf.uses_bits_);
  std::swap(locals_, leaf.locals_);

  Pointer(target->jit_entry, Binding::InlineCallee, pc, 0, target);
  Set(kCalleeEntry);
  CountDirect();
  BranchTo(Br, 1);
  Close();
  EmitSlowInvoke(pc);
  Close();
  return true;
}

void Compiler::EmitInvoke(uint32_t pc, const InvokeSite& site) {
  if (site.intrinsic != Intrinsic::None) {
    Require(Binding::Intrinsic, pc, static_cast<uint32_t>(site.intrinsic));
    EmitIntrinsic(pc, site);
  } else if (!EmitInlinedInvoke(pc, site) && !EmitDirectInvoke(pc, site)) EmitSlowInvoke(pc);
}

void Compiler::EmitInstruction(uint32_t pc, const I& insn) {
  const auto op = insn.Opcode();
  switch (op) {
    case I::NOP: {
      const auto next = pc + 1;
      if (next == size_ || !cache_.instruction_widths[next]) SideExit(pc);
      break;
    }
    case I::MOVE ... I::MOVE_OBJECT_16: {
      const char type = op < I::MOVE_WIDE ? 'I' : op < I::MOVE_OBJECT ? 'J' : 'L';
      Read(insn.VRegB(), type);
      Write(insn.VRegA(), type);
      break;
    }
    case I::MOVE_RESULT ... I::MOVE_RESULT_OBJECT: {
      const char type = op == I::MOVE_RESULT ? 'I' : op == I::MOVE_RESULT_WIDE ? 'J' : 'L';
      if (IsReference(type)) Get(kResultRef);
      else {
        Get(result_bits_);
        if (!IsWide(type)) Op(WrapI64);
      }
      Write(insn.VRegA_11x(), type);
      Long(0);
      Set(result_bits_);
      Clear(kResultRef);
      break;
    }
    case I::MOVE_EXCEPTION:
      Get(kCaught);
      Write(insn.VRegA_11x(), 'L');
      Clear(kCaught);
      break;
    case I::RETURN_VOID: EmitReturn({}); break;
    case I::RETURN: EmitReturn(Operand{insn.VRegA_11x(), method_.shorty.front()}); break;
    case I::RETURN_WIDE: EmitReturn(Operand{insn.VRegA_11x(), 'J'}); break;
    case I::RETURN_OBJECT: EmitReturn(Operand{insn.VRegA_11x(), 'L'}); break;
    case I::CONST_4 ... I::CONST_WIDE_HIGH16: {
      const auto constant = DecodeConstant(insn);
      if (constant.wide) {
        Long(constant.bits);
        Write(constant.reg, 'J');
      } else if (constant.bits || uses_bits_[constant.reg]) {
        Int(constant.bits);
        Write(constant.reg, 'I');
      } else {
        Clear(locals_[constant.reg].ref);
      }
      break;
    }
    case I::ARRAY_LENGTH: EmitArrayLength(pc, insn); break;
    case I::CONST_STRING ... I::INSTANCE_OF:
    case I::NEW_INSTANCE ... I::THROW:
      EmitObjectOperation(pc, insn);
      if (op == I::THROW) Op(Unreachable);
      break;
    case I::GOTO ... I::GOTO_32: Jump(pc, pc + ReadOffset(insn)); break;
    case I::PACKED_SWITCH: case I::SPARSE_SWITCH: EmitSwitch(pc, insn); break;
    case I::CMPL_FLOAT ... I::CMP_LONG: EmitCompare(insn); break;
    case I::IF_EQ ... I::IF_LEZ: EmitConditional(pc, insn); break;
    case I::AGET ... I::APUT_SHORT: EmitArray(pc, insn); break;
    case I::IGET ... I::SPUT_SHORT: EmitField(pc, *ReadField(pc, insn), insn); break;
    case I::INVOKE_VIRTUAL ... I::INVOKE_INTERFACE:
    case I::INVOKE_VIRTUAL_RANGE ... I::INVOKE_INTERFACE_RANGE:
      EmitInvoke(pc, *ReadInvoke(pc, insn));
      break;
    case I::NEG_INT ... I::INT_TO_SHORT: EmitUnary(insn); break;
    case I::ADD_INT ... I::USHR_INT_LIT8: EmitArithmetic(pc, insn); break;
    default: std::unreachable();
  }
}

// These fingerprints describe the linked metadata baked into a specialization.
// The primary cache key uses the DEX content signature and method index. Only
// specialization sites present in the saved body need to be checked on reuse.
uint64_t MixIdentity(uint64_t hash, uint64_t value) {
  return (hash ^ value) * 0x100000001b3ULL;
}

uint64_t TextIdentity(uint64_t hash, std::string_view text) {
  for (unsigned char byte : text) hash = MixIdentity(hash, byte);
  return MixIdentity(hash, text.size());
}

uint64_t ClassIdentity(const Class* type) {
  if (!type) return 0;
  uint64_t hash = 0xcbf29ce484222325ULL;
  if (type->dex) {
    const auto& header = type->dex->GetHeader();
    for (size_t i = 0; i < header.signature_.size(); i += 4) {
      uint32_t word;
      std::memcpy(&word, header.signature_.data() + i, sizeof(word));
      hash = MixIdentity(hash, word);
    }
    hash = MixIdentity(hash, header.checksum_);
    hash = MixIdentity(hash, type->definition);
  } else {
    hash = TextIdentity(hash, type->descriptor);
  }
  hash = MixIdentity(hash, type->flags);
  hash = MixIdentity(hash, type->jit_super_depth);
  return MixIdentity(hash, type->instance_slots);
}

uint64_t FieldIdentity(const Field& field) {
  auto hash = TextIdentity(ClassIdentity(field.owner), field.name);
  hash = TextIdentity(hash, field.type);
  return MixIdentity(hash, field.slot);
}

uint64_t MethodIdentity(const Method& method) {
  auto hash = ClassIdentity(method.owner);
  if (!method.code || !method.owner->dex) {
    hash = TextIdentity(hash, method.name);
    hash = TextIdentity(hash, method.signature);
  }
  hash = MixIdentity(hash, method.index);
  hash = MixIdentity(hash, method.flags);
  return MixIdentity(hash, method.virtual_slot);
}

uint64_t VirtualIdentity(const InvokeCache& site) {
  return MixIdentity(ClassIdentity(site.owner), MethodIdentity(*site.declaration));
}

uint64_t CaptureIdentity(const DexWasmCapture& capture) {
  if (!capture.target) return 0;
  switch (capture.kind) {
    case Binding::StaticField: case Binding::FieldOwner:
    case Binding::InlineStaticField: case Binding::InlineInstanceField:
      return FieldIdentity(*static_cast<const Field*>(capture.target));
    case Binding::StaticCallee: case Binding::InlineCallee:
      return MethodIdentity(*static_cast<const Method*>(capture.target));
    case Binding::VirtualOwner:
      return VirtualIdentity(*static_cast<const InvokeCache*>(capture.target));
    default:
      return ClassIdentity(static_cast<const Class*>(capture.target));
  }
}

const I* BindingInstruction(const MethodCodeCache& cache, uint32_t pc) {
  return pc < cache.site_indices.size() && cache.site_indices[pc] != UINT32_MAX
      ? &cache.code.InstructionAt(pc) : nullptr;
}

uint32_t BindDexWasmMember(Runtime& runtime, const Method& method, const DexWasmBinding& binding, uint32_t pc,
                           const Class* receiver = nullptr) {
  const auto& cache = *method.code_cache;
  const auto* insn = BindingInstruction(cache, pc);
  if (!insn || cache.site_indices[pc] >= cache.members.size()) return 0;
  const auto op = insn->Opcode();
  auto* resolved = cache.members[cache.site_indices[pc]].resolved;
  switch (binding.kind) {
    case Binding::Literal: case Binding::InlineLiteral:
      if (op == I::CONST_CLASS) {
        const auto* type = static_cast<const Class*>(resolved);
        return type && ClassIdentity(type) == binding.identity ? Address(type->mirror) : 0;
      }
      return op == I::CONST_STRING || op == I::CONST_STRING_JUMBO ? Address(resolved) : 0;
    case Binding::Type:
      return (op == I::CHECK_CAST || op == I::INSTANCE_OF) && resolved &&
          ClassIdentity(static_cast<const Class*>(resolved)) == binding.identity ? Address(resolved) : 0;
    case Binding::NewInstance:
      if (op == I::NEW_INSTANCE) {
        const auto* type = NewInstanceType(runtime, method, *insn, resolved);
        if (CanInlineAllocation(type, runtime.linker.FindLinkedClass("Ljava/lang/String;")) &&
            ClassIdentity(type) == binding.identity) return Address(type);
      }
      return 0;
    default:
      if (!(op >= I::IGET && op <= I::SPUT_SHORT) || !resolved) return 0;
      const auto& field = *static_cast<const Field*>(resolved);
      if (FieldIdentity(field) != binding.identity) return 0;
      if (binding.kind == Binding::StaticField || binding.kind == Binding::InlineStaticField)
        return field.is_static && field.owner->init_state == InitState::Initialized ? Address(&field.value) : 0;
      if (field.is_static) return 0;
      if (binding.kind == Binding::InlineInstanceField)
        return receiver && runtime.linker.IsAssignable(*field.owner, *receiver);
      return Address(field.owner);
  }
}

uint32_t BindDexWasmAddress(Runtime& runtime, const Method& method, const DexWasmBinding& binding) {
  const auto& cache = *method.code_cache;
  const auto pc = binding.pc;
  switch (binding.kind) {
    case Binding::DexData:
      return pc < uint64_t{cache.code.InsnsSizeInCodeUnits()} * 2 ? Address(cache.code.Insns()) + pc : 0;
    case Binding::ObjectClass:
      return Address(runtime.linker.FindLinkedClass("Ljava/lang/Object;"));
    case Binding::StringClass:
      return Address(runtime.linker.FindLinkedClass("Ljava/lang/String;"));
    case Binding::Literal: case Binding::Type: case Binding::NewInstance: case Binding::StaticField:
    case Binding::FieldOwner:
      return BindDexWasmMember(runtime, method, binding, pc);
    default:
      break;
  }
  const auto* insn = BindingInstruction(cache, pc);
  if (!insn || cache.site_indices[pc] >= cache.invokes.size()) return 0;
  const auto op = insn->Opcode();
  if (!((op >= I::INVOKE_VIRTUAL && op <= I::INVOKE_INTERFACE) ||
        (op >= I::INVOKE_VIRTUAL_RANGE && op <= I::INVOKE_INTERFACE_RANGE))) return 0;
  const auto& site = cache.invokes[cache.site_indices[pc]];
  const bool is_static = op == I::INVOKE_STATIC || op == I::INVOKE_STATIC_RANGE;
  const auto& receiver = site.receivers.front();
  const auto* target = is_static ? site.declaration : receiver.target;
  switch (binding.kind) {
    case Binding::InvokeDeclarationSlot:
      return Address(&site.declaration);
    case Binding::InvokeReceiverSlot:
      return binding.argument < site.receivers.size() ? Address(&site.receivers[binding.argument].receiver) : 0;
    case Binding::InvokeTargetSlot:
      return binding.argument < site.receivers.size() ? Address(&site.receivers[binding.argument].target) : 0;
    case Binding::StaticCallee:
      if (!is_static || !target || MethodIdentity(*target) != binding.identity ||
          ((binding.argument & kStaticInitialized) && target->owner->init_state != InitState::Initialized) ||
          ((binding.argument & kStaticManaged) && target->jit_kind != kDexWasmManaged)) return 0;
      return Address(target);
    case Binding::VirtualOwner:
      return site.owner && site.declaration && VirtualIdentity(site) == binding.identity ? Address(site.owner) : 0;
    case Binding::Intrinsic:
      if (const auto described = DescribeInvoke(method, runtime.linker.FindLinkedClass("Ljava/lang/String;"), pc, *insn))
        return static_cast<uint32_t>(described->intrinsic) == binding.argument;
      return 0;
    case Binding::InlineReceiver:
      return ClassIdentity(receiver.receiver) == binding.identity ? Address(receiver.receiver) : 0;
    case Binding::InlineCallee:
      if (!target || target->jit_kind != kDexWasmFast || !target->jit_entry->inline_eligible ||
          (is_static && target->owner->init_state != InitState::Initialized) ||
          MethodIdentity(*target) != binding.identity) return 0;
      return Address(target->jit_entry);
    case Binding::InlineLiteral: case Binding::InlineStaticField: case Binding::InlineInstanceField:
      return target && target->code_cache ? BindDexWasmMember(runtime, *target, binding, binding.argument, receiver.receiver)
                                          : 0;
    default:
      return 0;
  }
}

std::optional<DexWasmCacheRecord> HydrateDexWasm(Runtime& runtime, Method& method, size_t& used) try {
  const auto& dex = method.owner->dex->GetHeader();
  auto& scratch = runtime.jit_cache_scratch;
  const auto read = [&] {
    const auto remaining = std::span(scratch).subspan(used);
    return ReadDexWasmCache(&runtime, dex.signature_.data(), dex.checksum_, dex.file_size_, method.index,
                            remaining.data(), remaining.size());
  };
  const auto size = read();
  if (!size || size > scratch.max_size() - used) return {};
  if (size > scratch.size() - used) {
    const auto extra = std::min(scratch.size() / 2, scratch.max_size() - scratch.size());
    scratch.resize(std::max(used + size, scratch.size() + extra));
    if (read() != size) return {};
  }
  const auto& code = method.code_cache->code;
  const auto bytes = std::span(scratch).subspan(used, size);
  auto record = DecodeDexWasmCacheRecord(bytes, code.InsnsSizeInCodeUnits(), code.RegistersSize());
  if (!record) return {};
  const auto body = bytes.last(record->body.size());
  if (!BindDexWasmRuntimeAddresses(body, record->runtime_bindings, Address(&runtime), sizeof(Runtime))) return {};
  uint32_t next_offset = 1;
  while (!record->bindings.empty()) {
    const auto binding = ReadDexWasmBinding(record->bindings, record->body, next_offset);
    if (!binding) return {};
    const auto address = BindDexWasmAddress(runtime, method, *binding);
    if (!address) return {};
    if (binding->offset != kDexWasmNoPatch) WriteDexWasmAddress(body.data() + binding->offset, address);
  }
  used += size;
  return record;
} catch (const std::bad_alloc&) {
  return {};
}

struct PendingFunction {
  Method* method;
  DexWasmFunction code;
  std::unique_ptr<DexWasmEntry> entry;
  size_t restored_offset;
  size_t restored_size;

  bool Restored() const { return restored_size != 0; }
  std::span<const uint8_t> Body(std::span<const uint8_t> scratch) const {
    return Restored() ? scratch.subspan(restored_offset, restored_size) : std::span(code.body);
  }
};

Bytes ModulePrefix(bool shared_memory) {
  Bytes module{{0, 'a', 's', 'm', 1, 0, 0, 0}};
  Bytes types;
  types.U32(9);
  Signature(types, {kI32, kI32, kI32}, kI32);
  Signature(types, {kI32, kI32}, kI32);
  Signature(types, {kI32, kI32, kI32, kI32}, kI32);
  types.data.insert(types.data.end(), {0x60, 1, kI32, 0});
  Signature(types, {kF32, kF32}, kF32);
  Signature(types, {kF64, kF64}, kF64);
  Signature(types, {kI32, kI32, kI32, kI32, kI32}, kI32);
  Signature(types, {kI32}, kI32);
  types.data.insert(types.data.end(), {0x60, 2, kI32, kI32, 0});
  module.Section(1, types);

  Bytes imports;
  imports.U32(kImportNames.size() + 2);
  for (size_t i = 0; i < kImportNames.size(); ++i) {
    imports.Name("env");
    imports.Name(kImportNames[i]);
    imports.Byte(0);
    imports.U32(kImportTypes[i]);
  }
  MemoryImport(imports, shared_memory);
  TableImport(imports);
  module.Section(2, imports);

  return module;
}

uint32_t U32Length(uint32_t value) {
  return (std::bit_width(value | 1) + 6) / 7;
}

void MakeModule(Bytes& module, std::span<const PendingFunction> functions, std::span<const uint8_t> scratch,
                uint32_t first_slot, bool shared_memory) {
  static const Bytes prefixes[]{ModulePrefix(false), ModulePrefix(true)};
  const auto& prefix = prefixes[shared_memory];
  Bytes declarations, elements;
  declarations.U32(functions.size());
  elements.U32(1);
  elements.U32(0);  // Active funcref segment in the imported table.
  elements.Byte(ConstI32);
  elements.Signed(std::bit_cast<int32_t>(first_slot));
  elements.Byte(End);
  elements.U32(functions.size());
  uint32_t code_size = U32Length(functions.size());
  for (uint32_t i = 0; i < functions.size(); ++i) {
    declarations.U32(EntryType);
    elements.U32(kImportNames.size() + i);
    const uint32_t body_size = functions[i].Body(scratch).size();
    code_size += U32Length(body_size) + body_size;
  }
  module.data.clear();
  module.data.reserve(prefix.data.size() + declarations.data.size() + elements.data.size() + code_size +
                      3 + U32Length(declarations.data.size()) + U32Length(elements.data.size()) + U32Length(code_size));
  module.Append(prefix);
  module.Section(3, declarations);
  module.Section(9, elements);
  module.Byte(10);
  module.U32(code_size);
  module.U32(functions.size());
  for (const auto& function : functions) {
    const auto body = function.Body(scratch);
    module.U32(body.size());
    module.data.append_range(body);
  }
}

void Compiler::EmitBlock(uint32_t block) {
  std::ranges::fill(dirty_, 0);
  if (block || !cfg_[block].predecessors.empty()) {
    for (const uint32_t lane : cfg_[block].live_in)
      dirty_[lane / 2] |= written_[lane / 2] & (1 << (lane % 2));
  }
  for (uint32_t pc = blocks_[block]; pc < BlockEnd(block); ++pc) {
    if (!cache_.instruction_widths[pc]) continue;
    instruction_nesting_ = nested_;
    definitions_in_slots_ = false;
    EmitInstruction(pc, code_.InstructionAt(pc));
    MarkDirty(pc);
  }
}

void Compiler::EmitRegion(uint32_t begin, uint32_t end, bool root) {
  const bool dispatch = root && !dispatch_targets_.empty();
  if (dispatch) {
    Begin(Loop);
    dispatch_label_ = nested_;
  }

  const auto loop_end = [&](uint32_t block) { return root || block != begin ? loop_ends_[block] : 0; };
  std::vector<uint32_t> entries;
  for (uint32_t block = begin; block < end;) {
    entries.push_back(block);
    const auto loop = loop_end(block);
    block = loop ? loop : block + 1;
  }
  for (auto it = entries.rbegin(); it != entries.rend(); ++it) {
    if (*it == begin && !dispatch) break;
    Begin(Block);
    forward_labels_[*it] = nested_;
  }
  if (dispatch) {
    Get(kBlock);
    Op(BrTable);
    body_.U32(dispatch_targets_.size());
    for (const auto block : dispatch_targets_) body_.U32(nested_ - forward_labels_[block]);
    body_.U32(0);  // Only statically validated targets reach the dispatcher.
  }

  for (const auto block : entries) {
    if (dispatch || block != begin) Close();
    if (const auto loop = loop_end(block)) {
      Begin(Loop);
      loop_labels_[block] = nested_;
      EmitRegion(block, loop, /*root=*/false);
      loop_labels_[block] = 0;
      Close();
    } else {
      EmitBlock(block);
    }
  }
  if (dispatch) Close();
}

std::optional<DexWasmFunction> Compiler::Compile() {
  if (!Analyze()) return {};
  body_.data.reserve(size_ * 8);
  uint32_t reg = registers_ - code_.InsSize();
  if (!method_.IsStatic()) LoadRegister(reg++, 'L');
  for (const char type : std::string_view(method_.shorty).substr(1)) {
    LoadRegister(reg, type);
    reg += IsWide(type) ? 2 : 1;
  }
  EmitCheckpoint(0, true);

  written_.resize(registers_ + 2);
  for (const auto access : accesses_) if (access.defines) written_[access.reg] |= access.lanes;
  for (uint32_t pc = 0; pc < size_; ++pc) {
    if (cache_.instruction_widths[pc] && code_.InstructionAt(pc).Opcode() == I::AGET_WIDE)
      written_[code_.InstructionAt(pc).VRegA_23x() + 1] |= kBoth;
  }
  EmitRegion(0, blocks_.size(), /*root=*/true);
  Op(Unreachable);
  Op(End);

  Bytes locals;
  locals.U32(2 + (first_double_ != local_end_) + (inline_locals_ != 0));
  locals.U32(result_bits_ - kParameterCount);
  locals.Byte(kI32);
  locals.U32(first_double_ - result_bits_);
  locals.Byte(kI64);
  if (first_double_ != local_end_) {
    locals.U32(local_end_ - first_double_);
    locals.Byte(kF64);
  }
  if (inline_locals_) {
    locals.U32(inline_locals_);
    locals.Byte(kI32);
  }
  body_.data.insert(body_.data.begin(), locals.data.begin(), locals.data.end());
  for (auto& capture : captures_) {
    if (capture.offset != kDexWasmNoPatch) capture.offset += locals.data.size();
  }

  DexWasmRootMap roots;
  roots.points.reserve(std::ranges::count(emitted_spills_, true));
  for (uint32_t pc = 0; pc < size_; ++pc) {
    if (!emitted_spills_[pc]) continue;
    roots.points.push_back({pc, static_cast<uint32_t>(roots.references.size())});
    const auto spill = spill_at_[pc];
    for (uint32_t i = live_offsets_[spill]; i < live_offsets_[spill + 1]; ++i) {
      const auto lane = live_lanes_[i];
      if (lane % 2) roots.references.push_back(lane / 2);
    }
  }
  return DexWasmFunction{std::move(body_.data), std::move(handlers_), std::move(roots),
                         fast_ ? kDexWasmFast : kDexWasmManaged, has_monitors_, std::move(captures_)};
}

void InitializeFastArguments(Value* slots, const Method& method, Object* receiver, std::span<const Value> args) {
  const auto& code = method.code_cache->code;
  size_t reg = code.RegistersSize() - code.InsSize();
  if (!method.IsStatic()) slots[reg++] = Value::Ref(receiver);
  for (size_t i = 0; i < args.size(); ++i) {
    const auto type = method.shorty[i + 1];
    if (IsWide(type)) {
      slots[reg++] = Value::Bits(static_cast<uint32_t>(args[i].bits()));
      slots[reg++] = Value::Bits(args[i].bits() >> 32);
    } else {
      slots[reg++] = Normalize(args[i], type);
    }
  }
}

}  // namespace

std::optional<DexWasmFunction> CompileDexWasm(Runtime& runtime, Method& method) {
  return Compiler(runtime, method).Compile();
}

void DexWasmFrame::ClearDeadReferences(std::span<Value> saved) const {
  if (flags & kInterpreting) return;
  auto live = LiveReferences();
  for (uint32_t reg = 0; reg < saved.size(); ++reg) {
    if (!live.empty() && live.front() == reg) {
      live = live.subspan(1);
    } else if (saved[reg].ref()) {
      saved[reg] = Value::Bits(saved[reg].bits());
    }
  }
}

bool Runtime::ShouldPromoteDex(const Method& method, uint64_t invocations) const {
  if (method.jit_attempted || !method.code || tier1.compile_ms >= jit_compile_limit_ms) return false;
  const uint64_t hotness = options.hotness_threshold ? options.hotness_threshold : 64;
  const uint64_t credit = method.name == "<clinit>" ? 0 : method.jit_loop_credit;
  if (invocations + credit < hotness) return false;
  const auto units = method.code_cache ? method.code_cache->code.InsnsSizeInCodeUnits()
      : art::CodeItemInstructionAccessor(*method.owner->dex, method.code).InsnsSizeInCodeUnits();
  const auto size_cost = units > 384 ? (units - 384) / 32 : 0;
  return invocations + credit - hotness >= size_cost;
}

void Vm::SetDexWasmCompileBudget(std::optional<std::chrono::microseconds> budget) {
  if (!budget) runtime_->FlushDexWasm();
  runtime_->jit_compile_limit_ms = budget ? runtime_->tier1.compile_ms +
      std::chrono::duration<double, std::milli>(*budget).count() : std::numeric_limits<double>::infinity();
}

constexpr size_t kDexWasmBatchSize = 24;

void Runtime::PromoteDexWasm(Method& method, bool immediate) {
  if (!method.jit_attempted && method.code) {
    method.jit_attempted = true;
    try {
      auto& cache = GetCodeCache(method);  // Report verification errors at this method's entry.
      jit_pending.push_back(&method);
      method.jit_pending = true;
      const uint64_t delay = options.hotness_threshold ? std::max<uint64_t>(1, options.hotness_threshold / 2) : 128;
      cache.jit_pending_until = method.stats.invocations + delay;
    } catch (const std::bad_alloc&) {
      return;
    }
  }
  if (immediate && method.jit_pending) {
    const auto it = std::ranges::find(jit_pending, &method);
    std::rotate(jit_pending.begin(), it, it + 1);
  }
  if (!DeferDexWasmFlush() && ((immediate && method.jit_pending) || jit_pending.size() >= kDexWasmBatchSize))
    FlushDexWasm();
}

void Runtime::GrowDexWasmFrames() {
  const auto* base = jit_frame_storage.get();
  if (jit_frame_top != base || !jit_frame_requested) return;
  const size_t capacity = base ? jit_frame_end - base : 0;
  constexpr size_t kInitialFrameStorage = 64 * 1024;
  const auto size = std::max({kInitialFrameStorage, capacity * 2, jit_frame_requested});
  try {
    auto storage = std::make_unique_for_overwrite<std::byte[]>(size);
    jit_frame_storage = std::move(storage);
    jit_frame_top = jit_frame_storage.get();
    jit_frame_end = jit_frame_top + size;
  } catch (const std::bad_alloc&) {
    // Calls use the ordinary VM stack if the inline arena cannot grow.
  }
  jit_frame_requested = 0;
}

void Runtime::FlushDexWasm() {
  if (!UsesDexWasmJit() || DeferDexWasmFlush()) return;
  if (jit_frame_requested) GrowDexWasmFrames();
  if (jit_pending.empty() || tier1.compile_ms >= jit_compile_limit_ms) return;
  const auto start = std::chrono::steady_clock::now();
  const auto elapsed = [&] {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
  };
  size_t processed = 0;
  try {
    if (!jit_dispatch_slot) {
      const std::array<uintptr_t, static_cast<size_t>(Function::ManagedDispatch)> helpers{
          reinterpret_cast<uintptr_t>(&wa_art_jit_operation), reinterpret_cast<uintptr_t>(&wa_art_jit_invoke_site),
          reinterpret_cast<uintptr_t>(&wa_art_jit_divide_by_zero), reinterpret_cast<uintptr_t>(&wa_art_jit_checkpoint),
          reinterpret_cast<uintptr_t>(&wa_art_jit_catch), reinterpret_cast<uintptr_t>(&wa_art_jit_resume_fast),
          reinterpret_cast<uintptr_t>(&wa_art_jit_finish_managed), reinterpret_cast<uintptr_t>(&wa_art_jit_rollover),
          reinterpret_cast<uintptr_t>(&FloatRemainder), reinterpret_cast<uintptr_t>(&DoubleRemainder),
          reinterpret_cast<uintptr_t>(&wa_art_jit_try_allocate), reinterpret_cast<uintptr_t>(&wa_art_jit_string_hash),
          reinterpret_cast<uintptr_t>(&wa_art_jit_string_equals),
          reinterpret_cast<uintptr_t>(&wa_art_jit_write_barrier)};
      const auto bridge = MakeDispatchModule(*this, SharedDexMemory());
      jit_dispatch_slot = CreateDexWasmTable(this, helpers.data(), bridge.data.data(), bridge.data.size());
    }
    if (jit_dispatch_slot) {
      std::vector<PendingFunction> functions;
      const size_t batch = std::min(jit_pending.size(), kDexWasmBatchSize);
      functions.reserve(batch);
      const auto persistence = static_cast<CacheMode>(DexWasmCacheMode());
      const bool record = persistence != CacheMode::Disabled;
      size_t scratch_used = 0;
      while (processed < batch) {
        if (DeferDexWasmFlush()) break;
        if (processed && std::isfinite(jit_compile_limit_ms) &&
            tier1.compile_ms + elapsed() >= jit_compile_limit_ms) break;
        auto* method = jit_pending[processed++];
        method->jit_pending = false;
        ++tier1.attempts;
        auto& cache = *method->code_cache;
        if (!cache.sites_prepared) cache.PrepareSites();
        auto restored = persistence == CacheMode::Restore ? HydrateDexWasm(*this, *method, scratch_used) : std::nullopt;
        const auto restored_size = restored ? restored->body.size() : 0;
        auto code = restored ? std::optional{DexWasmFunction{{}, std::move(restored->handlers),
            std::move(restored->roots), restored->kind, restored->has_monitors, {}}}
            : Compiler(*this, *method, record).Compile();
        if (record && !restored) ++tier1.cache_misses;
        if (code) {
          const auto registers = cache.code.RegistersSize();
          const size_t slots = registers + 2;
          if (code->kind == kDexWasmFast && jit_fast_slots.size() < slots) {
            jit_fast_slots.resize(slots);
            jit_fast_slots_data = jit_fast_slots.data();
          }
          auto entry = std::make_unique<DexWasmEntry>();
          entry->registers = registers;
          entry->frame_bytes = sizeof(DexWasmFrame) + slots * sizeof(Value);
          entry->first_arg = (registers - cache.code.InsSize()) * sizeof(Value);
          entry->inline_eligible = !cache.normalizes_text && !code->has_monitors &&
              !(method->flags & kFastExcluded) && !method->IsNative() && !method->IsAbstract() &&
              (method->IsStatic() || method->name != "execute" || method->signature != "(Ljava/lang/Runnable;)V");
          entry->handlers = std::move(code->handlers);
          entry->roots = std::move(code->roots);
          functions.push_back({method, std::move(*code), std::move(entry), scratch_used - restored_size, restored_size});
        }
      }
      if (!functions.empty()) {
        if (!jit_frame_storage) {
          jit_frame_requested = 1;
          GrowDexWasmFrames();
        }
        const bool shared_memory = SharedDexMemory();
        const auto scratch = std::span(jit_cache_scratch).first(scratch_used);
        Bytes module{std::move(jit_install_bytes)};
        const auto install = [&](std::span<PendingFunction> entries) {
          MakeModule(module, entries, scratch, jit_next_slot, shared_memory);
          if (!InstallDexWasm(this, jit_next_slot, entries.size(), module.data.data(), module.data.size())) return false;
          ++tier1.modules;
          tier1.compiled_bytes += module.data.size();
          for (auto& function : entries) {
            auto& method = *function.method;
            auto& code = function.code;
            method.jit_entry = function.entry.get();
            method.code_cache->jit_entry = std::move(function.entry);
            method.jit_kind = code.kind;
            method.stats.compiled_bytes = function.Body(scratch).size();
            method.jit_slot = jit_next_slot++;
            if (function.Restored()) ++tier1.cache_hits;
            else ++tier1.compilations;
          }
          if (record) {
            for (auto& function : entries) {
              if (function.Restored()) continue;
              auto& code = function.code;
              jit_cache_pending.push_back({function.method, code.has_monitors, std::move(code.body),
                                          std::move(code.captures)});
            }
          }
          return true;
        };
        if (!install(functions) && std::ranges::any_of(functions, &PendingFunction::Restored)) {
          // A fresh method can invalidate a mixed module. Install the fresh
          // and restored bodies separately before discarding a cache record.
          const auto fresh = std::ranges::partition(functions, &PendingFunction::Restored);
          const auto restored = std::span(functions.begin(), fresh.begin());
          const auto discard_rejected = [&](auto&& self, std::span<PendingFunction> rejected) -> void {
            if (rejected.size() == 1) {
              auto& method = *rejected.front().method;
              method.jit_attempted = false;
              const auto& dex = method.owner->dex->GetHeader();
              DiscardDexWasmCache(this, dex.signature_.data(), dex.checksum_, dex.file_size_, method.index);
              return;
            }
            const auto halves = {rejected.first(rejected.size() / 2), rejected.subspan(rejected.size() / 2)};
            for (const auto half : halves) if (!install(half)) self(self, half);
          };
          if (!fresh.empty()) install(fresh);
          if (fresh.empty() || !install(restored)) discard_rejected(discard_rejected, restored);
        }
        jit_install_bytes = std::move(module.data);
      }
    }
  } catch (const std::bad_alloc&) {
    // A failed optional compilation leaves the interpreter and its caches usable.
  }
  jit_pending.erase(jit_pending.begin(), jit_pending.begin() + processed);
  tier1.compile_ms += elapsed();
}

void Runtime::FlushDexWasmCache() {
  size_t saved = 0;
  try {
    std::vector<DexWasmBinding> bindings;
    for (const auto& [method, has_monitors, body, captures] : jit_cache_pending) {
      bindings.clear();
      bindings.reserve(captures.size());
      for (const auto& capture : captures)
        bindings.push_back({capture.offset, capture.kind, capture.pc, capture.argument, CaptureIdentity(capture)});
      const auto& entry = *method->jit_entry;
      const auto bytes = EncodeDexWasmCacheRecord(method->jit_kind, has_monitors, body, bindings,
                                                 entry.handlers, entry.roots);
      const auto& dex = method->owner->dex->GetHeader();
      if (!SaveDexWasmCache(this, dex.signature_.data(), dex.checksum_, dex.file_size_, method->index,
                           bytes.data(), bytes.size())) break;
      ++saved;
    }
  } catch (const std::bad_alloc&) {
    // Unwritten records can be retried at the next flush.
  }
  jit_cache_pending.erase(jit_cache_pending.begin(), jit_cache_pending.begin() + saved);
}

extern "C" const char* wa_art_jit_cache_abi() { return WA_DEX_WASM_CACHE_ABI; }

Value Runtime::ResumeDexWasmFast(Method& method, uint32_t pc, bool checkpoint) {
  ShadowFrame frame(*this, method.jit_entry->registers, *method.owner);
  frame.Restore(std::span(jit_fast_slots).first(frame.Slots().size()));
  DexWasmFrame saved{this, frame.Slots().data(), &frame, {.method = &method}, pc};
  saved.ClearDeadReferences(frame.Slots());
  ScopedDexTrace trace(*this, method, frame, pc);
  return InterpretFrame(method, frame, pc, {}, checkpoint);
}

Value Runtime::InvokeDexWasm(Method& method, Object* receiver, std::span<const Value> args) {
  if (jit_frame_requested) [[unlikely]] GrowDexWasmFrames();
  if (auto* normalized = AsciiNormalizedText(*this, *method.code_cache, args)) {
    ++method.stats.interpreted;
    ++method.stats.returned;
    return Value::Ref(normalized);
  }
  using Dispatch = int32_t (*)(uint32_t, DexWasmFrame*, Value*, uint32_t);
  const auto dispatch = reinterpret_cast<Dispatch>(jit_dispatch_slot);
  Value result;
  if (method.jit_kind == kDexWasmFast) {
    auto* slots = jit_fast_slots_data;
    InitializeFastArguments(slots, method, receiver, args);
    const auto status = static_cast<Status>(dispatch(method.jit_slot, nullptr, slots, HasForegroundBudget()));
    result = status == Status::Returned ? slots[method.jit_entry->registers]
                                       : ResumeDexWasmFast(method, jit_throw_pc, status == Status::Checkpoint);
  } else {
    ShadowFrame shadow(*this, method.jit_entry->registers, *method.owner, /*scan_slots=*/false);
    shadow.Initialize(method, receiver, args);
    DexWasmFrame frame{this, shadow.Slots().data(), &shadow, {}};
    frame.trace = {&method, &frame.pc, active_trace, &shadow.Roots(), call_depth, &frame};
    active_trace = &frame.trace;
    struct RestoreTrace {
      Runtime& vm;
      ActiveTraceFrame* caller;
      ~RestoreTrace() { vm.active_trace = caller; }
    } restore{*this, frame.trace.caller};
    const auto status = static_cast<Status>(dispatch(method.jit_slot, &frame, frame.slots, HasForegroundBudget()));
    if (status == Status::Unwind) {
      auto pending = std::exchange(jit_unwind, nullptr);
      TraceWasmUnwind(frame);
      if (pending) std::rethrow_exception(pending);
      return {};
    }
    result = status == Status::Interpret ? InterpretWasmFrame(frame) : shadow.Result();
  }
  if (dex_exit != DexExit::Returned) return {};
  ++tier1.calls;
  ++method.stats.tier1_hits;
  ++method.stats.returned;
  return result;
}

void Runtime::ReleaseDexWasm() {
  if (jit_dispatch_slot) ReleaseDexWasmTable(this);
}

}  // namespace wa::interp

#endif  // __EMSCRIPTEN__
