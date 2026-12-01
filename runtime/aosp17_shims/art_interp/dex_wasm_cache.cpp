#include "dex_wasm_cache.h"

#include <algorithm>
#include <bit>
#include <cassert>
#include <cstring>

#include <zlib.h>

namespace wa::interp {
namespace {

constexpr uint32_t kHeaderWords = 10;
static_assert(sizeof(DexWasmBinding) == 6 * sizeof(uint32_t));
constexpr uint8_t kConstI32 = 0x41;
constexpr uint8_t kEmptyAddress[] = {0x80, 0x80, 0x80, 0x80, 0};

void WriteWord(uint8_t* bytes, uint32_t value) {
  if constexpr (std::endian::native == std::endian::big) value = std::byteswap(value);
  std::memcpy(bytes, &value, sizeof(value));
}

void AppendWord(std::vector<uint8_t>& bytes, uint32_t value) {
  const size_t offset = bytes.size();
  bytes.resize(offset + sizeof(value));
  WriteWord(bytes.data() + offset, value);
}

uint32_t ReadWord(std::span<const uint8_t>& bytes) {
  uint32_t value;
  std::memcpy(&value, bytes.data(), sizeof(value));
  if constexpr (std::endian::native == std::endian::big) value = std::byteswap(value);
  bytes = bytes.subspan(sizeof(value));
  return value;
}

bool IsAddressPatch(std::span<const uint8_t> body, uint32_t offset, uint32_t& next_offset) {
  if (offset < next_offset || uint64_t{offset} + sizeof(kEmptyAddress) > body.size() ||
      body[offset - 1] != kConstI32 || std::memcmp(body.data() + offset, kEmptyAddress, sizeof(kEmptyAddress)))
    return false;
  next_offset = offset + sizeof(kEmptyAddress);
  return true;
}

}  // namespace

void WriteDexWasmAddress(uint8_t* bytes, uint32_t address) {
  // A signed i32 LEB128 can occupy all five bytes, including sign extension
  // in the last byte. Its width stays fixed when patched to a new address.
  bytes[0] = (address & 0x7f) | 0x80;
  bytes[1] = ((address >> 7) & 0x7f) | 0x80;
  bytes[2] = ((address >> 14) & 0x7f) | 0x80;
  bytes[3] = ((address >> 21) & 0x7f) | 0x80;
  bytes[4] = (address >> 28) | ((address >> 31) ? 0x70 : 0);
}

bool BindDexWasmRuntimeAddresses(std::span<uint8_t> body, std::span<const uint8_t> bindings,
                                uint32_t base, uint32_t runtime_size) {
  while (!bindings.empty()) {
    if (bindings.size() < 2 * sizeof(uint32_t)) return false;
    const auto relative = ReadWord(bindings);
    const auto count = ReadWord(bindings);
    if (relative >= runtime_size || !count || count > bindings.size() / sizeof(uint32_t)) return false;
    uint8_t address[sizeof(kEmptyAddress)];
    WriteDexWasmAddress(address, base + relative);
    uint32_t next_offset = 1;
    for (uint32_t i = 0; i < count; ++i) {
      const auto offset = ReadWord(bindings);
      if (!IsAddressPatch(body, offset, next_offset)) return false;
      std::memcpy(body.data() + offset, address, sizeof(address));
    }
  }
  return true;
}

std::optional<DexWasmBinding> ReadDexWasmBinding(std::span<const uint8_t>& bindings,
    std::span<const uint8_t> body, uint32_t& next_offset) {
  if (bindings.size() < sizeof(DexWasmBinding)) return {};
  DexWasmBinding binding;
  if constexpr (std::endian::native == std::endian::little) {
    std::memcpy(&binding, bindings.data(), sizeof(binding));
    bindings = bindings.subspan(sizeof(binding));
  } else {
    binding.offset = ReadWord(bindings);
    binding.kind = static_cast<DexWasmBindingKind>(ReadWord(bindings));
    binding.pc = ReadWord(bindings);
    binding.argument = ReadWord(bindings);
    const uint64_t low = ReadWord(bindings), high = ReadWord(bindings);
    binding.identity = low | (high << 32);
  }
  if (binding.kind == DexWasmBindingKind::Runtime || binding.kind > DexWasmBindingKind::InlineInstanceField)
    return {};
  const bool assumption = binding.kind == DexWasmBindingKind::Intrinsic ||
      binding.kind == DexWasmBindingKind::InlineInstanceField;
  if (assumption != (binding.offset == kDexWasmNoPatch)) return {};
  if (binding.offset != kDexWasmNoPatch && !IsAddressPatch(body, binding.offset, next_offset)) return {};
  return binding;
}

std::vector<uint8_t> EncodeDexWasmCacheRecord(uint8_t kind, bool has_monitors, std::span<const uint8_t> body,
    std::span<const DexWasmBinding> bindings, std::span<const std::pair<uint32_t, uint32_t>> handlers,
    const DexWasmRootMap& roots) {
  std::vector<std::pair<uint32_t, uint32_t>> runtime;
  for (const auto& binding : bindings) {
    if (binding.kind == DexWasmBindingKind::Runtime) runtime.emplace_back(binding.pc, binding.offset);
  }
  std::ranges::sort(runtime);
  const auto symbolic_count = bindings.size() - runtime.size();
  constexpr size_t runtime_length_word = 5;
  std::vector<uint8_t> bytes;
  bytes.reserve((kHeaderWords + 2 * (handlers.size() + roots.points.size()) + roots.references.size()) * 4 +
                runtime.size() * 2 * sizeof(uint32_t) + symbolic_count * sizeof(DexWasmBinding) + body.size());
  const uint32_t header[]{0, kDexWasmCacheVersion, kind, has_monitors, static_cast<uint32_t>(body.size()),
      0, static_cast<uint32_t>(symbolic_count), static_cast<uint32_t>(handlers.size()),
      static_cast<uint32_t>(roots.points.size()), static_cast<uint32_t>(roots.references.size())};
  for (auto word : header) AppendWord(bytes, word);
  // Store each Runtime field offset once, followed by all of its patch sites.
  for (auto start = runtime.begin(); start != runtime.end();) {
    const auto end = std::ranges::find_if(start, runtime.end(), [&](const auto& patch) {
      return patch.first != start->first;
    });
    AppendWord(bytes, start->first);
    AppendWord(bytes, end - start);
    for (; start != end; ++start) AppendWord(bytes, start->second);
  }
  WriteWord(bytes.data() + runtime_length_word * 4, bytes.size() - kHeaderWords * 4);
  for (const auto& binding : bindings) {
    if (binding.kind == DexWasmBindingKind::Runtime) continue;
    AppendWord(bytes, binding.offset);
    AppendWord(bytes, static_cast<uint32_t>(binding.kind));
    AppendWord(bytes, binding.pc);
    AppendWord(bytes, binding.argument);
    AppendWord(bytes, static_cast<uint32_t>(binding.identity));
    AppendWord(bytes, static_cast<uint32_t>(binding.identity >> 32));
  }
  for (const auto& [pc, block] : handlers) {
    AppendWord(bytes, pc);
    AppendWord(bytes, block);
  }
  for (const auto& point : roots.points) {
    AppendWord(bytes, point.pc);
    AppendWord(bytes, point.first_reference);
  }
  for (auto reg : roots.references) AppendWord(bytes, reg);
  const size_t body_offset = bytes.size();
  bytes.append_range(body);
  for (const auto& binding : bindings) {
    if (binding.offset != kDexWasmNoPatch)
      std::ranges::copy(kEmptyAddress, bytes.data() + body_offset + binding.offset);
  }
  WriteWord(bytes.data(), crc32_z(0, bytes.data() + 4, bytes.size() - 4));
  return bytes;
}

std::optional<DexWasmCacheRecord> DecodeDexWasmCacheRecord(std::span<const uint8_t> bytes,
    uint32_t code_units, uint32_t registers) {
  if (bytes.size() < kHeaderWords * 4) return {};
  const uint32_t checksum = ReadWord(bytes);
  if (crc32_z(0, bytes.data(), bytes.size()) != checksum || ReadWord(bytes) != kDexWasmCacheVersion) return {};
  const auto kind = ReadWord(bytes), monitors = ReadWord(bytes), body_size = ReadWord(bytes);
  const auto runtime_bytes = ReadWord(bytes), symbolic_count = ReadWord(bytes);
  const auto handlers = ReadWord(bytes), points = ReadWord(bytes), references = ReadWord(bytes);
  const auto symbolic_bytes = uint64_t{symbolic_count} * sizeof(DexWasmBinding);
  if ((kind != kDexWasmFast && kind != kDexWasmManaged) || monitors > 1 || !body_size || runtime_bytes % 4 ||
      uint64_t{body_size} + runtime_bytes + symbolic_bytes + (2 * (uint64_t{handlers} + points) + references) * 4 !=
          bytes.size()) return {};
  DexWasmCacheRecord record{static_cast<uint8_t>(kind), monitors != 0, bytes.last(body_size),
                            bytes.first(runtime_bytes), bytes.subspan(runtime_bytes, symbolic_bytes)};
  bytes = bytes.subspan(runtime_bytes + symbolic_bytes);
  record.handlers.reserve(handlers);
  for (uint32_t i = 0; i < handlers; ++i) {
    const auto pc = ReadWord(bytes), block = ReadWord(bytes);
    if (pc >= code_units || block >= code_units || (i && pc <= record.handlers.back().first)) return {};
    record.handlers.emplace_back(pc, block);
  }
  record.roots.points.reserve(points);
  for (uint32_t i = 0; i < points; ++i) {
    const auto pc = ReadWord(bytes), first = ReadWord(bytes);
    if (pc >= code_units || first > references ||
        (i ? pc <= record.roots.points.back().pc || first < record.roots.points.back().first_reference : first != 0))
      return {};
    record.roots.points.push_back({pc, first});
  }
  if (!points && references) return {};
  if (references) {
    record.roots.references.resize(references);
    if constexpr (std::endian::native == std::endian::little) {
      std::memcpy(record.roots.references.data(), bytes.data(), size_t{references} * sizeof(uint32_t));
    } else {
      for (auto& reg : record.roots.references) reg = ReadWord(bytes);
    }
  }
  for (const auto& point : record.roots.points) {
    const auto next = &point + 1;
    const auto end = next == record.roots.points.data() + points ? references : next->first_reference;
    uint32_t previous = 0;
    for (uint32_t i = point.first_reference; i < end; ++i) {
      const auto reg = record.roots.references[i];
      if (reg < previous || reg >= uint64_t{registers} + 2) return {};
      previous = reg + 1;
    }
  }
  return record;
}

std::span<const uint32_t> DexWasmRootMap::At(uint32_t pc) const {
  const auto point = std::ranges::lower_bound(points, pc, {}, &DexWasmSafepoint::pc);
  assert(point != points.end() && point->pc == pc);
  const auto next = point + 1;
  const auto end = next == points.end() ? references.size() : next->first_reference;
  return std::span(references).subspan(point->first_reference, end - point->first_reference);
}

}  // namespace wa::interp
