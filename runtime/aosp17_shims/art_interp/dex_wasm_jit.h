#pragma once

#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

namespace wa::interp {

struct Runtime;
struct Method;

enum : uint8_t {
  kDexWasmFast = 1,
  kDexWasmManaged = 2,
};

struct DexWasmModule {
  std::vector<uint8_t> bytes;
  std::vector<std::pair<uint32_t, uint32_t>> handlers;  // DEX PC -> dispatch block.
  uint8_t kind;
};

// The module is specific to this Runtime. It uses its memory and call table,
// and may embed addresses of resolved fields and other stable VM metadata.
std::optional<DexWasmModule> CompileDexWasm(Runtime& runtime, Method& method, bool shared_memory);

}  // namespace wa::interp
