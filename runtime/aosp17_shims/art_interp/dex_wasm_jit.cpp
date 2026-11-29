#include "dex_wasm_jit.h"

#ifdef __EMSCRIPTEN__

#include "dex_execution.h"

#include <cmath>
#include <limits>
#include <type_traits>
#include <unordered_map>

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

enum class Status : int32_t { Returned, Unwind, Interpret, Checkpoint };

struct JitFrame {
  Runtime& runtime;
  Method& method;
  uint32_t pc = 0;
  ShadowFrame registers;
  ScopedDexTrace trace;
  bool exception_traced = false;

  JitFrame(Runtime& vm, Method& method)
      : runtime(vm), method(method), registers(vm, method.code_cache->code.RegistersSize(), *method.owner),
        trace(vm, method, registers, pc) {}
};

template<class Operation>
int32_t Bridge(JitFrame* frame, uint32_t pc, Operation run) noexcept {
  frame->pc = pc;
  try {
    run();
    return static_cast<int32_t>(Status::Returned);
  } catch (const ManagedException&) {
    frame->runtime.jit_managed_exception = true;
    frame->runtime.jit_unwind = std::current_exception();
  } catch (...) {
    frame->runtime.jit_managed_exception = false;
    frame->runtime.jit_unwind = std::current_exception();
  }
  return static_cast<int32_t>(Status::Unwind);
}

extern "C" {

EMSCRIPTEN_KEEPALIVE int32_t wa_art_jit_operation(JitFrame* frame, uint32_t pc) {
  return Bridge(frame, pc, [&] { ExecuteDexOperation(frame->runtime, frame->registers, frame->method, pc); });
}

EMSCRIPTEN_KEEPALIVE int32_t wa_art_jit_invoke_site(JitFrame* frame, uint32_t pc) {
  return Bridge(frame, pc, [&] { ExecuteDexInvoke(frame->runtime, frame->registers, frame->method, pc); });
}

EMSCRIPTEN_KEEPALIVE int32_t wa_art_jit_divide_by_zero(JitFrame* frame, uint32_t pc) {
  return Bridge(frame, pc, [&] { frame->runtime.Fail("Ljava/lang/ArithmeticException;", "/ by zero"); });
}

EMSCRIPTEN_KEEPALIVE int32_t wa_art_jit_checkpoint(JitFrame* frame, uint32_t pc) {
  return Bridge(frame, pc, [&] { frame->runtime.CheckForegroundBudget(); });
}

EMSCRIPTEN_KEEPALIVE int32_t wa_art_jit_catch(JitFrame* frame, uint32_t pc) {
  auto& vm = frame->runtime;
  if (!vm.jit_managed_exception || !vm.exception || vm.UnwindingSuspendedDispatch() || vm.process_exit) return -1;
  try {
    frame->exception_traced = true;
    if (vm.options.capture_exception_stack) vm.AppendExceptionFrame(frame->method, pc);
    frame->registers.Result() = {};
    const auto& method = frame->method;
    if (!FindDexHandler(vm, frame->registers, *method.owner->dex, method.code_cache->code, pc)) return -1;
    vm.jit_unwind = nullptr;
    vm.jit_managed_exception = false;
    frame->exception_traced = false;
    const auto& handlers = method.code_cache->jit_handlers;
    const auto handler = std::ranges::lower_bound(handlers, pc, {}, &std::pair<uint32_t, uint32_t>::first);
    return handler->second;
  } catch (...) {
    vm.jit_unwind = std::current_exception();
    return -1;
  }
}

EMSCRIPTEN_KEEPALIVE int32_t wa_art_jit_resume_fast(JitFrame* frame, uint32_t pc, Method* target, int32_t status) {
  return Bridge(frame, pc, [&] {
    Runtime::CallDepth depth(frame->runtime.call_depth);
    const Value result = frame->runtime.ResumeDexWasmFast(*target, status == static_cast<int32_t>(Status::Checkpoint));
    ++frame->runtime.tier1.calls;
    ++target->stats.tier1_hits;
    ++target->stats.returned;
    frame->registers.Result() = result;
  });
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
    const env = {memory: wasmMemory};
    const names = ['rt_op', 'rt_invoke_site', 'rt_divide_by_zero', 'rt_checkpoint', 'rt_catch',
                   'rt_resume_fast', 'fmodf', 'fmod'];
    for (let i = 0; i < names.length; ++i)
      env[names[i]] = getWasmTableEntry(HEAPU32[(helpers >>> 2) + i]);
    const dispatchModule = Module['javaJitDispatcher'] || (Module['javaJitDispatcher'] =
        new WebAssembly.Module(HEAPU8.subarray(bridge >>> 0, (bridge >>> 0) + bridge_size)));
    const dispatch = new WebAssembly.Instance(dispatchModule, {env: {table}}).exports.invoke;
    dispatchSlot = addFunction(dispatch);
    if (!Module['javaJitTables']) Module['javaJitTables'] = new Map();
    Module['javaJitTables'].set(runtime, {table, imports: {env, compiled: []}, dispatchSlot});
    return dispatchSlot;
  } catch {
    if (dispatchSlot) removeFunction(dispatchSlot);
    return 0;
  }
});

EM_JS(bool, InstallDexWasm, (Runtime* runtime, uint32_t slot, const uint8_t* bytes, size_t size, bool fast), {
  try {
    const {table, imports} = Module['javaJitTables'].get(runtime);
    const module = new WebAssembly.Module(HEAPU8.subarray(bytes >>> 0, (bytes >>> 0) + size));
    const callable = new WebAssembly.Instance(module, imports).exports.invoke;
    if (slot >= table.length) table.grow(Math.max(table.length, slot + 1 - table.length));
    table.set(slot, callable);
    if (fast) imports.compiled[slot] = callable;
    return true;
  } catch {
    return false;
  }
});

EM_JS(void, ReleaseDexWasmTable, (Runtime* runtime), {
  const tables = Module['javaJitTables'];
  const state = tables?.get(runtime);
  if (!state) return;
  removeFunction(state.dispatchSlot);
  tables.delete(runtime);
});

enum WasmOp : uint8_t {
  Unreachable = 0x00, Nop = 0x01, Block = 0x02, Loop = 0x03, If = 0x04, Else = 0x05, End = 0x0b,
  Br = 0x0c, BrIf = 0x0d, BrTable = 0x0e, Return = 0x0f, Call = 0x10, CallIndirect = 0x11,
  Drop = 0x1a, LocalGet = 0x20, LocalSet = 0x21, LocalTee = 0x22,
  LoadI32 = 0x28, LoadI64 = 0x29, Load8U = 0x2d, Load16U = 0x2f,
  StoreI32 = 0x36, StoreI64 = 0x37,
  ConstI32 = 0x41, ConstI64 = 0x42,
  I32Eqz = 0x45, I32Eq = 0x46, I32Ne = 0x47, I32LtS = 0x48, I32LtU = 0x49,
  I32GtS = 0x4a, I32GtU = 0x4b, I32LeS = 0x4c, I32GeS = 0x4e,
  I64Eqz = 0x50, I64Eq = 0x51, I64LtS = 0x53, I64GtS = 0x55,
  F32Lt = 0x5d, F32Gt = 0x5e, F32Le = 0x5f, F32Ge = 0x60,
  F64Lt = 0x63, F64Gt = 0x64, F64Le = 0x65, F64Ge = 0x66,
  I32Add = 0x6a, I32Sub = 0x6b, I32Mul = 0x6c, I32DivS = 0x6d, I32RemS = 0x6f,
  I32And = 0x71, I32Or = 0x72, I32Xor = 0x73, I32Shl = 0x74, I32ShrS = 0x75, I32ShrU = 0x76,
  I64Add = 0x7c, I64Sub = 0x7d, I64Mul = 0x7e, I64DivS = 0x7f, I64RemS = 0x81,
  I64And = 0x83, I64Or = 0x84, I64Xor = 0x85, I64Shl = 0x86, I64ShrS = 0x87, I64ShrU = 0x88,
  F32Neg = 0x8c, F32Add = 0x92, F32Sub = 0x93, F32Mul = 0x94, F32Div = 0x95,
  F64Neg = 0x9a, F64Add = 0xa0, F64Sub = 0xa1, F64Mul = 0xa2, F64Div = 0xa3,
  WrapI64 = 0xa7, ExtendI32S = 0xac, ExtendI32U = 0xad,
  F32ConvertI32S = 0xb2, F32ConvertI64S = 0xb4, DemoteF64 = 0xb6,
  F64ConvertI32S = 0xb7, F64ConvertI64S = 0xb9, PromoteF32 = 0xbb,
  I32FromF32 = 0xbc, I64FromF64 = 0xbd, F32FromI32 = 0xbe, F64FromI64 = 0xbf,
  I32Extend8S = 0xc0, I32Extend16S = 0xc1, NumericPrefix = 0xfc,
};

constexpr uint8_t kI32 = 0x7f, kI64 = 0x7e, kF32 = 0x7d, kF64 = 0x7c, kVoid = 0x40;
enum class Function : uint8_t { Operation, Invoke, DivideByZero, Checkpoint, Catch, ResumeFast, Fmodf, Fmod, Count };
enum FunctionType : uint8_t { EntryType, HelperType, ResumeFastType, F32BinaryType, F64BinaryType };

constexpr std::array kImportNames{
    "rt_op", "rt_invoke_site", "rt_divide_by_zero", "rt_checkpoint", "rt_catch", "rt_resume_fast", "fmodf", "fmod"};
constexpr std::array kImportTypes{
    HelperType, HelperType, HelperType, HelperType, HelperType, ResumeFastType, F32BinaryType, F64BinaryType};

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

void ExportEntry(Bytes& module, uint32_t function_index) {
  Bytes exports;
  exports.U32(1);
  exports.Name("invoke");
  exports.Byte(0);
  exports.U32(function_index);
  module.Section(7, exports);
}

// Only this trampoline occupies the embedder's table, one per VM. Invoking a
// compiled method through JS would leave a native JS frame in the middle of
// the stack and prevent WebAssembly.Suspending from pausing a foreground call.
Bytes MakeDispatchModule() {
  Bytes module{{0, 'a', 's', 'm', 1, 0, 0, 0}};
  Bytes types;
  types.U32(2);
  Signature(types, {kI32, kI32, kI32}, kI32);
  Signature(types, {kI32, kI32, kI32, kI32}, kI32);
  module.Section(1, types);
  Bytes imports;
  imports.U32(1);
  TableImport(imports);
  module.Section(2, imports);
  module.Section(3, Bytes{{1, 1}});
  ExportEntry(module, 0);
  const Bytes body{{0, LocalGet, 1, LocalGet, 2, LocalGet, 3, LocalGet, 0, CallIndirect, EntryType, 0, End}};
  Bytes code{{1}};
  code.U32(body.data.size());
  code.Append(body);
  module.Section(10, code);
  return module;
}

uint32_t Address(const void* address) { return reinterpret_cast<uintptr_t>(address); }

// Class contains STL containers and is not required to have standard layout.
// Compute offsets using real Class members, without inspecting their representations.
template<class Member>
uint32_t ClassOffset(const Class& example, Member Class::* member) {
  return Address(&(example.*member)) - Address(&example);
}

constexpr auto kFastExcluded = art::kAccSynchronized | art::kAccDeclaredSynchronized;
constexpr std::array kStorageTypes{'I', 'J', 'L', 'Z', 'B', 'C', 'S'};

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
    Unary{'I', 'I', I32Sub}, Unary{'J', 'J', I64Sub}, Unary{'F', 'F', F32Neg}, Unary{'D', 'D', F64Neg},
    Unary{'I', 'I', I32Xor}, Unary{'J', 'J', I64Xor},
    Unary{'I', 'J', ExtendI32S}, Unary{'I', 'F', F32ConvertI32S}, Unary{'I', 'D', F64ConvertI32S},
    Unary{'I', 'I', Nop}, Unary{'J', 'F', F32ConvertI64S}, Unary{'J', 'D', F64ConvertI64S},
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
  Class* receiver;
  char type;
  uint32_t reg;
  bool is_static, is_put;
};

enum class StringIntrinsic { None, Length, CharAt, IsEmpty };

struct InvokeSite {
  const InvokeCache& cache;
  I::Code op;
  std::string_view shorty;
  StringIntrinsic intrinsic;
};

struct Operand {
  uint32_t reg;
  char type;
};

class Compiler {
 public:
  Compiler(Runtime& runtime, Method& method, bool shared_memory)
      : runtime_(runtime), method_(method), cache_(*method.code_cache), code_(cache_.code),
        dex_(*method.owner->dex), size_(code_.InsnsSizeInCodeUnits()), registers_(code_.RegistersSize()),
        shared_memory_(shared_memory),
        string_class_(runtime.linker.FindLinkedClass("Ljava/lang/String;")),
        block_by_pc_(size_, -1), covered_(size_), uses_bits_(registers_), uses_ref_(registers_),
        locals_(registers_), fast_(!(method.flags & kFastExcluded)) {
    imports_.fill(-1);
  }

  std::optional<DexWasmModule> Compile();

 private:
  static constexpr uint32_t kFrame = 0, kSlots = 1, kBounded = 2, kParameterCount = 3;
  static constexpr uint32_t kTemp0 = 3, kTemp1 = 4, kTemp2 = 5, kResultRef = 6, kCaught = 7, kBlock = 8;
  static constexpr uint32_t kFirstRegister = 9;
  static constexpr uint32_t kNoLocal = UINT32_MAX;

  struct Register {
    uint32_t bits = kNoLocal;
    uint32_t ref = kNoLocal;
  };

  bool Analyze();
  bool Inspect(uint32_t pc, const I& insn);
  bool AddTarget(uint32_t pc, int32_t delta);
  std::optional<SwitchCases> ReadSwitch(uint32_t pc, const I& insn) const;
  std::optional<FieldAccess> ReadField(uint32_t pc, const I& insn) const;
  std::optional<InvokeSite> ReadInvoke(uint32_t pc, const I& insn) const;
  bool Mark(uint32_t reg, char type);
  bool Mark(Operand operand) { return Mark(operand.reg, operand.type); }
  bool MarkInvoke(const InvokeSite& site);
  std::optional<char> FilledComponent(const I& insn) const;
  bool HasMoveResult(uint32_t pc) const;

  Bytes MakeModule() const;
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
  uint32_t ForwardDepth(uint32_t target) const { return block_by_pc_[target] - block_ - 1 + nested_; }
  uint32_t DispatchDepth() const { return blocks_.size() - block_ - 1 + nested_; }

  void EmitField(uint32_t pc, const FieldAccess& field, const I& insn);
  void EmitArrayLength(uint32_t pc, const I& insn);
  void EmitArray(uint32_t pc, const I& insn);
  void EmitObjectOperation(uint32_t pc, const I& insn);
  void EmitInvoke(uint32_t pc, const InvokeSite& site);
  void EmitStringInvoke(uint32_t pc, const InvokeSite& site);
  bool EmitDirectInvoke(uint32_t pc, const InvokeSite& site);
  void EmitOperation(uint32_t pc, std::optional<Operand> result, std::span<const Operand> operands = {});
  void EmitSlowInvoke(uint32_t pc);
  void LoadResult(uint32_t slots, uint32_t result_index);

  void EmitCheckpoint(uint32_t pc, bool entry);
  void FlushAll();
  void FlushRefs(std::span<const Operand> operands);
  void FlushRegister(uint32_t reg, bool bits, bool ref);
  void FlushResultAndCaught();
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
  void StoreResult();
  void CountAt(const uint64_t& counter);
  void IncrementCheckpoints();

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
  void Exit(Status status) { Int(static_cast<int32_t>(status)); Op(Return); }
  void CallHelper(Function function);
  void CallCompiled(uint32_t slot);
  void CallAt(Function function, uint32_t pc) {
    Get(kFrame);
    Int(pc);
    CallHelper(function);
  }
  void ObjectClass(uint32_t object) { Get(object); Load(offsetof(Object, type)); }
  uint32_t ClassKind() const { return ClassOffset(*method_.owner, &Class::kind); }

  static uint32_t Bits(uint32_t reg) { return reg * sizeof(Value) + Value::BitsOffset(); }
  static uint32_t Ref(uint32_t reg) { return reg * sizeof(Value) + Value::ReferenceOffset(); }

  Runtime& runtime_;
  Method& method_;
  MethodCodeCache& cache_;
  const art::CodeItemDataAccessor& code_;
  const art::DexFile& dex_;
  uint32_t size_, registers_;
  bool shared_memory_;
  const Class* string_class_;
  std::vector<int32_t> block_by_pc_;
  std::vector<bool> covered_;
  std::vector<uint32_t> blocks_;
  std::vector<std::pair<uint32_t, uint32_t>> handlers_;
  std::vector<bool> uses_bits_, uses_ref_;
  std::vector<Register> locals_;
  uint32_t result_bits_ = 0, wide_temp_ = 0, wide_rhs_ = 0;
  bool fast_;
  bool has_backedge_ = false;
  uint32_t block_ = 0, nested_ = 0;
  std::array<int32_t, static_cast<size_t>(Function::Count)> imports_;
  std::unordered_map<uint32_t, uint32_t> compiled_imports_;
  uint32_t import_count_ = 0;
  Bytes function_imports_;
  Bytes body_;
};

bool Compiler::Mark(uint32_t reg, char type) {
  if (reg >= registers_ || (IsWide(type) && reg + 1 >= registers_)) return false;
  if (IsReference(type)) uses_ref_[reg] = true;
  else {
    uses_bits_[reg] = true;
    if (IsWide(type)) uses_bits_[reg + 1] = true;
  }
  return true;
}

bool Compiler::AddTarget(uint32_t pc, int32_t delta) {
  const int64_t target = int64_t{pc} + delta;
  if (target < 0 || target >= size_ || !cache_.instruction_widths[target]) return false;
  block_by_pc_[target] = 0;
  has_backedge_ |= delta <= 0;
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

std::optional<FieldAccess> Compiler::ReadField(uint32_t pc, const I& insn) const {
  const auto op = insn.Opcode();
  const bool is_static = op >= I::SGET;
  const auto field_index = is_static ? insn.VRegB_21c() : insn.VRegC_22c();
  if (field_index >= dex_.NumFieldIds()) return {};
  const char type = dex_.GetFieldTypeDescriptorView(field_index).front();
  const auto& member = cache_.members[cache_.site_indices[pc]];
  return FieldAccess{static_cast<Field*>(member.resolved), member.receiver, type,
                     is_static ? insn.VRegA_21c() : insn.VRegA_22c(), is_static,
                     is_static ? op >= I::SPUT : op >= I::IPUT};
}

std::optional<InvokeSite> Compiler::ReadInvoke(uint32_t pc, const I& insn) const {
  const auto& site = cache_.invokes[cache_.site_indices[pc]];
  const bool range = site.operands.range;
  const auto op = static_cast<I::Code>(insn.Opcode() - (range ? I::INVOKE_VIRTUAL_RANGE - I::INVOKE_VIRTUAL : 0));
  const auto index = range ? insn.VRegB_3rc() : insn.VRegB_35c();
  if (index >= dex_.NumMethodIds()) return {};
  const auto& id = dex_.GetMethodId(index);
  const auto shorty = dex_.GetMethodShortyView(id);
  auto intrinsic = StringIntrinsic::None;
  if (op == I::INVOKE_VIRTUAL && string_class_ &&
      dex_.GetMethodDeclaringClassDescriptorView(id) == "Ljava/lang/String;") {
    const auto name = dex_.GetMethodNameView(id);
    if (name == "length" && shorty == "I") intrinsic = StringIntrinsic::Length;
    if (name == "isEmpty" && shorty == "Z") intrinsic = StringIntrinsic::IsEmpty;
    if (name == "charAt" && shorty == "CI") intrinsic = StringIntrinsic::CharAt;
  }
  return InvokeSite{site, op, shorty, intrinsic};
}

bool Compiler::MarkInvoke(const InvokeSite& site) {
  const auto& args = site.cache.operands;
  size_t pos = 0;
  if (site.op != I::INVOKE_STATIC) {
    if (!args.size() || !Mark(args[pos++], 'L')) return false;
  }
  for (char type : site.shorty.substr(1)) {
    const auto words = IsWide(type) ? 2u : 1u;
    if (pos + words > args.size() || (words == 2 && args[pos + 1] != args[pos] + 1) ||
        !Mark(args[pos], type)) return false;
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
      const char type = op < I::MOVE_WIDE ? 'I' : op < I::MOVE_OBJECT ? 'J' : 'L';
      return Mark(insn.VRegA(), type) && Mark(insn.VRegB(), type);
    }
    case I::MOVE_RESULT: return Mark(insn.VRegA_11x(), 'I');
    case I::MOVE_RESULT_WIDE: case I::RETURN_WIDE: return Mark(insn.VRegA_11x(), 'J');
    case I::MOVE_RESULT_OBJECT: case I::MOVE_EXCEPTION: case I::RETURN_OBJECT: case I::THROW:
      return Mark(insn.VRegA_11x(), 'L');
    case I::RETURN: return Mark(insn.VRegA_11x(), method_.shorty.front());
    case I::CONST_4 ... I::CONST_WIDE_HIGH16: {
      const auto constant = DecodeConstant(insn);
      // Zero has the same representation for all uses, including a null reference.
      return !(constant.bits || constant.wide) || Mark(constant.reg, constant.wide ? 'J' : 'I');
    }
    case I::CONST_STRING ... I::CONST_CLASS:
    case I::MONITOR_ENTER: case I::MONITOR_EXIT: case I::CHECK_CAST: case I::NEW_INSTANCE:
    case I::FILL_ARRAY_DATA:
      fast_ = false;
      return Mark(insn.VRegA(), 'L');
    case I::INSTANCE_OF:
      fast_ = false;
      return Mark(insn.VRegA_22c(), 'I') && Mark(insn.VRegB_22c(), 'L');
    case I::ARRAY_LENGTH: return Mark(insn.VRegA_12x(), 'I') && Mark(insn.VRegB_12x(), 'L');
    case I::NEW_ARRAY:
      fast_ = false;
      return Mark(insn.VRegA_22c(), 'L') && Mark(insn.VRegB_22c(), 'I');
    case I::FILLED_NEW_ARRAY: case I::FILLED_NEW_ARRAY_RANGE: {
      fast_ = false;
      const auto component = FilledComponent(insn);
      if (!component) return false;
      const InvokeRegisters operands(insn, op == I::FILLED_NEW_ARRAY_RANGE);
      for (size_t i = 0; i < operands.size(); ++i) if (!Mark(operands[i], *component)) return false;
      return true;
    }
    case I::GOTO ... I::GOTO_32: return AddTarget(pc, ReadOffset(insn));
    case I::PACKED_SWITCH: case I::SPARSE_SWITCH: {
      const auto cases = ReadSwitch(pc, insn);
      if (!cases || !Mark(insn.VRegA_31t(), 'I') || !std::ranges::is_sorted(cases->keys) ||
          std::ranges::adjacent_find(cases->keys) != cases->keys.end()) return false;
      for (const auto delta : cases->targets) if (!AddTarget(pc, delta)) return false;
      return true;
    }
    case I::IF_EQ ... I::IF_LEZ: {
      const bool zero = op >= I::IF_EQZ;
      const auto condition = zero ? op - I::IF_EQZ : op - I::IF_EQ;
      // Equality sees the two halves of Value. Writes and typed reads elsewhere
      // identify which halves can be nonzero.
      if (condition >= 2 && (!Mark(insn.VRegA(), 'I') || (!zero && !Mark(insn.VRegB(), 'I')))) return false;
      return AddTarget(pc, ReadOffset(insn));
    }
    case I::CMPL_FLOAT ... I::CMP_LONG:
      return Mark(insn.VRegA_23x(), 'I') && Mark(insn.VRegB_23x(), CompareType(op)) &&
          Mark(insn.VRegC_23x(), CompareType(op));
    case I::AGET ... I::APUT_SHORT: {
      const char type = kStorageTypes[op - (op >= I::APUT ? I::APUT : I::AGET)];
      if (op == I::APUT_OBJECT) fast_ = false;
      return Mark(insn.VRegA_23x(), type) && Mark(insn.VRegB_23x(), 'L') && Mark(insn.VRegC_23x(), 'I');
    }
    case I::IGET ... I::SPUT_SHORT: {
      const auto field = ReadField(pc, insn);
      if (!field) return false;
      if (!field->resolved || (field->is_static && field->resolved->owner->init_state != InitState::Initialized))
        fast_ = false;
      return Mark(field->reg, field->type) && (field->is_static || Mark(insn.VRegB_22c(), 'L'));
    }
    case I::INVOKE_VIRTUAL ... I::INVOKE_INTERFACE:
    case I::INVOKE_VIRTUAL_RANGE ... I::INVOKE_INTERFACE_RANGE: {
      const auto site = ReadInvoke(pc, insn);
      if (!site) return false;
      if (site->intrinsic == StringIntrinsic::None) fast_ = false;
      return MarkInvoke(*site);
    }
    case I::NEG_INT ... I::INT_TO_SHORT: {
      const auto& unary = kUnary[op - I::NEG_INT];
      return Mark(insn.VRegA_12x(), unary.to) && Mark(insn.VRegB_12x(), unary.from);
    }
    case I::ADD_INT ... I::USHR_INT_LIT8: {
      const auto arith = DecodeArithmetic(insn);
      return Mark(arith.dest, arith.type) && Mark(arith.lhs, arith.type) &&
          (arith.literal || Mark(arith.rhs, arith.RhsType()));
    }
    default: return false;
  }
}

bool Compiler::Analyze() {
  const auto& widths = cache_.instruction_widths;
  if (!size_ || !widths[0]) return false;
  uint32_t reg = registers_ - code_.InsSize();
  if (!method_.IsStatic() && !Mark(reg++, 'L')) return false;
  for (char type : std::string_view(method_.shorty).substr(1)) {
    if (!Mark(reg, type)) return false;
    reg += IsWide(type) ? 2 : 1;
  }

  block_by_pc_[0] = 0;
  uint32_t previous_end = 0;
  const auto terminates = [](I::Code op) {
    return (op >= I::RETURN_VOID && op <= I::RETURN_OBJECT) || (op >= I::THROW && op <= I::GOTO_32);
  };
  for (uint32_t pc = 0; pc < size_; ++pc) {
    if (!widths[pc]) continue;
    const auto& insn = code_.InstructionAt(pc);
    if (!Inspect(pc, insn)) return false;
    if (pc != previous_end) block_by_pc_[pc] = 0;
    const uint32_t next = pc + widths[pc];
    const auto op = insn.Opcode();
    const bool stop = terminates(op);
    const bool next_is_instruction = next < size_ && widths[next];
    // An aligned payload may be preceded by an unreachable nop spacer.
    if (!stop && !next_is_instruction && op != I::NOP) return false;
    if (next_is_instruction && (stop || (op >= I::PACKED_SWITCH && op <= I::SPARSE_SWITCH) ||
                                (op >= I::IF_EQ && op <= I::IF_LEZ))) {
      block_by_pc_[next] = 0;
    }
    previous_end = next;
  }

  std::vector<bool> is_handler(size_);
  for (const auto& item : code_.TryItems()) {
    const uint32_t begin = item.start_addr_;
    const uint32_t count = item.insn_count_;
    if (begin >= size_ || count > size_ - begin) return false;
    std::fill_n(covered_.begin() + begin, count, true);
    for (art::CatchHandlerIterator handler(code_, item); handler.HasNext(); handler.Next()) {
      const auto pc = handler.GetHandlerAddress();
      if (pc >= size_ || !widths[pc]) return false;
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

  fast_ &= !has_backedge_ && handlers_.empty();
  uint32_t next_local = kFirstRegister;
  for (uint32_t slot = 0; slot < registers_; ++slot) {
    if (uses_bits_[slot]) locals_[slot].bits = next_local++;
    if (uses_ref_[slot]) locals_[slot].ref = next_local++;
  }
  result_bits_ = next_local++;
  wide_temp_ = next_local++;
  wide_rhs_ = next_local;
  return true;
}

void Compiler::CallHelper(Function function) {
  auto& index = imports_[static_cast<size_t>(function)];
  if (index < 0) {
    index = import_count_++;
    const auto i = static_cast<size_t>(function);
    function_imports_.Name("env");
    function_imports_.Name(kImportNames[i]);
    function_imports_.Byte(0);  // Function.
    function_imports_.U32(kImportTypes[i]);
  }
  Op(Call);
  body_.U32(index);
}

void Compiler::CallCompiled(uint32_t slot) {
  // Import the resolved callee itself. Only the VM's dispatch trampoline
  // needs the growing table, so its updates don't touch compiled callers.
  const auto [entry, inserted] = compiled_imports_.try_emplace(slot, import_count_);
  if (inserted) {
    ++import_count_;
    function_imports_.Name("compiled");
    function_imports_.Name(std::to_string(slot));
    function_imports_.Byte(0);
    function_imports_.U32(EntryType);
  }
  Op(Call);
  body_.U32(entry->second);
}

void Compiler::Read(uint32_t reg, char type) {
  const auto word = [&](uint32_t local) {
    if (local == kNoLocal) Int(0);
    else Get(local);
  };
  if (IsReference(type)) {
    word(locals_[reg].ref);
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
  Read(reg, type);
  if (type == 'F') Op(F32FromI32);
  if (type == 'D') Op(F64FromI64);
}

void Compiler::WriteTyped(uint32_t reg, char type) {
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
  if (bits && (fast_ || uses_bits_[reg])) {
    Get(kSlots);
    Read(reg, 'I');
    // The shared fast register file may previously have held a 64-bit result
    // at this index. A managed frame keeps its high register words zero.
    if (fast_) {
      Op(ExtendI32U);
      StoreWide(Bits(reg));
    } else {
      Store(Bits(reg));
    }
  }
  if (ref && (fast_ || uses_ref_[reg])) {
    Get(kSlots);
    Read(reg, 'L');
    Store(Ref(reg));
  }
}

void Compiler::StoreResult() {
  Get(kSlots);
  Get(result_bits_);
  StoreWide(Bits(registers_));
  Get(kSlots);
  Get(kResultRef);
  Store(Ref(registers_));
}

void Compiler::FlushResultAndCaught() {
  StoreResult();
  Get(kSlots);
  Get(kCaught);
  Store(Ref(registers_ + 1));
  if (fast_) {
    Get(kSlots);
    Long(0);
    StoreWide(Bits(registers_ + 1));
  }
}

void Compiler::FlushAll() {
  for (uint32_t reg = 0; reg < registers_; ++reg) FlushRegister(reg, true, true);
  FlushResultAndCaught();
}

void Compiler::FlushRefs(std::span<const Operand> operands) {
  for (uint32_t reg = 0; reg < registers_; ++reg) {
    if (uses_ref_[reg]) FlushRegister(reg, true, true);
  }
  for (const auto& operand : operands) {
    if (IsReference(operand.type)) continue;
    if (!uses_ref_[operand.reg]) FlushRegister(operand.reg, true, false);
    if (IsWide(operand.type) && !uses_ref_[operand.reg + 1]) FlushRegister(operand.reg + 1, true, false);
  }
  FlushResultAndCaught();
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
  if (covered_[pc]) {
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
  FlushAll();
  Int(Address(&runtime_.jit_throw_pc));
  Int(pc);
  Store(0);
  Exit(status);
}

void Compiler::IncrementCheckpoints() {
  Int(Address(&runtime_.worker_checkpoints));
  Get(kTemp2);
  Store(0);
}

void Compiler::EmitCheckpoint(uint32_t pc, bool entry) {
  Get(kBounded);
  Begin(If);
  Int(Address(&runtime_.worker_checkpoints));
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
    FlushAll();
    CallAt(Function::Checkpoint, pc);
    HandleUnwind(pc, !entry);
  }
  Close();
  if (fast_) IncrementCheckpoints();
  Close();
}

void Compiler::CountAt(const uint64_t& counter) {
  const auto address = Address(&counter);
  Int(address);
  Int(address);
  LoadWide(0);
  Long(1);
  Op(I64Add);
  StoreWide(0);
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
        FlushRefs({});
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
    if (block_by_pc_[target] != block_ + 1 || nested_) BranchTo(Br, ForwardDepth(target));
  } else {
    EmitCheckpoint(pc, false);
    Int(block_by_pc_[target]);
    Set(kBlock);
    BranchTo(Br, DispatchDepth());
  }
}

void Compiler::JumpIf(uint32_t pc, uint32_t target) {
  if (target > pc) {
    BranchTo(BrIf, ForwardDepth(target));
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

void Compiler::EmitOperation(uint32_t pc, std::optional<Operand> result, std::span<const Operand> operands) {
  if (fast_) {
    SideExit(pc);
    return;
  }
  const auto& insn = code_.InstructionAt(pc);
  const auto op = insn.Opcode();
  bool full = op == I::MONITOR_ENTER || op >= I::AGET;
  if (op == I::NEW_INSTANCE) {
    const auto* cls = static_cast<Class*>(cache_.members[cache_.site_indices[pc]].resolved);
    full = !cls || cls->init_state != InitState::Initialized;
  }
  if (full) FlushAll();
  else FlushRefs(operands);
  CallAt(Function::Operation, pc);
  HandleUnwind(pc);
  if (result) LoadRegister(result->reg, result->type);
  if (op == I::FILLED_NEW_ARRAY || op == I::FILLED_NEW_ARRAY_RANGE) LoadResult(kSlots, registers_);
}

void Compiler::EmitField(uint32_t pc, const FieldAccess& field, const I& insn) {
  const Operand value{field.reg, field.type};
  const auto result = field.is_put ? std::nullopt : std::optional(value);
  if (!field.resolved || (field.is_static && field.resolved->owner->init_state != InitState::Initialized)) {
    EmitOperation(pc, result);
    return;
  }

  uint32_t offset = 0;
  if (field.is_static) {
    Int(Address(&field.resolved->value));
    Set(kTemp0);
  } else {
    // Recheck the receiver layout before using the resolved instance slot.
    // Unseen subclasses take the resolver path, including incompatible receivers.
    Begin(Block);
    Begin(Block);
    Read(insn.VRegB_22c(), 'L');
    Tee(kTemp0);
    Op(I32Eqz);
    BranchTo(BrIf, 0);
    ObjectClass(kTemp0);
    Tee(kTemp1);
    const auto owner = Address(field.resolved->owner);
    Int(owner);
    Op(I32Eq);
    Get(kTemp1);
    Load(ClassOffset(*method_.owner, &Class::super));
    Int(owner);
    Op(I32Eq);
    Op(I32Or);
    if (field.receiver && field.receiver != field.resolved->owner) {
      Get(kTemp1);
      Int(Address(field.receiver));
      Op(I32Eq);
      Op(I32Or);
    }
    Op(I32Eqz);
    BranchTo(BrIf, 0);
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
  Tee(kTemp1);
  Op(I32Eqz);
  Begin(If);
  Int(Address(&runtime_.jit_has_direct_arrays));
  Load(0);
  BranchTo(BrIf, 1);
  Close();
  Get(kTemp1);
  Write(insn.VRegA_12x(), 'I');
  BranchTo(Br, 1);
  Close();
  EmitOperation(pc, Operand{insn.VRegA_12x(), 'I'});
  Close();
}

void Compiler::EmitArray(uint32_t pc, const I& insn) {
  const bool put = insn.Opcode() >= I::APUT;
  const auto type = kStorageTypes[insn.Opcode() - (put ? I::APUT : I::AGET)];
  const Operand value{insn.VRegA_23x(), type};
  const auto index = insn.VRegC_23x();

  Begin(Block);
  Begin(Block);
  Read(insn.VRegB_23x(), 'L');
  Tee(kTemp0);
  Op(I32Eqz);
  BranchTo(BrIf, 0);
  ObjectClass(kTemp0);
  Tee(kTemp1);
  LoadByte(ClassKind());
  Int('[');
  Op(I32Ne);
  BranchTo(BrIf, 0);

  Get(kTemp1);
  Load(ClassOffset(*method_.owner, &Class::component));
  LoadByte(ClassKind());
  Tee(kTemp1);
  Int(type);
  Op(I32Eq);
  const char other = type == 'I' ? 'F' : type == 'J' ? 'D' : type == 'L' ? '[' : 0;
  if (other) {
    Get(kTemp1);
    Int(other);
    Op(I32Eq);
    Op(I32Or);
  }
  Op(I32Eqz);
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
  if (put && IsReference(type)) {
    Read(value.reg, type);
    BranchTo(BrIf, 0);  // Non-null stores must check assignability.
  }
  Get(kTemp0);
  Load(offsetof(Object, jit_elements_data));
  Read(index, 'I');
  Int(sizeof(Value));
  Op(I32Mul);
  Op(I32Add);
  Set(kTemp0);
  if (put) WriteMemory(kTemp0, 0, value);
  else {
    ReadMemory(kTemp0, 0, type);
    Write(value.reg, type);
  }
  BranchTo(Br, 1);
  Close();
  EmitOperation(pc, put ? std::nullopt : std::optional(value));
  Close();
}

void Compiler::EmitObjectOperation(uint32_t pc, const I& insn) {
  switch (const auto op = insn.Opcode(); op) {
    case I::CONST_STRING ... I::CONST_CLASS:
    case I::NEW_INSTANCE:
      EmitOperation(pc, Operand{uint32_t(insn.VRegA()), 'L'});
      break;
    case I::NEW_ARRAY: {
      const std::array inputs{Operand{insn.VRegB_22c(), 'I'}};
      EmitOperation(pc, Operand{insn.VRegA_22c(), 'L'}, inputs);
      break;
    }
    case I::FILLED_NEW_ARRAY: case I::FILLED_NEW_ARRAY_RANGE: {
      const auto type = *FilledComponent(insn);
      const InvokeRegisters args(insn, op == I::FILLED_NEW_ARRAY_RANGE);
      std::array<Operand, 255> inputs;
      for (size_t i = 0; i < args.size(); ++i) inputs[i] = {args[i], type};
      EmitOperation(pc, {}, std::span(inputs.data(), args.size()));
      break;
    }
    case I::INSTANCE_OF: EmitOperation(pc, Operand{insn.VRegA_22c(), 'I'}); break;
    default: EmitOperation(pc, {}); break;
  }
}

void Compiler::EmitSlowInvoke(uint32_t pc) {
  if (fast_) {
    SideExit(pc);
    return;
  }
  FlushAll();
  CallAt(Function::Invoke, pc);
  HandleUnwind(pc);
  if (HasMoveResult(pc)) LoadResult(kSlots, registers_);
}

void Compiler::EmitStringInvoke(uint32_t pc, const InvokeSite& site) {
  Begin(Block);
  Begin(Block);
  Read(site.cache.operands[0], 'L');
  Tee(kTemp0);
  Op(I32Eqz);
  BranchTo(BrIf, 0);
  ObjectClass(kTemp0);
  Int(Address(string_class_));
  Op(I32Ne);
  BranchTo(BrIf, 0);
  Int(Address(&runtime_.call_depth));
  Load(0);
  Int(Runtime::kMaxCallDepth);
  Op(I32LtU);
  Op(I32Eqz);
  BranchTo(BrIf, 0);
  if (site.intrinsic == StringIntrinsic::CharAt) {
    Read(site.cache.operands[1], 'I');
    Get(kTemp0);
    Load(offsetof(Object, jit_text_len));
    Op(I32LtU);
    Op(I32Eqz);
    BranchTo(BrIf, 0);
    Get(kTemp0);
    Load(offsetof(Object, jit_text_data));
    Read(site.cache.operands[1], 'I');
    Int(1);
    Op(I32Shl);
    Op(I32Add);
    Memory(Load16U, 1, 0);
  } else {
    Get(kTemp0);
    Load(offsetof(Object, jit_text_len));
    if (site.intrinsic == StringIntrinsic::IsEmpty) Op(I32Eqz);
  }
  if (HasMoveResult(pc)) {
    Op(ExtendI32U);
    Set(result_bits_);
    Clear(kResultRef);
  } else {
    Op(Drop);
  }
  BranchTo(Br, 1);
  Close();
  EmitSlowInvoke(pc);
  Close();
}

bool Compiler::EmitDirectInvoke(uint32_t pc, const InvokeSite& site) {
  if (fast_ || !runtime_.inline_caches) return false;
  const bool is_static = site.op == I::INVOKE_STATIC;
  const auto ready = [&](const Method* target) {
    return target && target->jit_slot && target->jit_kind == kDexWasmFast && target->shorty == site.shorty &&
        (is_static || target->name != "execute" || target->signature != "(Ljava/lang/Runnable;)V");
  };
  const auto* static_target = site.cache.declaration;
  if (is_static) {
    if (!ready(static_target) || static_target->owner->init_state != InitState::Initialized) return false;
  } else if (std::ranges::none_of(site.cache.receivers, [&](const auto& entry) { return ready(entry.target); })) {
    return false;
  }
  const auto invoke = [&](const Method& target) {
    const auto& target_code = target.code_cache->code;
    uint32_t reg = target_code.RegistersSize() - target_code.InsSize();
    uint32_t pos = 0;
    // Compiling a method with more registers can move the shared fast slots.
    Int(Address(&runtime_.jit_fast_slots_data));
    Load(0);
    Set(kTemp0);
    const auto push = [&](char type) {
      WriteMemory(kTemp0, reg++ * sizeof(Value), {site.cache.operands[pos++], type});
    };
    if (!is_static) push('L');
    for (const char type : site.shorty.substr(1)) {
      if (IsWide(type)) {
        push('I');
        push('I');
      } else {
        push(type);
      }
    }

    CountAt(target.stats.invocations);
    const auto depth_address = Address(&runtime_.call_depth);
    const auto change_depth = [&](WasmOp op) {
      Int(depth_address);
      Int(depth_address);
      Load(0);
      Int(1);
      Op(op);
      Store(0);
    };
    change_depth(I32Add);
    Int(0);
    Get(kTemp0);
    Get(kBounded);
    CallCompiled(target.jit_slot);
    Set(kTemp2);
    change_depth(I32Sub);
    Get(kTemp2);
    Begin(If);
    FlushAll();
    Get(kFrame);
    Int(pc);
    Int(Address(&target));
    Get(kTemp2);
    CallHelper(Function::ResumeFast);
    HandleUnwind(pc);
    if (HasMoveResult(pc)) LoadResult(kSlots, registers_);
    Op(Else);
    CountAt(runtime_.tier1.calls);
    CountAt(target.stats.tier1_hits);
    CountAt(target.stats.returned);
    if (HasMoveResult(pc)) LoadResult(kTemp0, target_code.RegistersSize());
    Close();
  };

  Begin(Block);
  Begin(Block);
  Int(Address(&runtime_.call_depth));
  Load(0);
  Int(Runtime::kMaxCallDepth);
  Op(I32LtU);
  Op(I32Eqz);
  BranchTo(BrIf, 0);
  if (is_static) {
    invoke(*static_target);
    BranchTo(Br, 1);
  } else {
    Read(site.cache.operands[0], 'L');
    Tee(kTemp0);
    Op(I32Eqz);
    BranchTo(BrIf, 0);
    ObjectClass(kTemp0);
    Set(kTemp1);
    // Keep the normal resolver for unseen classes and non-leaf methods.
    for (const auto& [receiver, target] : site.cache.receivers) {
      if (!ready(target)) continue;
      Get(kTemp1);
      Int(Address(receiver));
      Op(I32Eq);
      Begin(If);
      invoke(*target);
      BranchTo(Br, 2);
      Close();
    }
  }
  Close();
  EmitSlowInvoke(pc);
  Close();
  return true;
}

void Compiler::EmitInvoke(uint32_t pc, const InvokeSite& site) {
  if (site.intrinsic != StringIntrinsic::None) EmitStringInvoke(pc, site);
  else if (!EmitDirectInvoke(pc, site)) EmitSlowInvoke(pc);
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

Bytes Compiler::MakeModule() const {
  Bytes module{{0, 'a', 's', 'm', 1, 0, 0, 0}};
  Bytes types;
  types.U32(5);
  Signature(types, {kI32, kI32, kI32}, kI32);
  Signature(types, {kI32, kI32}, kI32);
  Signature(types, {kI32, kI32, kI32, kI32}, kI32);
  Signature(types, {kF32, kF32}, kF32);
  Signature(types, {kF64, kF64}, kF64);
  module.Section(1, types);

  Bytes imports;
  imports.U32(import_count_ + 1);
  imports.Append(function_imports_);
  imports.Name("env");
  imports.Name("memory");
  imports.Byte(2);
  imports.Byte(shared_memory_ ? 3 : 0);
  imports.U32(0);
  if (shared_memory_) imports.U32(65536);
  module.Section(2, imports);

  module.Section(3, Bytes{{1, EntryType}});
  ExportEntry(module, import_count_);

  Bytes code;
  code.U32(1);
  code.U32(body_.data.size());
  code.Append(body_);
  module.Section(10, code);
  return module;
}

std::optional<DexWasmModule> Compiler::Compile() {
  if (!Analyze()) return {};
  body_.data.reserve(size_ * 8);
  body_.U32(2);
  body_.U32(result_bits_ - kParameterCount);
  body_.Byte(kI32);
  body_.U32(3);
  body_.Byte(kI64);

  uint32_t reg = registers_ - code_.InsSize();
  if (!method_.IsStatic()) LoadRegister(reg++, 'L');
  for (const char type : std::string_view(method_.shorty).substr(1)) {
    LoadRegister(reg, type);
    reg += IsWide(type) ? 2 : 1;
  }
  EmitCheckpoint(0, true);

  const bool dispatch = has_backedge_ || !handlers_.empty();
  if (dispatch) {
    Op(Loop);
    body_.Byte(kVoid);
  }
  const auto nested_blocks = blocks_.size() - !dispatch;
  for (size_t i = 0; i < nested_blocks; ++i) {
    Op(Block);
    body_.Byte(kVoid);
  }
  if (dispatch) {
    Get(kBlock);
    Op(BrTable);
    body_.U32(blocks_.size());
    for (size_t i = 0; i < blocks_.size(); ++i) body_.U32(i);
    body_.U32(0);  // Only statically validated block IDs reach the dispatcher.
  }
  for (block_ = 0; block_ < blocks_.size(); ++block_) {
    if (dispatch || block_ != 0) Op(End);
    const uint32_t end = block_ + 1 < blocks_.size() ? blocks_[block_ + 1] : size_;
    for (uint32_t pc = blocks_[block_]; pc < end; ++pc) {
      if (cache_.instruction_widths[pc]) EmitInstruction(pc, code_.InstructionAt(pc));
    }
  }
  if (dispatch) Op(End);
  Op(Unreachable);
  Op(End);
  return DexWasmModule{MakeModule().data, std::move(handlers_), fast_ ? kDexWasmFast : kDexWasmManaged};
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

std::optional<DexWasmModule> CompileDexWasm(Runtime& runtime, Method& method, bool shared_memory) {
  return Compiler(runtime, method, shared_memory).Compile();
}

void Vm::SetDexWasmCompileBudget(std::optional<std::chrono::microseconds> budget) {
  runtime_->jit_compile_limit_ms = budget ? runtime_->tier1.compile_ms +
      std::chrono::duration<double, std::milli>(*budget).count() : std::numeric_limits<double>::infinity();
}

void Runtime::PromoteDexWasm(Method& method) {
  method.jit_attempted = true;
  if (!method.code || method.name == "<clinit>") return;
  const auto start = std::chrono::steady_clock::now();
  ++tier1.attempts;
  try {
    auto& cache = GetCodeCache(method);
    if (!cache.sites_prepared) cache.PrepareSites();
    if (!jit_dispatch_slot) {
      const std::array<uintptr_t, static_cast<size_t>(Function::Count)> helpers{
          reinterpret_cast<uintptr_t>(&wa_art_jit_operation), reinterpret_cast<uintptr_t>(&wa_art_jit_invoke_site),
          reinterpret_cast<uintptr_t>(&wa_art_jit_divide_by_zero), reinterpret_cast<uintptr_t>(&wa_art_jit_checkpoint),
          reinterpret_cast<uintptr_t>(&wa_art_jit_catch), reinterpret_cast<uintptr_t>(&wa_art_jit_resume_fast),
          reinterpret_cast<uintptr_t>(&FloatRemainder), reinterpret_cast<uintptr_t>(&DoubleRemainder)};
      const auto bridge = MakeDispatchModule();
      jit_dispatch_slot = CreateDexWasmTable(this, helpers.data(), bridge.data.data(), bridge.data.size());
    }
    if (jit_dispatch_slot) {
      if (auto module = CompileDexWasm(*this, method, SharedDexMemory())) {
        const size_t slots = cache.code.RegistersSize() + 2;
        const bool fast = module->kind == kDexWasmFast;
        if (fast && jit_fast_slots.size() < slots) {
          jit_fast_slots.resize(slots);
          jit_fast_slots_data = jit_fast_slots.data();
        }
        const uint32_t slot = tier1.compilations + 1;
        if (InstallDexWasm(this, slot, module->bytes.data(), module->bytes.size(), fast)) {
          cache.jit_handlers = std::move(module->handlers);
          method.jit_kind = module->kind;
          method.jit_slot = slot;
          method.stats.compiled_bytes = module->bytes.size();
          tier1.compiled_bytes += module->bytes.size();
          ++tier1.compilations;
        }
      }
    }
  } catch (const std::bad_alloc&) {
    // Compilation is optional. Existing interpreter code and site caches
    // remain usable when the host cannot allocate a module.
  }
  tier1.compile_ms +=
      std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
}

Value Runtime::ResumeDexWasmFast(Method& method, bool checkpoint) {
  ShadowFrame frame(*this, method.code_cache->code.RegistersSize(), *method.owner);
  uint32_t pc = jit_throw_pc;
  frame.Restore(std::span(jit_fast_slots).first(frame.Slots().size()));
  ScopedDexTrace trace(*this, method, frame, pc);
  return InterpretFrame(method, frame, pc, {}, checkpoint);
}

Value Runtime::InvokeDexWasm(Method& method, Object* receiver, std::span<const Value> args) {
  if (auto* normalized = AsciiNormalizedText(*this, *method.code_cache, args)) {
    ++method.stats.interpreted;
    ++method.stats.returned;
    return Value::Ref(normalized);
  }
  using Dispatch = int32_t (*)(uint32_t, JitFrame*, Value*, uint32_t);
  const auto dispatch = reinterpret_cast<Dispatch>(jit_dispatch_slot);
  Value result;
  if (method.jit_kind == kDexWasmFast) {
    auto* slots = jit_fast_slots_data;
    InitializeFastArguments(slots, method, receiver, args);
    const auto status = static_cast<Status>(dispatch(method.jit_slot, nullptr, slots, HasForegroundBudget()));
    result = status == Status::Returned ? slots[method.code_cache->code.RegistersSize()]
                                       : ResumeDexWasmFast(method, status == Status::Checkpoint);
  } else {
    JitFrame frame(*this, method);
    frame.registers.Initialize(method, receiver, args);
    const auto status = static_cast<Status>(
        dispatch(method.jit_slot, &frame, frame.registers.Slots().data(), HasForegroundBudget()));
    if (status == Status::Unwind) {
      const bool managed = std::exchange(jit_managed_exception, false);
      auto pending = std::exchange(jit_unwind, nullptr);
      if (managed && options.capture_exception_stack && !frame.exception_traced) AppendExceptionFrame(method, frame.pc);
      std::rethrow_exception(pending);
    }
    if (status == Status::Interpret) {
      frame.pc = jit_throw_pc;
      result = InterpretFrame(method, frame.registers, frame.pc, {}, /*entry_checkpoint=*/false);
    } else {
      result = frame.registers.Result();
    }
  }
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
