#pragma once

#include "runtime_internal.h"

#include <algorithm>

namespace wa::interp {

inline std::span<Value> ReserveRegisters(Runtime& runtime, size_t count, std::vector<Value>& overflow) {
  if (count > runtime.frame_registers.size() - runtime.register_top) {
    overflow.resize(count);
    return overflow;
  }
  auto* base = runtime.frame_registers.data() + runtime.register_top;
  runtime.register_top += count;
  return {base, count};
}

class ShadowFrame {
 public:
  ShadowFrame(Runtime& runtime, size_t registers, Class& declaring_class, bool scan_slots = true)
      : saved_top_(runtime.register_top), slots_(ReserveRegisters(runtime, registers + 2, overflow_)),
        registers_(registers), roots_(runtime, scan_slots ? slots_ : std::span<Value>{}) {
    roots_.declaring_class = &declaring_class;
  }

  ShadowFrame(Runtime& runtime, std::span<Value> jit_slots, Class& declaring_class)
      : saved_top_(runtime.register_top), slots_(jit_slots), registers_(jit_slots.size() - 2), roots_(runtime) {
    roots_.declaring_class = &declaring_class;
  }

  ~ShadowFrame() {
    for (Value monitor : roots_.values) roots_.runtime.UnwindFrameMonitor(*monitor.ref());
    roots_.runtime.register_top = saved_top_;
  }

  void Initialize(const Method& method, Object* receiver, std::span<const Value> args) {
    size_t reg = registers_ - method.code_cache->code.InsSize();
    std::fill_n(slots_.begin(), reg, Value{});
    Result() = Caught() = {};
    if (!method.IsStatic()) Reg(reg++) = Value::Ref(receiver);
    for (size_t i = 0; i < args.size(); ++i) {
      const char type = method.shorty[i + 1];
      Write(reg, args[i], type);
      reg += IsWide(type) ? 2 : 1;
    }
  }

  std::span<Value> Slots() const { return slots_; }
  Value& Reg(size_t i) { return slots_[i]; }

  Value Wide(size_t i) {
    CheckWide(i);
    return Value::Bits(Reg(i).bits() | (Reg(i + 1).bits() << 32));
  }

  void SetWide(size_t i, Value value) {
    CheckWide(i);
    Reg(i) = Value::Bits(static_cast<uint32_t>(value.bits()));
    Reg(i + 1) = Value::Bits(value.bits() >> 32);
  }

  [[gnu::always_inline]] Value Read(size_t i, char type) {
    if (type == 'I' || type == 'F') return Value::Int(Reg(i).i());
    return IsWide(type) ? Wide(i) : Normalize(Reg(i), type);
  }
  [[gnu::always_inline]] void Write(size_t i, Value value, char type) {
    if (type == 'I' || type == 'F') Reg(i) = Value::Int(value.i());
    else if (IsWide(type)) SetWide(i, value);
    else Reg(i) = Normalize(value, type);
  }

  Value& Result() { return slots_[registers_]; }
  Value& Caught() { return slots_[registers_ + 1]; }
  const RootScope& Roots() const { return roots_; }
  void Restore(std::span<const Value> saved) { std::copy(saved.begin(), saved.end(), slots_.begin()); }

  void EnterMonitor(Object& object) {
    roots_.runtime.EnterMonitor(object, 0);
    roots_.Hold(&object);
  }

  void RestoreMonitor(Object& object, bool reacquire) {
    if (reacquire) roots_.runtime.EnterMonitor(object, std::nullopt);
    roots_.Hold(&object);
  }

  void ExitMonitor(Object& object) {
    for (auto it = roots_.values.end(); it != roots_.values.begin();) {
      if ((--it)->ref() == &object) {
        roots_.runtime.ExitMonitor(object);
        roots_.values.erase(it);
        return;
      }
    }
    roots_.runtime.Fail("Ljava/lang/IllegalMonitorStateException;");
  }

 private:
  void CheckWide(size_t i) {
    // Field and array component types are resolved from the object at runtime.
    if (i + 1 >= registers_) roots_.runtime.Fail("Ljava/lang/VerifyError;", "Invalid wide register");
  }

  size_t saved_top_;
  std::vector<Value> overflow_;
  std::span<Value> slots_;
  size_t registers_;
  RootScope roots_;
};

class ScopedDexTrace {
 public:
  ScopedDexTrace(Runtime& runtime, Method& method, const ShadowFrame& frame, const uint32_t& pc)
      : runtime_(runtime), trace_{&method, &pc, runtime.active_trace, &frame.Roots(), runtime.call_depth} {
    runtime_.active_trace = &trace_;
  }
  ~ScopedDexTrace() { runtime_.active_trace = trace_.caller; }
  ScopedDexTrace(const ScopedDexTrace&) = delete;
  ScopedDexTrace& operator=(const ScopedDexTrace&) = delete;

 private:
  Runtime& runtime_;
  Runtime::ActiveTraceFrame trace_;
};

bool FindDexHandler(Runtime& runtime, ShadowFrame& frame, const art::DexFile& dex,
                    const art::CodeItemDataAccessor& code, uint32_t& pc);
void ExecuteDexOperation(Runtime& runtime, ShadowFrame& frame, Method& method, uint32_t pc);
void ExecuteDexInvoke(Runtime& runtime, ShadowFrame& frame, Method& method, uint32_t pc);
Object* AsciiNormalizedText(const Runtime& runtime, const MethodCodeCache& cache, std::span<const Value> args);

}  // namespace wa::interp
