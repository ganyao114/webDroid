#pragma once

#include "dex_wasm_jit.h"

namespace wa::interp {

inline constexpr uint32_t kDexWasmCacheVersion = 4;

struct DexWasmCacheRecord {
  uint8_t kind;
  bool has_monitors;
  std::span<const uint8_t> body;
  std::span<const uint8_t> runtime_bindings;
  std::span<const uint8_t> bindings;
  std::vector<std::pair<uint32_t, uint32_t>> handlers;
  DexWasmRootMap roots;
};

void WriteDexWasmAddress(uint8_t* bytes, uint32_t address);
std::vector<uint8_t> EncodeDexWasmCacheRecord(uint8_t kind, bool has_monitors, std::span<const uint8_t> body,
    std::span<const DexWasmBinding> bindings, std::span<const std::pair<uint32_t, uint32_t>> handlers,
    const DexWasmRootMap& roots);
// The decoded body and both binding tables borrow the input bytes.
std::optional<DexWasmCacheRecord> DecodeDexWasmCacheRecord(std::span<const uint8_t> bytes,
    uint32_t code_units, uint32_t registers);
bool BindDexWasmRuntimeAddresses(std::span<uint8_t> body, std::span<const uint8_t> bindings,
                                uint32_t base, uint32_t runtime_size);
std::optional<DexWasmBinding> ReadDexWasmBinding(std::span<const uint8_t>& bindings,
    std::span<const uint8_t> body, uint32_t& next_offset);

}  // namespace wa::interp
