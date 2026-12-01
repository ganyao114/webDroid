#include "dex_wasm_cache.h"

#include <algorithm>
#include <array>
#include <iostream>

int main() {
  using namespace wa::interp;
  std::vector<uint8_t> body{0, 0x41, 0, 0, 0, 0, 0, 0x0b};
  WriteDexWasmAddress(body.data() + 2, 0x12345678);
  const std::array bindings{DexWasmBinding{2, DexWasmBindingKind::Runtime, 24, 0, 0},
      DexWasmBinding{kDexWasmNoPatch, DexWasmBindingKind::Intrinsic, 7, 1, 0}};
  const std::array handlers{std::pair{10u, 1u}};
  const DexWasmRootMap roots{{{0, 0}, {6, 2}, {13, 3}}, {0, 2, 1}};
  const auto bytes = EncodeDexWasmCacheRecord(kDexWasmManaged, true, body, bindings, handlers, roots);
  auto cached = DecodeDexWasmCacheRecord(bytes, 14, 3);
  if (!cached || cached->kind != kDexWasmManaged || !cached->has_monitors ||
      !std::ranges::equal(cached->body, std::array<uint8_t, 8>{0, 0x41, 0x80, 0x80, 0x80, 0x80, 0, 0x0b}) ||
      !std::ranges::equal(cached->handlers, handlers) ||
      !std::ranges::equal(cached->roots.At(6), std::array{1u}) || !cached->roots.At(13).empty()) return 1;
  uint32_t next_offset = 1;
  const auto intrinsic = ReadDexWasmBinding(cached->bindings, cached->body, next_offset);
  if (!intrinsic || intrinsic->offset != kDexWasmNoPatch || !cached->bindings.empty()) return 1;
  body.assign(cached->body.begin(), cached->body.end());
  if (BindDexWasmRuntimeAddresses(body, cached->runtime_bindings, 0xfabcdef0 - 24, 24) ||
      !BindDexWasmRuntimeAddresses(body, cached->runtime_bindings, 0xfabcdef0 - 24, 25) ||
      BindDexWasmRuntimeAddresses(body, cached->runtime_bindings, 0xfabcdef0 - 24, 25)) return 1;
  const std::array rebound{bindings.front(), *intrinsic};
  if (!std::ranges::equal(body, std::array<uint8_t, 8>{0, 0x41, 0xf0, 0xbd, 0xf3, 0xd5, 0x7f, 0x0b}) ||
      EncodeDexWasmCacheRecord(cached->kind, cached->has_monitors, body, rebound,
                               cached->handlers, cached->roots) != bytes) return 1;
  auto damaged = bytes;
  damaged.back() ^= 1;
  if (DecodeDexWasmCacheRecord(damaged, 14, 3) || DecodeDexWasmCacheRecord(bytes, 13, 3) ||
      DecodeDexWasmCacheRecord(bytes, 14, 0) ||
      DecodeDexWasmCacheRecord(std::span(bytes).first(bytes.size() - 1), 14, 3)) return 1;
  std::cout << "Verified Java Wasm address patches, handler metadata and GC roots\n";
}
