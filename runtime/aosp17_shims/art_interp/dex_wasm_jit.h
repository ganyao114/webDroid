#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace wa::interp {

struct Runtime;
struct Method;

enum : uint8_t {
  kDexWasmFast = 1,
  kDexWasmManaged = 2,
};

struct DexWasmSafepoint {
  uint32_t pc;
  uint32_t first_reference;
};

struct DexWasmRootMap {
  std::vector<DexWasmSafepoint> points;
  std::vector<uint32_t> references;
  std::span<const uint32_t> At(uint32_t pc) const;
};

struct DexWasmFunction {
  std::vector<uint8_t> body;
  std::vector<std::pair<uint32_t, uint32_t>> handlers;  // DEX PC -> dispatch block.
  DexWasmRootMap roots;
  uint8_t kind;
  bool has_monitors;
};

// The function is specific to this Runtime. It uses its memory and call table,
// and may embed addresses of resolved fields and other stable VM metadata.
std::optional<DexWasmFunction> CompileDexWasm(Runtime& runtime, Method& method);

}  // namespace wa::interp
