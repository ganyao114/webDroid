#include "dex_execution.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <utility>

#include "dex/code_item_accessors-inl.h"
#include "dex/dex_file-inl.h"
#include "dex/dex_file_exception_helpers.h"
#include "dex/dex_instruction-inl.h"
#include "interpreter/safe_math.h"

namespace wa::interp {

InvokeRegisters::InvokeRegisters(const art::Instruction& instruction, bool range) : range(range) {
  if (range) {
    count = instruction.VRegA_3rc();
    first = instruction.VRegC_3rc();
  } else {
    count = instruction.VRegA_35c();
    if (count <= registers.size()) {
      std::array<uint32_t, art::Instruction::kMaxVarArgRegs> decoded;
      instruction.GetVarArgs(decoded.data());
      std::copy_n(decoded.begin(), count, registers.begin());
    }
  }
}

namespace {

using I = art::Instruction;
using art::interpreter::SafeAdd;
using art::interpreter::SafeMul;
using art::interpreter::SafeSub;

enum class Binary { Add, Sub, Mul, Div, Rem, And, Or, Xor, Shl, Shr, Ushr };

template<class T> T Integral(Runtime& runtime, Binary op, T lhs, T rhs) {
  using Unsigned = std::make_unsigned_t<T>;
  const auto shift = static_cast<unsigned>(rhs) & (sizeof(T) * 8 - 1);
  switch (op) {
    case Binary::Add: return SafeAdd(lhs, rhs);
    case Binary::Sub: return SafeSub(lhs, rhs);
    case Binary::Mul: return SafeMul(lhs, rhs);
    case Binary::Div:
    case Binary::Rem:
      if (rhs == 0) runtime.Fail("Ljava/lang/ArithmeticException;", "/ by zero");
      if (lhs == std::numeric_limits<T>::min() && rhs == -1) return op == Binary::Div ? lhs : 0;
      return op == Binary::Div ? lhs / rhs : lhs % rhs;
    case Binary::And: return lhs & rhs;
    case Binary::Or: return lhs | rhs;
    case Binary::Xor: return lhs ^ rhs;
    case Binary::Shl: return static_cast<T>(static_cast<Unsigned>(lhs) << shift);
    case Binary::Shr: return lhs >> shift;
    case Binary::Ushr: return static_cast<T>(static_cast<Unsigned>(lhs) >> shift);
  }
  std::unreachable();
}

template<class T> T Floating(Binary op, T lhs, T rhs) {
  switch (op) {
    case Binary::Add: return lhs + rhs;
    case Binary::Sub: return lhs - rhs;
    case Binary::Mul: return lhs * rhs;
    case Binary::Div: return lhs / rhs;
    case Binary::Rem: return std::fmod(lhs, rhs);
    default: std::unreachable();
  }
}

template<class Int, class Float> Int FloatToInt(Float value) {
  if (std::isnan(value)) return 0;
  if (value >= static_cast<Float>(std::numeric_limits<Int>::max())) return std::numeric_limits<Int>::max();
  if (value <= static_cast<Float>(std::numeric_limits<Int>::min())) return std::numeric_limits<Int>::min();
  return static_cast<Int>(value);
}

template<class T> int Compare(T lhs, T rhs, int nan = 0) {
  if constexpr (std::is_floating_point_v<T>) {
    if (std::isnan(lhs) || std::isnan(rhs)) return nan;
  }
  return (lhs > rhs) - (lhs < rhs);
}

void Unary(ShadowFrame& f, const I& insn) {
  const auto dest = insn.VRegA_12x(), src = insn.VRegB_12x();
  switch (insn.Opcode()) {
    case I::NEG_INT: f.Reg(dest) = Value::Int(SafeSub(0, f.Reg(src).i())); break;
    case I::NOT_INT: f.Reg(dest) = Value::Int(~f.Reg(src).i()); break;
    case I::NEG_LONG: f.SetWide(dest, Value::Long(SafeSub(int64_t{0}, f.Wide(src).j()))); break;
    case I::NOT_LONG: f.SetWide(dest, Value::Long(~f.Wide(src).j())); break;
    case I::NEG_FLOAT: f.Reg(dest) = Value::Float(-f.Reg(src).f()); break;
    case I::NEG_DOUBLE: f.SetWide(dest, Value::Double(-f.Wide(src).d())); break;
    case I::INT_TO_LONG: f.SetWide(dest, Value::Long(f.Reg(src).i())); break;
    case I::INT_TO_FLOAT: f.Reg(dest) = Value::Float(f.Reg(src).i()); break;
    case I::INT_TO_DOUBLE: f.SetWide(dest, Value::Double(f.Reg(src).i())); break;
    case I::LONG_TO_INT: f.Reg(dest) = Value::Int(f.Reg(src).i()); break;
    case I::LONG_TO_FLOAT: f.Reg(dest) = Value::Float(f.Wide(src).j()); break;
    case I::LONG_TO_DOUBLE: f.SetWide(dest, Value::Double(f.Wide(src).j())); break;
    case I::FLOAT_TO_INT: f.Reg(dest) = Value::Int(FloatToInt<int32_t>(f.Reg(src).f())); break;
    case I::FLOAT_TO_LONG: f.SetWide(dest, Value::Long(FloatToInt<int64_t>(f.Reg(src).f()))); break;
    case I::FLOAT_TO_DOUBLE: f.SetWide(dest, Value::Double(f.Reg(src).f())); break;
    case I::DOUBLE_TO_INT: f.Reg(dest) = Value::Int(FloatToInt<int32_t>(f.Wide(src).d())); break;
    case I::DOUBLE_TO_LONG: f.SetWide(dest, Value::Long(FloatToInt<int64_t>(f.Wide(src).d()))); break;
    case I::DOUBLE_TO_FLOAT: f.Reg(dest) = Value::Float(f.Wide(src).d()); break;
    case I::INT_TO_BYTE: f.Reg(dest) = Normalize(f.Reg(src), 'B'); break;
    case I::INT_TO_CHAR: f.Reg(dest) = Normalize(f.Reg(src), 'C'); break;
    case I::INT_TO_SHORT: f.Reg(dest) = Normalize(f.Reg(src), 'S'); break;
    default: std::unreachable();
  }
}

void Arithmetic(Runtime& runtime, ShadowFrame& f, const I& insn) {
  int opcode = insn.Opcode();
  if (opcode >= I::ADD_INT_LIT16) {
    const bool lit8 = opcode >= I::ADD_INT_LIT8;
    const auto op = static_cast<Binary>(opcode - (lit8 ? I::ADD_INT_LIT8 : I::ADD_INT_LIT16));
    int32_t lhs = f.Reg(lit8 ? insn.VRegB_22b() : insn.VRegB_22s()).i();
    int32_t rhs = lit8 ? insn.VRegC_22b() : insn.VRegC_22s();
    if (op == Binary::Sub) std::swap(lhs, rhs);
    f.Reg(lit8 ? insn.VRegA_22b() : insn.VRegA_22s()) = Value::Int(Integral(runtime, op, lhs, rhs));
    return;
  }

  const bool two = opcode >= I::ADD_INT_2ADDR;
  const auto dest = two ? insn.VRegA_12x() : insn.VRegA_23x();
  const auto left = two ? dest : insn.VRegB_23x();
  const auto right = two ? insn.VRegB_12x() : insn.VRegC_23x();
  if (two) opcode -= I::ADD_INT_2ADDR - I::ADD_INT;

  if (opcode < I::ADD_LONG) {
    const auto op = static_cast<Binary>(opcode - I::ADD_INT);
    f.Reg(dest) = Value::Int(Integral(runtime, op, f.Reg(left).i(), f.Reg(right).i()));
  } else if (opcode < I::ADD_FLOAT) {
    const auto op = static_cast<Binary>(opcode - I::ADD_LONG);
    const int64_t rhs = op >= Binary::Shl ? f.Reg(right).i() : f.Wide(right).j();
    f.SetWide(dest, Value::Long(Integral(runtime, op, f.Wide(left).j(), rhs)));
  } else if (opcode < I::ADD_DOUBLE) {
    f.Reg(dest) = Value::Float(Floating(static_cast<Binary>(opcode - I::ADD_FLOAT),
                                      f.Reg(left).f(), f.Reg(right).f()));
  } else {
    f.SetWide(dest, Value::Double(Floating(static_cast<Binary>(opcode - I::ADD_DOUBLE),
                                         f.Wide(left).d(), f.Wide(right).d())));
  }
}

bool Branch(I::Code op, Value lhs, Value rhs) {
  if (op >= I::IF_EQZ) op = static_cast<I::Code>(op - I::IF_EQZ + I::IF_EQ);
  switch (op) {
    case I::IF_EQ: return lhs.ref() == rhs.ref() && lhs.i() == rhs.i();
    case I::IF_NE: return lhs.ref() != rhs.ref() || lhs.i() != rhs.i();
    case I::IF_LT: return lhs.i() < rhs.i();
    case I::IF_GE: return lhs.i() >= rhs.i();
    case I::IF_GT: return lhs.i() > rhs.i();
    case I::IF_LE: return lhs.i() <= rhs.i();
    default: std::unreachable();
  }
}

size_t CodeWidth(const art::CodeItemDataAccessor& code, uint32_t pc) {
  const auto& instruction = code.InstructionAt(pc);
  const size_t remaining = code.InsnsSizeInCodeUnits() - pc;
  switch (instruction.Fetch16(0)) {
    case I::kPackedSwitchSignature:
    case I::kSparseSwitchSignature:
      if (remaining < 2) return 0;
      break;
    case I::kArrayDataSignature: {
      if (remaining < 4) return 0;
      const uint32_t count = instruction.Fetch16(2) | (uint32_t{instruction.Fetch16(3)} << 16);
      const uint64_t bytes = uint64_t{count} * instruction.Fetch16(1);
      if (bytes >= UINT32_MAX || (bytes + 1) / 2 > remaining - 4) return 0;
      break;
    }
  }
  const size_t width = instruction.SizeInCodeUnits();
  return width <= remaining ? width : 0;
}

const I& PayloadAt(Runtime& runtime, const art::CodeItemDataAccessor& code, uint32_t pc, uint16_t signature) {
  if (pc >= code.InsnsSizeInCodeUnits() || (pc & 1) != 0 || code.Insns()[pc] != signature || !CodeWidth(code, pc)) {
    runtime.Fail("Ljava/lang/VerifyError;", "Invalid DEX payload");
  }
  return code.InstructionAt(pc);
}

int32_t SwitchOffset(const I& table, I::Code op, int32_t key) {
  // Offsets in ART's payload structures are relative to the switch instruction.
  if (op == I::PACKED_SWITCH) {
    const auto& payload = *reinterpret_cast<const I::PackedSwitchPayload*>(&table);
    const int64_t index = static_cast<int64_t>(key) - payload.first_key;
    if (index >= 0 && index < payload.case_count) return payload.targets[index];
  } else {
    const auto& payload = *reinterpret_cast<const I::SparseSwitchPayload*>(&table);
    const int32_t* keys = payload.GetKeys();
    const int32_t* end = keys + payload.case_count;
    const int32_t* match = std::lower_bound(keys, end, key);
    if (match != end && *match == key) return payload.GetTargets()[match - keys];
  }
  return I::SizeInCodeUnits(I::k31t);
}

void FillArray(Runtime& runtime, Object& array, const I& table) {
  const auto& payload = *reinterpret_cast<const I::ArrayDataPayload*>(&table);
  if (!array.type->IsPrimitiveArray()) {
    runtime.Fail("Ljava/lang/VerifyError;", "Array payload requires a primitive array");
  }
  const auto width = size_t{1} << array.type->primitive_array_shift;
  if (width != payload.element_width) runtime.Fail("Ljava/lang/VerifyError;", "Array payload width");
  if (payload.element_count > array.ArrayLength()) runtime.Fail("Ljava/lang/ArrayIndexOutOfBoundsException;");
  static_assert(std::endian::native == std::endian::little);
  runtime.WritePrimitiveArray(array, 0, {payload.data, payload.element_count * width});
}

bool IsInvoke(uint8_t opcode) {
  return (opcode >= I::INVOKE_VIRTUAL && opcode <= I::INVOKE_INTERFACE) ||
         (opcode >= I::INVOKE_VIRTUAL_RANGE && opcode <= I::INVOKE_INTERFACE_RANGE);
}

bool IsMemberAccess(uint8_t opcode) {
  return (opcode >= I::CONST_STRING && opcode <= I::CONST_CLASS) ||
         (opcode >= I::CHECK_CAST && opcode <= I::INSTANCE_OF) ||
         (opcode >= I::NEW_INSTANCE && opcode <= I::FILLED_NEW_ARRAY_RANGE) ||
         (opcode >= I::IGET && opcode <= I::SPUT_SHORT);
}

[[gnu::noinline]] Method* ResolveInvoke(Runtime& runtime, const Method& caller, const I& insn,
                                       I::Code op, Object* receiver, InvokeCache* cache) {
  const bool is_static = op == I::INVOKE_STATIC;
  Class* owner = cache ? cache->owner : nullptr;
  Method* target = cache ? cache->declaration : nullptr;
  if (!target) {
    const bool range = insn.Opcode() >= I::INVOKE_VIRTUAL_RANGE;
    const auto& dex = *caller.owner->dex;
    const auto index = range ? insn.VRegB_3rc() : insn.VRegB_35c();
    if (index >= dex.NumMethodIds()) runtime.Fail("Ljava/lang/VerifyError;", "Bad DEX method index");
    const auto& id = dex.GetMethodId(index);
    owner = &runtime.linker.Resolve(dex.GetMethodDeclaringClassDescriptorView(id));
    target = &runtime.linker.FindMethod(*owner, dex.GetMethodNameView(id),
                                        dex.GetMethodSignature(id).ToString(), is_static,
                                        /*dex_direct_invoke=*/op == I::INVOKE_DIRECT);
    if (cache) {
      cache->owner = owner;
      cache->declaration = target;
    }
  }
  if (receiver && !runtime.linker.IsAssignable(*owner, *receiver->type)) {
    runtime.Fail("Ljava/lang/IncompatibleClassChangeError;", target->QualifiedName());
  }
  if (op == I::INVOKE_VIRTUAL || op == I::INVOKE_INTERFACE) {
    target = &runtime.linker.VirtualMethod(*receiver->type, *target);
  } else if (op == I::INVOKE_SUPER && !owner->IsInterface()) {
    if (!caller.owner->super) runtime.Fail("Ljava/lang/NoSuchMethodError;", target->QualifiedName());
    target = &runtime.linker.VirtualMethod(*caller.owner->super, *target);
  }
  if (cache && receiver) {
    cache->receivers[cache->replacement++ % cache->receivers.size()] = {receiver->type, target};
  }
  return target;
}

void RememberExecutorSubmission(Object* executor, Object* command) {
  if (!command) return;
  auto* pool = executor->type;
  while (pool && pool->descriptor != "Ljava/util/concurrent/ThreadPoolExecutor;") pool = pool->super;
  if (!pool) return;
  auto* future = command->type;
  while (future && future->descriptor != "Ljava/util/concurrent/FutureTask;") future = future->super;
  if (!future) return;
  const auto state = future->fields.find(MemberKey("state", "I"));
  const auto dependency = future->fields.find(MemberKey("embeddedExecutor", "Ljava/lang/ref/WeakReference;"));
  const auto reference = pool->fields.find(MemberKey("embeddedSelf", "Ljava/lang/ref/WeakReference;"));
  if (state != future->fields.end() && !command->fields[state->second.slot].i() &&
      dependency != future->fields.end() && reference != pool->fields.end()) {
    command->SetField(dependency->second.slot, executor->fields[reference->second.slot]);
  }
}

Value InvokeInstruction(Runtime& runtime, ShadowFrame& f, const Method& caller, const I& insn,
                        uint8_t opcode, const InvokeRegisters& registers, InvokeCache* cache) {
  if (!registers.range && registers.size() > I::kMaxVarArgRegs) {
    runtime.Fail("Ljava/lang/VerifyError;", "Invalid invoke argument count");
  }
  const auto op = static_cast<I::Code>(opcode - (registers.range ? I::INVOKE_VIRTUAL_RANGE - I::INVOKE_VIRTUAL : 0));
  Object* receiver = nullptr;
  if (op != I::INVOKE_STATIC) {
    if (registers.size() == 0) runtime.Fail("Ljava/lang/VerifyError;", "Missing receiver");
    receiver = &runtime.NonNull(f.Reg(registers[0]).ref());
  }
  Method* target = nullptr;
  if (cache && cache->declaration) {
    if (!receiver) {
      target = cache->declaration;
    } else {
      for (const auto& entry : cache->receivers) {
        if (entry.receiver == receiver->type) {
          target = entry.target;
          break;
        }
      }
    }
  }
  if (!target) target = ResolveInvoke(runtime, caller, insn, op, receiver, cache);
  const size_t count = target->shorty.size() - 1;
  size_t pos = receiver ? 1 : 0;
  if (count == 0 && pos == registers.size()) return runtime.Invoke<true>(*target, receiver, {});
  if (count == 1 && pos + 1 == registers.size() && !IsWide(target->shorty[1])) {
    const std::array arg{f.Read(registers[pos], target->shorty[1])};
    // Executor overrides can wrap a FutureTask before the upstream pool sees
    // it. Keep the original task's dependency for a cooperative get() wait.
    if (receiver && target->name == "execute" && target->signature == "(Ljava/lang/Runnable;)V" &&
        target->owner->descriptor != "Ljava/util/concurrent/ThreadPoolExecutor;")
      RememberExecutorSubmission(receiver, arg[0].ref());
    return runtime.Invoke<true>(*target, receiver, arg);
  }
  const auto invoke = [&](std::span<Value> args) {
    for (size_t i = 0; i < args.size(); ++i) {
      const char type = target->shorty[i + 1];
      const size_t words = IsWide(type) ? 2 : 1;
      if (pos + words > registers.size() || (words == 2 && registers[pos + 1] != registers[pos] + 1)) {
        runtime.Fail("Ljava/lang/VerifyError;", "Invalid invoke registers for " + target->QualifiedName());
      }
      args[i] = f.Read(registers[pos], type);
      pos += words;
    }
    if (pos != registers.size()) runtime.Fail("Ljava/lang/VerifyError;", "Excess invoke registers");
    return runtime.Invoke<true>(*target, receiver, args);
  };
  if (count <= I::kMaxVarArgRegs) {
    std::array<Value, I::kMaxVarArgRegs> args;
    return invoke(std::span(args).first(count));
  }
  std::vector<Value> args(count);
  return invoke(args);
}

[[gnu::noinline]] Field* ResolveField(Runtime& runtime, const art::DexFile& dex, uint16_t index,
                                     bool is_static, MemberCache* cache) {
  if (index >= dex.NumFieldIds()) runtime.Fail("Ljava/lang/VerifyError;", "Bad DEX field index");
  const auto& id = dex.GetFieldId(index);
  Class& owner = runtime.linker.Resolve(dex.GetFieldDeclaringClassDescriptorView(id));
  auto* field = &runtime.linker.FindField(owner, dex.GetFieldNameView(id), dex.GetFieldTypeDescriptorView(id),
                                        is_static, /*expose_static=*/false);
  if (cache) cache->resolved = field;
  return field;
}

template<bool is_static>
void FieldInstruction(Runtime& runtime, ShadowFrame& f, const art::DexFile& dex, const I& insn,
                      uint8_t op, MemberCache* cache) {
  const bool is_put = is_static ? op >= I::SPUT : op >= I::IPUT;
  const auto reg = is_static ? insn.VRegA_21c() : insn.VRegA_22c();
  Field* resolved = cache ? static_cast<Field*>(cache->resolved) : nullptr;
  if (!resolved) {
    const auto index = is_static ? insn.VRegB_21c() : insn.VRegC_22c();
    resolved = ResolveField(runtime, dex, index, is_static, cache);
  }
  Field& field = *resolved;
  if constexpr (is_static) {
    if (field.owner->init_state != InitState::Initialized) runtime.linker.Initialize(*field.owner);
    if (is_put) runtime.linker.StoreStatic(field, f.Read(reg, field.value_type));
    else f.Write(reg, field.value, field.value_type);
  } else {
    Object& object = runtime.NonNull(f.Reg(insn.VRegB_22c()).ref());
    if (field.owner != object.type && field.owner != object.type->super &&
        (!cache || cache->receiver != object.type)) {
      if (!runtime.linker.IsAssignable(*field.owner, *object.type)) {
        runtime.Fail("Ljava/lang/IncompatibleClassChangeError;", field.name);
      }
      if (cache) cache->receiver = object.type;
    }
    if (is_put) object.SetField(field.slot, f.Read(reg, field.value_type));
    else f.Write(reg, object.fields[field.slot], field.value_type);
  }
}

void ArrayInstruction(Runtime& runtime, ShadowFrame& f, const I& insn, uint8_t op) {
  Object& array = runtime.NonNull(f.Reg(insn.VRegB_23x()).ref());
  const auto index = f.Reg(insn.VRegC_23x()).i();
  if (!array.type->IsArray()) runtime.Fail("Ljava/lang/VerifyError;", "Expected an array");
  const char component = array.type->component->kind;
  if (op >= I::APUT) {
    runtime.StoreArrayElement(array, index, f.Read(insn.VRegA_23x(), component));
  } else {
    const Value value = static_cast<size_t>(index) < array.ArrayLength() && array.HasArrayData()
        ? array.GetArrayElement(index) : runtime.ArrayElement(array, index);
    f.Write(insn.VRegA_23x(), value, component);
  }
}

bool HasMoveResultAt(const art::CodeItemDataAccessor& code, uint32_t next) {
  if (next >= code.InsnsSizeInCodeUnits()) return false;
  const uint8_t opcode = static_cast<uint8_t>(code.Insns()[next]);
  return opcode >= I::MOVE_RESULT && opcode <= I::MOVE_RESULT_OBJECT;
}

Class& ResolveType(Runtime& runtime, const art::DexFile& dex, uint16_t index, MemberCache* member) {
  if (member && member->resolved) return *static_cast<Class*>(member->resolved);
  if (index >= dex.NumTypeIds()) runtime.Fail("Ljava/lang/VerifyError;", "Bad DEX type index");
  Class& cls = runtime.linker.Resolve(dex.GetTypeDescriptorView(art::dex::TypeIndex(index)));
  if (member) member->resolved = &cls;
  return cls;
}

Value ResolveString(Runtime& runtime, const art::DexFile& dex, uint32_t index, MemberCache* member) {
  if (member && member->resolved) return Value::Ref(static_cast<Object*>(member->resolved));
  if (index >= dex.NumStringIds()) runtime.Fail("Ljava/lang/VerifyError;", "Bad DEX string index");
  Object* result = runtime.InternLiteral(DecodeUtf8(dex.GetStringData(art::dex::StringIndex(index))));
  if (member) member->resolved = result;
  return Value::Ref(result);
}

void ExecuteObjectInstruction(Runtime& runtime, ShadowFrame& f, const art::DexFile& dex,
                              const art::CodeItemDataAccessor& code, uint32_t pc, const I& insn,
                              MemberCache* member) {
  switch (insn.Opcode()) {
    case I::CONST_STRING: f.Reg(insn.VRegA_21c()) = ResolveString(runtime, dex, insn.VRegB_21c(), member); break;
    case I::CONST_STRING_JUMBO: f.Reg(insn.VRegA_31c()) = ResolveString(runtime, dex, insn.VRegB_31c(), member); break;
    case I::CONST_CLASS: f.Reg(insn.VRegA_21c()) = Value::Ref(runtime.ClassObject(ResolveType(runtime, dex, insn.VRegB_21c(), member))); break;

    case I::MONITOR_ENTER: f.EnterMonitor(runtime.NonNull(f.Reg(insn.VRegA_11x()).ref())); break;
    case I::MONITOR_EXIT: f.ExitMonitor(runtime.NonNull(f.Reg(insn.VRegA_11x()).ref())); break;
    case I::CHECK_CAST: {
      Class& target = ResolveType(runtime, dex, insn.VRegB_21c(), member);
      Object* object = f.Reg(insn.VRegA_21c()).ref();
      if (object && !runtime.linker.IsAssignable(target, *object->type)) {
        runtime.Fail("Ljava/lang/ClassCastException;", object->type->descriptor + " cannot be cast to " + target.descriptor);
      }
      break;
    }
    case I::INSTANCE_OF: {
      Class& target = ResolveType(runtime, dex, insn.VRegC_22c(), member);
      Object* object = f.Reg(insn.VRegB_22c()).ref();
      f.Reg(insn.VRegA_22c()) = Value::Int(object && runtime.linker.IsAssignable(target, *object->type));
      break;
    }
    case I::ARRAY_LENGTH: {
      Object& array = runtime.NonNull(f.Reg(insn.VRegB_12x()).ref());
      if (!array.type->IsArray()) runtime.Fail("Ljava/lang/VerifyError;", "Expected an array");
      f.Reg(insn.VRegA_12x()) = Value::Int(array.ArrayLength());
      break;
    }
    case I::NEW_INSTANCE: {
      Class& cls = ResolveType(runtime, dex, insn.VRegB_21c(), member);
      if (cls.IsArray() || cls.IsPrimitive() || (cls.flags & (art::kAccAbstract | art::kAccInterface))) {
        runtime.Fail("Ljava/lang/InstantiationError;", cls.descriptor);
      }
      runtime.linker.Initialize(cls);
      f.Reg(insn.VRegA_21c()) = Value::Ref(runtime.heap.Allocate(runtime, cls));
      break;
    }
    case I::NEW_ARRAY:
      f.Reg(insn.VRegA_22c()) = Value::Ref(runtime.NewArray(ResolveType(runtime, dex, insn.VRegC_22c(), member), f.Reg(insn.VRegB_22c()).i()));
      break;
    case I::FILLED_NEW_ARRAY:
    case I::FILLED_NEW_ARRAY_RANGE: {
      const bool range = insn.Opcode() == I::FILLED_NEW_ARRAY_RANGE;
      const InvokeRegisters registers(insn, range);
      if (!range && registers.size() > I::kMaxVarArgRegs) runtime.Fail("Ljava/lang/VerifyError;", "Invalid filled array count");
      RootScope roots(runtime);
      auto* array = roots.Hold(runtime.NewArray(
          ResolveType(runtime, dex, range ? insn.VRegB_3rc() : insn.VRegB_35c(), member), registers.size()));
      f.Result() = Value::Ref(array);
      const char component = array->type->component->descriptor.front();
      if (IsWide(component)) runtime.Fail("Ljava/lang/VerifyError;", "Wide filled-new-array component");
      for (size_t i = 0; i < registers.size(); ++i) runtime.StoreArrayElement(*array, i, f.Read(registers[i], component));
      if (!HasMoveResultAt(code, pc + insn.SizeInCodeUnits())) f.Result() = {};
      break;
    }
    case I::FILL_ARRAY_DATA:
      FillArray(runtime, runtime.NonNull(f.Reg(insn.VRegA_31t()).ref()),
                PayloadAt(runtime, code, pc + insn.VRegB_31t(), I::kArrayDataSignature));
      break;
    case I::THROW: runtime.SetDexException(f.Reg(insn.VRegA_11x()).ref()); break;
    default: std::unreachable();
  }
}

InvokeCache* CachedInvoke(Runtime& runtime, MethodCodeCache& cache, uint32_t pc) {
  if (!runtime.inline_caches) return nullptr;
  return &cache.invokes[cache.site_indices[pc]];
}

void ExecuteInvoke(Runtime& runtime, ShadowFrame& frame, Method& method, const I& insn,
                   uint32_t pc, InvokeCache* site) {
  const auto op = insn.Opcode();
  const auto result = site
      ? InvokeInstruction(runtime, frame, method, insn, op, site->operands, site)
      : InvokeInstruction(runtime, frame, method, insn, op, InvokeRegisters(insn, op >= I::INVOKE_VIRTUAL_RANGE),
                          nullptr);
  const bool moves_result = site ? site->moves_result
                                 : HasMoveResultAt(method.code_cache->code, pc + insn.SizeInCodeUnits());
  if (moves_result) frame.Result() = result;
}

}  // namespace

void ExecuteDexOperation(Runtime& runtime, ShadowFrame& frame, Method& method, uint32_t pc) {
  auto& cache = *method.code_cache;
  const auto& dex = *method.owner->dex;
  const auto& insn = cache.code.InstructionAt(pc);
  const auto op = insn.Opcode();
  auto* member = runtime.inline_caches && IsMemberAccess(op) ? &cache.members[cache.site_indices[pc]] : nullptr;
  switch (op) {
    case I::CONST_STRING ... I::THROW:
      ExecuteObjectInstruction(runtime, frame, dex, cache.code, pc, insn, member);
      break;
    case I::AGET ... I::APUT_SHORT: ArrayInstruction(runtime, frame, insn, op); break;
    case I::IGET ... I::IPUT_SHORT: FieldInstruction<false>(runtime, frame, dex, insn, op, member); break;
    case I::SGET ... I::SPUT_SHORT: FieldInstruction<true>(runtime, frame, dex, insn, op, member); break;
    default: std::unreachable();
  }
}

void ExecuteDexInvoke(Runtime& runtime, ShadowFrame& frame, Method& method, uint32_t pc) {
  auto& cache = *method.code_cache;
  ExecuteInvoke(runtime, frame, method, cache.code.InstructionAt(pc), pc, CachedInvoke(runtime, cache, pc));
}

bool FindDexHandler(Runtime& runtime, ShadowFrame& f, const art::DexFile& dex,
                 const art::CodeItemDataAccessor& code, uint32_t& pc) {
  const art::dex::TryItem* item = code.TriesSize() ? code.FindTryItem(pc) : nullptr;
  if (!item) return false;
  for (art::CatchHandlerIterator handler(code, *item); handler.HasNext(); handler.Next()) {
    const auto type = handler.GetHandlerTypeIndex();
    if (!type.IsValid() || runtime.linker.IsAssignable(runtime.linker.Resolve(dex.GetTypeDescriptorView(type)),
                                                       *runtime.exception->type)) {
      pc = handler.GetHandlerAddress();
      if (pc < code.InsnsSizeInCodeUnits() && code.InstructionAt(pc).Opcode() == I::MOVE_EXCEPTION) {
        f.Caught() = Value::Ref(runtime.exception);
      }
      runtime.exception = nullptr;
      return true;
    }
  }
  return false;
}

namespace {

// Match a read-only char[] scan using a bound, a register match, and two
// constant matches. The uncommon paths stay in the interpreter.
std::optional<MethodCodeCache::CharArrayScan> MatchCharArrayScan(const MethodCodeCache& cache,
                                                               uint32_t backedge, int32_t offset) {
  if (offset >= -1 || int64_t(backedge) + offset < 0) return std::nullopt;
  const auto& code = cache.code;
  const auto at = [&](int64_t pc, I::Code op) -> const I* {
    if (pc < 0 || pc >= backedge || !cache.instruction_widths[pc]) return nullptr;
    const auto& instruction = code.InstructionAt(pc);
    return instruction.Opcode() == op ? &instruction : nullptr;
  };
  const auto* step = at(backedge - 1, I::MOVE);
  if (!step) return std::nullopt;
  const uint32_t head = backedge + offset;
  uint32_t cursor = head;
  while (at(cursor, I::CONST_4) || at(cursor, I::CONST_16)) cursor += cache.instruction_widths[cursor];
  const auto* check = at(cursor, I::IF_GE);
  const auto* advance = at(cursor + 2, I::ADD_INT_LIT8);
  const auto* load = at(cursor + 4, I::AGET_CHAR);
  const auto* compare = at(cursor + 6, I::IF_NE);
  if (!check || !advance || !load || !compare || compare->VRegC_22t() <= 0) return std::nullopt;

  const unsigned index = check->VRegA_22t(), limit = check->VRegB_22t();
  const unsigned next = step->VRegB_12x(), array = load->VRegB_23x(), match = compare->VRegB_22t();
  if (step->VRegA_12x() != index || advance->VRegA_22b() != next || advance->VRegB_22b() != index ||
      advance->VRegC_22b() != 1 || load->VRegA_23x() != index || load->VRegC_23x() != index ||
      compare->VRegA_22t() != index) return std::nullopt;

  std::array inputs{index, limit, next, array, match};
  std::ranges::sort(inputs);
  if (std::ranges::adjacent_find(inputs) != inputs.end()) return std::nullopt;
  for (uint32_t pc = head; pc != cursor; pc += cache.instruction_widths[pc]) {
    if (std::ranges::binary_search(inputs, code.InstructionAt(pc).VRegA())) return std::nullopt;
  }

  const auto constant_compare = [&](uint32_t pc) -> const I* {
    const auto* value = at(pc, I::CONST_16);
    const auto* branch = at(pc + 2, I::IF_NE);
    if (!value || !branch || branch->VRegC_22t() <= 0 ||
        std::ranges::binary_search(inputs, value->VRegA_21s()) ||
        branch->VRegA_22t() != index || branch->VRegB_22t() != value->VRegA_21s()) return nullptr;
    return branch;
  };
  const auto second = cursor + 6 + compare->VRegC_22t();
  const auto* second_branch = constant_compare(second);
  if (!second_branch) return std::nullopt;
  const auto third = second + 2 + second_branch->VRegC_22t();
  const auto* third_branch = constant_compare(third);
  if (!third_branch || third + 2 + third_branch->VRegC_22t() != backedge - 1) return std::nullopt;
  return MethodCodeCache::CharArrayScan{backedge, index, limit, array, match,
      code.InstructionAt(second).VRegB_21s(), code.InstructionAt(third).VRegB_21s()};
}

void AdvanceCharArrayScan(ShadowFrame& frame, const MethodCodeCache::CharArrayScan& scan) {
  const auto start = frame.Reg(scan.index).i();
  const auto limit = frame.Reg(scan.limit).i();
  const auto* array = frame.Reg(scan.array).ref();
  if (start < 0 || limit <= start || limit - start < 16 || !array ||
      array->type->descriptor != "[C" || !array->HasArrayData() ||
      static_cast<size_t>(limit) > array->ArrayLength()) return;
  const auto match = frame.Reg(scan.match).i();
  const auto begin = array->CharArrayData() + start;
  const auto end = array->CharArrayData() + std::min<int64_t>(limit, int64_t(start) + 1024);
  const auto found = std::find_if(begin, end, [&](char16_t ch) {
    return ch == match || ch == scan.second || ch == scan.third;
  });
  // Execute the final ordinary iteration so its registers remain visible to
  // the next branch, including when the scan reaches the buffer limit.
  if (found > begin + 1) frame.Reg(scan.index) = Value::Int(start + (found - begin) - 1);
}

}  // namespace

MethodCodeCache::MethodCodeCache(const art::DexFile& dex, const art::dex::CodeItem* item)
    : code(dex, item) {}

void MethodCodeCache::VerifyRegisters(Runtime& runtime, const Method& method) {
  normalizes_text = method.name == "normalize" && method.owner->descriptor == "Ljava/text/Normalizer;" &&
      method.signature == "(Ljava/lang/CharSequence;Ljava/text/Normalizer$Form;)Ljava/lang/String;";
  size_t input_slots = !method.IsStatic();
  for (char type : std::string_view(method.shorty).substr(1)) input_slots += IsWide(type) ? 2 : 1;
  const uint32_t registers = code.RegistersSize();
  if (input_slots != code.InsSize() || input_slots > registers) {
    runtime.Fail("Ljava/lang/VerifyError;", "Invalid code item arguments");
  }

  const auto check = [&](uint32_t reg, bool wide) {
    if (reg >= registers || (wide && reg + 1 >= registers)) {
      runtime.Fail("Ljava/lang/VerifyError;", "Invalid DEX register");
    }
  };
  instruction_widths.resize(code.InsnsSizeInCodeUnits());
  for (uint32_t pc = 0; pc < code.InsnsSizeInCodeUnits();) {
    const I& insn = code.InstructionAt(pc);
    const size_t width = CodeWidth(code, pc);
    if (!width) runtime.Fail("Ljava/lang/VerifyError;", "Truncated DEX instruction");
    const auto op = insn.Opcode();
    if (op != I::NOP || insn.Fetch16(0) == 0) {
      const auto flags = I::VerifyFlagsOf(op);
      if (flags & (I::kVerifyRegA | I::kVerifyRegAWide)) check(insn.VRegA(), flags & I::kVerifyRegAWide);
      if (flags & (I::kVerifyRegB | I::kVerifyRegBWide)) check(insn.VRegB(), flags & I::kVerifyRegBWide);
      if (flags & (I::kVerifyRegC | I::kVerifyRegCWide)) check(insn.VRegC(), flags & I::kVerifyRegCWide);
      if (flags & (I::kVerifyVarArg | I::kVerifyVarArgNonZero |
                   I::kVerifyVarArgRange | I::kVerifyVarArgRangeNonZero)) {
        const auto format = I::FormatOf(op);
        const InvokeRegisters operands(insn, format == I::k3rc || format == I::k4rcc);
        if (!operands.range && operands.size() > I::kMaxVarArgRegs) {
          runtime.Fail("Ljava/lang/VerifyError;", "Invalid DEX argument count");
        }
        for (size_t i = 0; i < operands.size(); ++i) check(operands[i], false);
      }
      instruction_widths[pc] = width;
    }
    pc += width;
  }
}

void MethodCodeCache::PrepareSites() {
  // The code-unit table holds offsets into the two compact site arrays.
  if (sites_prepared) return;
  members.clear();
  invokes.clear();
  char_array_scans.clear();
  std::vector<uint32_t> indices;
  for (uint32_t pc = 0; pc < code.InsnsSizeInCodeUnits();) {
    const I& instruction = code.InstructionAt(pc);
    const size_t width = CodeWidth(code, pc);
    if (!width) break;
    const auto op = instruction.Opcode();
    if (op == I::GOTO) {
      if (auto scan = MatchCharArrayScan(*this, pc, instruction.VRegA_10t()))
        char_array_scans.push_back(*scan);
    }
    const bool invoke = IsInvoke(op);
    if (invoke || IsMemberAccess(op)) {
      if (indices.empty()) indices.resize(code.InsnsSizeInCodeUnits(), UINT32_MAX);
      if (invoke) {
        indices[pc] = invokes.size();
        invokes.emplace_back(InvokeRegisters(instruction, op >= I::INVOKE_VIRTUAL_RANGE),
                             HasMoveResultAt(code, pc + width));
      } else {
        indices[pc] = members.size();
        members.emplace_back();
      }
    }
    pc += width;
  }
  site_indices = std::move(indices);
  sites_prepared = true;
}

static BootProfile::Phase InterpreterPhase(const Method& method) {
  const auto* profile = BootProfile::active;
  if (!profile) return BootProfile::Java;
  if (method.name == "attachBaseContext" || method.name == "onCreate") {
    for (const auto* cls = method.owner; cls; cls = cls->super) {
      if (cls->descriptor == "Landroid/app/Application;") {
        return method.name == "onCreate" ? BootProfile::ApplicationCreate : BootProfile::AttachBaseContext;
      }
    }
  }
  if (method.name == "installEmbeddedProviders" &&
      method.owner->descriptor == "Landroid/content/pm/PackageManager;") return BootProfile::Providers;
  if ((method.name == "performCreate" || method.name == "performStart" || method.name == "performResume") &&
      method.owner->descriptor == "Landroid/app/Activity;") return BootProfile::ActivityLifecycle;
  // Java can be entered again by a native JNI callback.
  return profile->phase == BootProfile::Dbt ? BootProfile::Java : profile->phase;
}

[[gnu::noinline]] Value Runtime::InterpretProfiled(Method& method, Object* receiver, std::span<const Value> args,
                                                  std::span<const SuspendedFrame> suspended) {
  const BootProfile::Scope phase(InterpreterPhase(method));
  return InterpretCode(method, receiver, args, suspended);
}

MethodCodeCache& Runtime::GetCodeCache(Method& method) {
  if (!method.code_cache) {
    auto cache = std::make_unique<MethodCodeCache>(*method.owner->dex, method.code);
    cache->VerifyRegisters(*this, method);
    method.code_cache = std::move(cache);
  }
  return *method.code_cache;
}

Object* AsciiNormalizedText(const Runtime& runtime, const MethodCodeCache& cache, std::span<const Value> args) {
  // ASCII is normalized in every Unicode form. Certificate verification
  // canonicalizes these names repeatedly on an I/O thread.
  if (cache.normalizes_text && args[0].ref() && args[0].ref()->type == runtime.string_class &&
      args[1].ref() && std::ranges::all_of(args[0].ref()->text, [](char16_t unit) { return unit <= 0x7f; })) {
    return args[0].ref();
  }
  return nullptr;
}

Value Runtime::InterpretCode(Method& method, Object* receiver, std::span<const Value> args,
                             std::span<const SuspendedFrame> suspended) {
  const auto& cache = GetCodeCache(method);
  if (suspended.empty()) {
    if (auto* normalized = AsciiNormalizedText(*this, cache, args)) return Value::Ref(normalized);
  }
  ShadowFrame frame(*this, cache.code.RegistersSize(), *method.owner);
  uint32_t pc = 0;
  if (suspended.empty()) {
    frame.Initialize(method, receiver, args);
  } else {
    pc = suspended.front().dex_pc;
    frame.Restore(suspended.front().slots);
    for (Value monitor : suspended.front().monitors) {
      frame.RestoreMonitor(*monitor.ref(), active_worker && active_worker->acquire == monitor.ref());
    }
  }
  ScopedDexTrace trace(*this, method, frame, pc);
  return InterpretFrame(method, frame, pc, suspended);
}

Value Runtime::InterpretFrame(Method& method, ShadowFrame& f, uint32_t& pc,
                              std::span<const SuspendedFrame> suspended, bool entry_checkpoint) {
  const auto& dex = *method.owner->dex;
  auto& cache = *method.code_cache;
  const auto& code = cache.code;
  const uint32_t* indices = nullptr;
  if (inline_caches) {
    if (!cache.sites_prepared) cache.PrepareSites();
    if (!cache.site_indices.empty()) indices = cache.site_indices.data();
  }
  const auto member = [&]() -> MemberCache* {
    if (!indices) return nullptr;
    if (indices[pc] == UINT32_MAX) Fail("Ljava/lang/VerifyError;", "Invalid member instruction");
    return &cache.members[indices[pc]];
  };
  const uint16_t* insns = code.Insns();
  const uint32_t size = code.InsnsSizeInCodeUnits();
  const uint8_t* widths = cache.instruction_widths.data();
  const bool bounded = HasForegroundBudget();
  constexpr unsigned checkpoint_mask = 0xff;
#ifdef __EMSCRIPTEN__
  const bool count_hot_backedges = UsesDexWasmJit() && !method.jit_attempted;
#endif
  const auto checkpoint = [&] {
    if (!bounded || (++worker_checkpoints & checkpoint_mask) != 0) return false;
    CheckForegroundBudget();
    return dex_exit != DexExit::Returned;
  };
  const auto branch_target = [&](int32_t offset) {
    if (offset <= 0) {
#ifdef __EMSCRIPTEN__
      if (count_hot_backedges && !method.jit_attempted && ++method.jit_backedges == 64) {
        method.jit_backedges = 0;
        ++method.jit_loop_credit;
        if (ShouldPromoteDex(method, method.stats.invocations)) PromoteDexWasm(method);
      }
#endif
      if (checkpoint()) return UINT32_MAX;
    }
    return pc + offset;
  };
  for (;;) {
    try {
      if (!suspended.empty()) {
        const auto caller = std::exchange(suspended, {});
        if (caller.size() > 1 || !caller.front().repeat_instruction) {
          const auto result = ResumeSuspendedLoop(caller.subspan(1), /*dex_caller=*/true);
          if (dex_exit == DexExit::Exception) goto handle_exception;
          if (dex_exit != DexExit::Returned) return {};
          if (!caller.front().repeat_after_child) {
            pc += widths[pc];
            if (HasMoveResultAt(code, pc)) f.Result() = result;
          }
        }
      }
      if (entry_checkpoint && checkpoint()) return {};
      for (;;) {
        if (pc >= size || widths[pc] == 0) {
          if (dex_exit != DexExit::Returned) return {};
          Fail("Ljava/lang/VerifyError;", "Invalid DEX instruction address");
        }
        const uint16_t* address = insns + pc;
        const uint8_t op = static_cast<uint8_t>(*address);
        const I& insn = *I::At(address);
        executed_opcodes[op] = 1;
        uint32_t next = pc + widths[pc];
        switch (op) {
          case I::NOP: break;
          case I::MOVE: f.Write(insn.VRegA_12x(), f.Reg(insn.VRegB_12x()), 'I'); break;
          case I::MOVE_FROM16: f.Write(insn.VRegA_22x(), f.Reg(insn.VRegB_22x()), 'I'); break;
          case I::MOVE_16: f.Write(insn.VRegA_32x(), f.Reg(insn.VRegB_32x()), 'I'); break;
          case I::MOVE_WIDE: f.SetWide(insn.VRegA_12x(), f.Wide(insn.VRegB_12x())); break;
          case I::MOVE_WIDE_FROM16: f.SetWide(insn.VRegA_22x(), f.Wide(insn.VRegB_22x())); break;
          case I::MOVE_WIDE_16: f.SetWide(insn.VRegA_32x(), f.Wide(insn.VRegB_32x())); break;
          case I::MOVE_OBJECT: f.Write(insn.VRegA_12x(), f.Reg(insn.VRegB_12x()), 'L'); break;
          case I::MOVE_OBJECT_FROM16: f.Write(insn.VRegA_22x(), f.Reg(insn.VRegB_22x()), 'L'); break;
          case I::MOVE_OBJECT_16: f.Write(insn.VRegA_32x(), f.Reg(insn.VRegB_32x()), 'L'); break;
          case I::MOVE_RESULT: f.Write(insn.VRegA_11x(), f.Result(), 'I'); f.Result() = {}; break;
          case I::MOVE_RESULT_WIDE: f.SetWide(insn.VRegA_11x(), f.Result()); f.Result() = {}; break;
          case I::MOVE_RESULT_OBJECT: f.Write(insn.VRegA_11x(), f.Result(), 'L'); f.Result() = {}; break;
          case I::MOVE_EXCEPTION: f.Write(insn.VRegA_11x(), f.Caught(), 'L'); f.Caught() = {}; break;
          case I::RETURN_VOID: return {};
          case I::RETURN: return f.Read(insn.VRegA_11x(), method.shorty.front());
          case I::RETURN_WIDE: return f.Wide(insn.VRegA_11x());
          case I::RETURN_OBJECT: return Value::Ref(f.Reg(insn.VRegA_11x()).ref());

          case I::CONST_4: f.Reg(insn.VRegA_11n()) = Value::Int(insn.VRegB_11n()); break;
          case I::CONST_16: f.Reg(insn.VRegA_21s()) = Value::Int(insn.VRegB_21s()); break;
          case I::CONST: f.Reg(insn.VRegA_31i()) = Value::Int(insn.VRegB_31i()); break;
          case I::CONST_HIGH16: f.Reg(insn.VRegA_21h()) = Value::Bits(uint32_t{insn.VRegB_21h()} << 16); break;
          case I::CONST_WIDE_16: f.SetWide(insn.VRegA_21s(), Value::Long(insn.VRegB_21s())); break;
          case I::CONST_WIDE_32: f.SetWide(insn.VRegA_31i(), Value::Long(insn.VRegB_31i())); break;
          case I::CONST_WIDE: f.SetWide(insn.VRegA_51l(), Value::Bits(insn.VRegB_51l())); break;
          case I::CONST_WIDE_HIGH16: f.SetWide(insn.VRegA_21h(), Value::Bits(uint64_t{insn.VRegB_21h()} << 48)); break;
          case I::CONST_STRING ... I::THROW:
            ExecuteObjectInstruction(*this, f, dex, code, pc, insn, IsMemberAccess(op) ? member() : nullptr);
            if (op == I::THROW) goto handle_exception;
            break;
          case I::GOTO:
            next = branch_target(insn.VRegA_10t());
            if (next != UINT32_MAX && !cache.char_array_scans.empty()) {
              const auto scan = std::ranges::find(cache.char_array_scans, pc,
                                                 &MethodCodeCache::CharArrayScan::backedge);
              if (scan != cache.char_array_scans.end()) AdvanceCharArrayScan(f, *scan);
            }
            break;
          case I::GOTO_16: next = branch_target(insn.VRegA_20t()); break;
          case I::GOTO_32: next = branch_target(insn.VRegA_30t()); break;
          case I::PACKED_SWITCH:
          case I::SPARSE_SWITCH: {
            const auto payload = op == I::PACKED_SWITCH ? I::kPackedSwitchSignature : I::kSparseSwitchSignature;
            next = branch_target(SwitchOffset(PayloadAt(*this, code, pc + insn.VRegB_31t(), payload),
                                              static_cast<I::Code>(op), f.Reg(insn.VRegA_31t()).i()));
            break;
          }

          case I::CMPL_FLOAT ... I::CMP_LONG: {
            const auto left = insn.VRegB_23x(), right = insn.VRegC_23x();
            int comparison;
            if (op == I::CMP_LONG) comparison = Compare(f.Wide(left).j(), f.Wide(right).j());
            else if (op <= I::CMPG_FLOAT) comparison = Compare(f.Reg(left).f(), f.Reg(right).f(), op == I::CMPG_FLOAT ? 1 : -1);
            else comparison = Compare(f.Wide(left).d(), f.Wide(right).d(), op == I::CMPG_DOUBLE ? 1 : -1);
            f.Reg(insn.VRegA_23x()) = Value::Int(comparison);
            break;
          }
          case I::IF_EQ ... I::IF_LE:
            if (Branch(static_cast<I::Code>(op), f.Reg(insn.VRegA_22t()), f.Reg(insn.VRegB_22t()))) {
              next = branch_target(insn.VRegC_22t());
            }
            break;
          case I::IF_EQZ ... I::IF_LEZ:
            if (Branch(static_cast<I::Code>(op), f.Reg(insn.VRegA_21t()), {})) next = branch_target(insn.VRegB_21t());
            break;

          case I::AGET ... I::APUT_SHORT: ArrayInstruction(*this, f, insn, op); break;
          case I::IGET ... I::IPUT_SHORT: FieldInstruction<false>(*this, f, dex, insn, op, member()); break;
          case I::SGET ... I::SPUT_SHORT: FieldInstruction<true>(*this, f, dex, insn, op, member()); break;
          case I::INVOKE_VIRTUAL ... I::INVOKE_INTERFACE:
          case I::INVOKE_VIRTUAL_RANGE ... I::INVOKE_INTERFACE_RANGE: {
            Value result;
            bool moves_result;
            if (indices) {
              if (indices[pc] == UINT32_MAX) Fail("Ljava/lang/VerifyError;", "Invalid invoke instruction");
              auto& site = cache.invokes[indices[pc]];
              moves_result = site.moves_result;
              result = InvokeInstruction(*this, f, method, insn, op, site.operands, &site);
            } else {
              moves_result = HasMoveResultAt(code, next);
              const InvokeRegisters registers(insn, op >= I::INVOKE_VIRTUAL_RANGE);
              result = InvokeInstruction(*this, f, method, insn, op, registers, nullptr);
            }
            if (dex_exit != DexExit::Returned) [[unlikely]] {
              if (dex_exit == DexExit::Exception) goto handle_exception;
              return {};
            }
            if (moves_result) f.Result() = result;
            break;
          }
          case I::NEG_INT ... I::INT_TO_SHORT: Unary(f, insn); break;
          case I::ADD_INT:
            f.Reg(insn.VRegA_23x()) = Value::Int(SafeAdd(f.Reg(insn.VRegB_23x()).i(), f.Reg(insn.VRegC_23x()).i()));
            break;
          case I::ADD_INT_2ADDR:
            f.Reg(insn.VRegA_12x()) = Value::Int(SafeAdd(f.Reg(insn.VRegA_12x()).i(), f.Reg(insn.VRegB_12x()).i()));
            break;
          case I::ADD_INT_LIT8:
            f.Reg(insn.VRegA_22b()) = Value::Int(SafeAdd(f.Reg(insn.VRegB_22b()).i(), insn.VRegC_22b()));
            break;
          case I::MUL_INT_LIT8:
            f.Reg(insn.VRegA_22b()) = Value::Int(SafeMul(f.Reg(insn.VRegB_22b()).i(), insn.VRegC_22b()));
            break;
          case I::SUB_INT ... I::REM_DOUBLE:
          case I::SUB_INT_2ADDR ... I::XOR_INT_LIT16:
          case I::RSUB_INT_LIT8:
          case I::DIV_INT_LIT8 ... I::USHR_INT_LIT8: Arithmetic(*this, f, insn); break;
          default: Fail("Ljava/lang/VerifyError;", std::string("Unsupported instruction ") + insn.Name());
        }
        pc = next;
      }
    } catch (const ManagedException&) {
    }
  handle_exception:
    dex_exit = DexExit::Returned;
    if (options.capture_exception_stack) AppendExceptionFrame(method, pc);
    f.Result() = {};
    if (!FindDexHandler(*this, f, dex, code, pc)) {
      dex_exit = DexExit::Exception;
      return {};
    }
  }
}

size_t Vm::SupportedOpcodeCount() {
  return (I::IF_LEZ - I::NOP + 1) + (I::INVOKE_INTERFACE - I::AGET + 1) +
         (I::INVOKE_INTERFACE_RANGE - I::INVOKE_VIRTUAL_RANGE + 1) + (I::USHR_INT_LIT8 - I::NEG_INT + 1);
}

}  // namespace wa::interp
