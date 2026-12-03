#include "runtime_internal.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstring>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <unordered_set>
#include <sys/mman.h>

#include "base/mem_map.h"
#include "dex/art_dex_file_loader.h"
#include "dex/class_accessor-inl.h"
#include "dex/dex_file-inl.h"
#include "dex/standard_dex_file.h"
#include "ziparchive/zip_archive.h"
#include "ziparchive/zip_error.h"

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#include <zlib.h>
#endif

namespace wa::interp {

const Class* ClassLinker::FindLinkedClass(std::string_view descriptor) const {
  auto it = classes_.find(descriptor);
  return it != classes_.end() && it->second.link_state == LinkState::Linked ? &it->second : nullptr;
}
namespace {

class ExtractedDexContainer : public art::DexFileContainer {
 public:
  explicit ExtractedDexContainer(size_t size)
      : bytes_(std::make_unique_for_overwrite<uint8_t[]>(size)), size_(size) {}

  bool IsReadOnly() const override { return true; }
  bool EnableWrite() override { return true; }
  bool DisableWrite() override { return false; }
  const uint8_t* Begin() const override { return bytes_.get(); }
  const uint8_t* End() const override { return bytes_.get() + size_; }
  uint8_t* Data() { return bytes_.get(); }

 private:
  std::unique_ptr<uint8_t[]> bytes_;
  size_t size_;
};

#ifdef __EMSCRIPTEN__
EM_JS(int, ClaimApkCache, (size_t compressed), {
  const cache = Module['waApkDex'];
  if (!cache || cache.claimed) return 0;
  cache.claimed = true;
  try { cache.dex?.begin(compressed >>> 0); }
  catch { /* Storage is optional. */ }
  return 1;
});

EM_JS(int, ReadCachedDex, (size_t index, size_t number, uint32_t crc, uint8_t* output, size_t length), {
  try {
    const start = output >>> 0;
    return Module['waApkDex']?.dex?.read(index >>> 0, number >>> 0, crc >>> 0,
                                        HEAPU8.subarray(start, start + (length >>> 0))) ? 1 : 0;
  } catch { return 0; }
});

EM_JS(void, NoteDexIndexRead, (int hit), {
  const stats = Module['waApkDex']?.stats;
  if (stats) ++stats[hit ? 'dexCacheHits' : 'dexCacheMisses'];
});

EM_JS(void, NoteDexMaterialized, (const uint8_t* data, size_t size, size_t number, uint32_t crc, int hit), {
  const { dex, stats } = Module['waApkDex'] ?? {};
  if (!stats) return;
  ++stats.loadedDexFiles;
  stats.loadedDexBytes += size >>> 0;
  if (!dex || !number) ++stats[hit ? 'dexCacheHits' : 'dexCacheMisses'];
  else try { dex.record(number >>> 0, crc >>> 0, data >>> 0, size >>> 0, hit !== 0); }
  catch { /* Storage is optional. */ }
});

EM_JS(size_t, ClassDirectorySize, (), {
  try { return Module['waApkDex']?.directory?.size() ?? 0; }
  catch { return 0; }
});

EM_JS(int, HasClassDirectory, (), { return Module['waApkDex']?.directory ? 1 : 0; });

EM_JS(int, ReadClassDirectoryBytes, (size_t at, void* output, size_t length), {
  try {
    const start = output >>> 0;
    return Module['waApkDex'].directory.read(at >>> 0, HEAPU8.subarray(start, start + (length >>> 0))) ? 1 : 0;
  } catch { return 0; }
});

EM_JS(void, StoreClassDirectoryBytes, (const void* header, size_t header_bytes,
      const void* slots, size_t slot_bytes, const void* classes, size_t class_bytes,
      const void* names, size_t name_bytes), {
  try {
    const bytes = (ptr, size) => HEAPU8.subarray(ptr >>> 0, (ptr >>> 0) + (size >>> 0));
    Module['waApkDex']?.directory?.store([bytes(header, header_bytes), bytes(slots, slot_bytes),
                                         bytes(classes, class_bytes), bytes(names, name_bytes)]);
  } catch { /* Keep boot independent of cache errors. */ }
});

EM_JS(void, NoteClassDirectory, (int hit), {
  const stats = Module['waApkDex']?.stats;
  if (stats) ++stats[hit ? 'dexClassCacheHits' : 'dexClassCacheMisses'];
});
#endif

std::unique_ptr<const art::DexFile> OpenDex(art::ArtDexFileLoader& loader,
                                           const std::string& location, bool verify,
                                           uint32_t checksum = 0) {
  const BootProfile::Scope phase(BootProfile::DexVerify);
  std::string error;
  auto dex = loader.OpenOne(0, checksum, nullptr, verify, verify, &error);
  if (!dex) throw std::runtime_error("DEX " + location + ": " + error);
  return dex;
}

size_t DexEntryNumber(std::string_view name) {
  if (name == "classes.dex") return 1;
  name.remove_prefix(std::string_view("classes").size());
  name.remove_suffix(std::string_view(".dex").size());
  if (name.empty() || name.front() == '0') return 0;
  size_t index = 0;
  const char* end = name.data() + name.size();
  const auto result = std::from_chars(name.data(), end, index);
  return result.ec == std::errc{} && result.ptr == end && index >= 2 ? index : 0;
}

constexpr uint32_t kMaxDexClasses = UINT16_MAX + 1u;

void ExtractDex(ZipArchiveHandle archive, const ZipEntry64& entry, const std::string& location,
                std::span<uint8_t> bytes) {
  const BootProfile::Scope phase(BootProfile::DexExtract);
  if (const auto status = ExtractToMemory(archive, &entry, bytes.data(), bytes.size()); status != 0) {
    throw std::runtime_error("DEX " + location + ": " + ErrorCodeString(status));
  }
}

std::unique_ptr<const art::DexFile> OpenApkEntry(ZipArchiveHandle archive, const ZipEntry64& entry,
                                                const std::string& location, bool verify,
                                                [[maybe_unused]] bool file_backed,
                                                [[maybe_unused]] size_t cache_index = SIZE_MAX,
                                                [[maybe_unused]] size_t number = 0,
                                                [[maybe_unused]] bool* cache_hit = nullptr) {
  const size_t size = static_cast<size_t>(entry.uncompressed_length);
#ifndef __EMSCRIPTEN__
  if (file_backed && entry.method == kCompressStored && entry.compressed_length == size &&
      entry.offset % alignof(art::DexFile::Header) == 0) {
    static std::once_flag mem_map_init;
    std::call_once(mem_map_init, &art::MemMap::Init);
    std::string error;
    auto mapping = art::MemMap::MapFile(size, PROT_READ, MAP_PRIVATE, GetFileDescriptor(archive),
                                        entry.offset, false, location.c_str(), &error);
    if (mapping.IsValid()) {
      art::ArtDexFileLoader loader(std::move(mapping), location);
      return OpenDex(loader, location, verify, entry.crc32);
    }
  }
#endif
  // A compressed entry needs a backing buffer. Wasm also uses this path because
  // mmap of a virtual filesystem file copies it into linear memory. Extraction
  // fills the entire buffer before it can reach ART.
  auto bytes = std::make_shared<ExtractedDexContainer>(size);
  art::ArtDexFileLoader loader(bytes, location);
#ifdef __EMSCRIPTEN__
  if (cache_index != SIZE_MAX && ReadCachedDex(cache_index, number, entry.crc32, bytes->Data(), size) &&
      crc32(0, bytes->Data(), size) == entry.crc32) {
    try {
      auto dex = OpenDex(loader, location, verify, entry.crc32);
      *cache_hit = true;
      return dex;
    } catch (const std::runtime_error&) {
      // A bad cache must still let the original APK go through extraction and verification.
    }
  }
#endif
  ExtractDex(archive, entry, location, {bytes->Data(), size});
  return OpenDex(loader, location, verify, entry.crc32);
}

std::vector<std::pair<size_t, ZipEntry64>> ReadDexEntries(ZipArchiveHandle handle,
                                                        const std::string& path) {
  std::vector<std::pair<size_t, ZipEntry64>> entries;
  {
    void* cookie = nullptr;
    if (const auto status = StartIteration(handle, &cookie, "classes", ".dex"); status != 0) {
      throw std::runtime_error("DEX archive " + path + ": " + ErrorCodeString(status));
    }
    const std::unique_ptr<void, decltype(&EndIteration)> iteration(cookie, EndIteration);
    int32_t status;
    ZipEntry64 entry{};
    std::string_view name;
    while ((status = Next(cookie, &entry, &name)) == 0) {
      if (const size_t number = DexEntryNumber(name); number != 0) entries.emplace_back(number, entry);
    }
    if (status != kIterationEnd) throw std::runtime_error("DEX archive " + path + ": " + ErrorCodeString(status));
  }

  std::ranges::sort(entries, {}, &std::pair<size_t, ZipEntry64>::first);
  if (entries.empty() || entries.front().first != 1) {
    throw std::runtime_error("DEX archive " + path + ": missing classes.dex");
  }
  if (entries.size() > UINT16_MAX + 1u) throw std::runtime_error("Too many DEX entries in " + path);
  for (const auto& [number, entry] : entries) {
    if (entry.uncompressed_length == 0 || entry.uncompressed_length > UINT32_MAX ||
        entry.uncompressed_length > std::vector<uint8_t>().max_size() || (entry.gpbf & 1)) {
      throw std::runtime_error("Invalid or encrypted DEX entry " + path + '!' +
                               art::DexFileLoader::GetMultiDexZipEntryName(number - 1));
    }
  }
  return entries;
}

// Read only the descriptor tables. ART's full verifier runs when this shard is first used.
class DexDescriptorTable {
 public:
  DexDescriptorTable(std::span<const uint8_t> bytes, const std::string& location)
      : bytes_(bytes), location_(location) {
    static_assert(std::endian::native == std::endian::little);
    header_ = Read<art::DexFile::Header>(0);
    if (!art::StandardDexFile::IsMagicValid(header_.magic_) ||
        !art::StandardDexFile::IsVersionValid(header_.magic_.data()) ||
        header_.header_size_ != header_.GetExpectedHeaderSize() ||
        header_.file_size_ < header_.header_size_ || header_.file_size_ > bytes.size() ||
        header_.endian_tag_ != art::DexFile::kDexEndianConstant ||
        header_.class_defs_size_ > kMaxDexClasses) Invalid();
    size_t limit = header_.file_size_;
    if (header_.HasDexContainer()) {
      const auto container = Read<art::DexFile::HeaderV41>(0);
      if (container.header_offset_ != 0 || container.container_size_ < limit ||
          container.container_size_ > bytes.size()) Invalid();
      limit = container.container_size_;
    }
    bytes_ = bytes.first(limit);
    CheckTable<art::dex::ClassDef>(header_.class_defs_off_, header_.class_defs_size_);
    CheckTable<art::dex::TypeId>(header_.type_ids_off_, header_.type_ids_size_);
    CheckTable<art::dex::StringId>(header_.string_ids_off_, header_.string_ids_size_);
  }

  uint32_t Size() const { return header_.file_size_; }
  uint32_t Count() const { return header_.class_defs_size_; }

  std::string_view Descriptor(uint32_t definition) const {
    const auto type = Read<uint16_t>(header_.class_defs_off_ + definition * sizeof(art::dex::ClassDef));
    if (type >= header_.type_ids_size_) Invalid();
    const auto string = Read<uint32_t>(header_.type_ids_off_ + type * sizeof(art::dex::TypeId));
    if (string >= header_.string_ids_size_) Invalid();
    const auto data = Read<uint32_t>(header_.string_ids_off_ + string * sizeof(art::dex::StringId));
    if (data >= bytes_.size()) Invalid();
    auto name = bytes_.subspan(data);
    // The string begins with a ULEB128 UTF-16 code-unit count.
    for (size_t i = 0; i < std::min<size_t>(5, name.size()); ++i) {
      if (name[i] & 0x80) continue;
      name = name.subspan(i + 1);
      const auto* begin = reinterpret_cast<const char*>(name.data());
      const auto* end = static_cast<const char*>(std::memchr(begin, 0, name.size()));
      if (!end || end - begin < 3 || *begin != 'L' || end[-1] != ';') Invalid();
      return {begin, static_cast<size_t>(end - begin)};
    }
    Invalid();
  }

 private:
  template<class T> T Read(size_t offset) const {
    CheckTable<T>(offset, 1);
    T value{};
    std::memcpy(&value, bytes_.data() + offset, sizeof(value));
    return value;
  }

  template<class T> void CheckTable(size_t offset, size_t count) const {
    if (offset > bytes_.size() || count > (bytes_.size() - offset) / sizeof(T)) Invalid();
  }

  [[noreturn]] void Invalid() const { throw std::runtime_error("Invalid DEX descriptor tables in " + location_); }

  std::span<const uint8_t> bytes_;
  const std::string& location_;
  art::DexFile::Header header_{};
};

#ifdef __EMSCRIPTEN__
// The OPFS filename carries the APK fingerprint. Each entry also matches its ZIP metadata.
struct ClassDirectoryHeader {
  uint32_t magic = 0x43444157;  // WADC
  uint32_t version = 1;
  uint32_t slots, classes, names, crc;
};

struct ClassDirectorySlot {
  uint32_t number, length, crc, dex_bytes, definitions;
};

constexpr size_t kClassDirectoryLimit = 64 * 1024 * 1024;

uint32_t DirectoryCrc(std::span<const ClassDirectorySlot> slots, std::span<const std::byte> classes,
                      std::span<const char> names) {
  const auto crc = crc32(0, reinterpret_cast<const uint8_t*>(slots.data()), slots.size_bytes());
  const auto entries = crc32(crc, reinterpret_cast<const uint8_t*>(classes.data()), classes.size());
  return crc32(entries, reinterpret_cast<const uint8_t*>(names.data()), names.size());
}
#endif

}  // namespace

std::string MemberKey(std::string_view name, std::string_view signature) {
  std::string key(name);
  key += ':';
  key += signature;
  return key;
}

std::string Shorty(std::string_view signature) {
  size_t end = signature.find(')');
  if (signature.empty() || signature.front() != '(' || end >= signature.size() - 1) {
    throw std::invalid_argument("Invalid method descriptor " + std::string(signature));
  }
  const auto short_type = [](char type) { return IsReference(type) ? 'L' : type; };
  std::string shorty(1, short_type(signature[end + 1]));
  for (size_t i = 1; i < end; ++i) {
    shorty += short_type(signature[i]);
    while (i < end && signature[i] == '[') ++i;
    if (signature[i] == 'L') i = signature.find(';', i);
    if (i >= end) throw std::invalid_argument("Invalid parameter in " + std::string(signature));
  }
  return shorty;
}

bool Method::IsVirtual() const {
  return (flags & (art::kAccStatic | art::kAccPrivate)) == 0 && !name.starts_with('<');
}

Method* Class::FindVirtual(std::string_view key) const {
  for (auto* cls = this; cls; cls = cls->super) {
    const auto& methods = cls->vtable;
    const auto entry = std::ranges::lower_bound(methods, key, {}, &VirtualEntry::first);
    if (entry != methods.end() && entry->first == key) return entry->second;
  }
  return nullptr;
}

std::string Method::QualifiedName() const { return owner->descriptor + "->" + name + signature; }

namespace {

constexpr std::array<uint8_t, 4> kZipMagic{'P', 'K', 3, 4};

bool HasZipMagic(std::span<const uint8_t> bytes) {
  return bytes.size() >= kZipMagic.size() && std::ranges::equal(kZipMagic, bytes.first(4));
}

std::vector<uint8_t> ReadRawDexFile(const std::string& path) {
  std::ifstream input(path, std::ios::binary | std::ios::ate);
  if (!input) throw std::runtime_error("Cannot open DEX " + path);
  const std::streamoff size = input.tellg();
  if (size < 0 || static_cast<uint64_t>(size) > std::vector<uint8_t>().max_size() ||
      size > std::numeric_limits<std::streamsize>::max()) {
    throw std::runtime_error("Invalid DEX file size for " + path);
  }
  std::vector<uint8_t> bytes(static_cast<size_t>(size));
  if (!input.seekg(0) || !input.read(reinterpret_cast<char*>(bytes.data()), size)) {
    throw std::runtime_error("Cannot read DEX " + path);
  }
  return bytes;
}

}  // namespace

void ClassLinker::LoadDexFile(const std::string& path, bool fallback) {
  std::array<uint8_t, 4> magic{};
  {
    std::ifstream input(path, std::ios::binary);
    if (!input) throw std::runtime_error("Cannot open DEX " + path);
    input.read(reinterpret_cast<char*>(magic.data()), magic.size());
    if (input.gcount() != static_cast<std::streamsize>(magic.size()) || !HasZipMagic(magic)) {
      input.close();
      LoadDexFile(path, ReadRawDexFile(path), fallback);
      return;
    }
  }
  const bool verify = runtime_.options.verify_dex;
  ZipArchiveHandle handle = nullptr;
  const auto status = OpenArchive(path.c_str(), &handle);
  const std::unique_ptr<ZipArchive, decltype(&CloseArchive)> archive(handle, CloseArchive);
  if (status != 0) throw std::runtime_error("DEX archive " + path + ": " + ErrorCodeString(status));
  DexFiles files;
  for (const auto& [number, entry] : ReadDexEntries(handle, path)) {
    if (number != files.size() + 1)
      throw std::runtime_error("DEX archive " + path + ": missing " +
                               art::DexFileLoader::GetMultiDexZipEntryName(files.size()));
    const auto shard = path + '!' + art::DexFileLoader::GetMultiDexZipEntryName(number - 1);
    files.push_back(OpenApkEntry(handle, entry, shard, verify, /*file_backed=*/false));
  }
  DexIndex index;
  index.fallback = fallback;
  for (const auto& dex : files) {
    if (dex->NumClassDefs() > kMaxDexClasses)
      throw std::runtime_error("Too many class definitions in " + dex->GetLocation());
    index.slots.push_back({dex->GetLocation(), dex->Size(), dex->NumClassDefs(), dex.get()});
    for (uint32_t i = 0; i < dex->NumClassDefs(); ++i)
      index.Add(dex->GetTypeDescriptorView(dex->GetClassDef(i).class_idx_), index.slots.size() - 1, i);
  }
  std::ranges::sort(index.classes, {}, [&](const DexClass& c) { return index.Descriptor(c); });
  dex_files_.reserve(dex_files_.size() + files.size());
  AddDexIndex(std::move(index));
  for (auto& dex : files) dex_files_.push_back(std::move(dex));
}

void ClassLinker::LoadDexArchive(std::string location, std::span<const uint8_t> bytes, bool fallback) {
  if (!HasZipMagic(bytes)) {
    LoadDexFile(std::move(location), std::vector<uint8_t>(bytes.begin(), bytes.end()), fallback);
    return;
  }
  const bool verify = runtime_.options.verify_dex;
  ZipArchiveHandle handle = nullptr;
  const auto status = OpenArchiveFromMemory(bytes.data(), bytes.size(), location.c_str(), &handle);
  const std::unique_ptr<ZipArchive, decltype(&CloseArchive)> archive(handle, CloseArchive);
  if (status != 0) throw std::runtime_error("DEX archive " + location + ": " + ErrorCodeString(status));
  DexFiles files;
  for (const auto& [number, entry] : ReadDexEntries(handle, location)) {
    if (number != files.size() + 1)
      throw std::runtime_error("DEX archive " + location + ": missing " +
                               art::DexFileLoader::GetMultiDexZipEntryName(files.size()));
    const auto shard = location + '!' + art::DexFileLoader::GetMultiDexZipEntryName(number - 1);
    files.push_back(OpenApkEntry(handle, entry, shard, verify, /*file_backed=*/false));
  }
  DexIndex index;
  index.fallback = fallback;
  for (const auto& dex : files) {
    if (dex->NumClassDefs() > kMaxDexClasses)
      throw std::runtime_error("Too many class definitions in " + dex->GetLocation());
    index.slots.push_back({dex->GetLocation(), dex->Size(), dex->NumClassDefs(), dex.get()});
    for (uint32_t i = 0; i < dex->NumClassDefs(); ++i)
      index.Add(dex->GetTypeDescriptorView(dex->GetClassDef(i).class_idx_), index.slots.size() - 1, i);
  }
  std::ranges::sort(index.classes, {}, [&](const DexClass& c) { return index.Descriptor(c); });
  dex_files_.reserve(dex_files_.size() + files.size());
  AddDexIndex(std::move(index));
  for (auto& dex : files) dex_files_.push_back(std::move(dex));
}

void ClassLinker::LoadDexFile(std::string location, std::vector<uint8_t> bytes, bool fallback) {
  if (HasZipMagic(bytes)) {
    LoadDexArchive(std::move(location), std::span<const uint8_t>(bytes), fallback);
    return;
  }
  const bool verify = runtime_.options.verify_dex;
  DexFiles files;
  {
    art::ArtDexFileLoader loader(std::move(bytes), location);
    files.push_back(OpenDex(loader, location, verify));
  }
  DexIndex index;
  index.fallback = fallback;
  for (const auto& dex : files) {
    if (dex->NumClassDefs() > kMaxDexClasses)
      throw std::runtime_error("Too many class definitions in " + dex->GetLocation());
    index.slots.push_back({dex->GetLocation(), dex->Size(), dex->NumClassDefs(), dex.get()});
    for (uint32_t i = 0; i < dex->NumClassDefs(); ++i)
      index.Add(dex->GetTypeDescriptorView(dex->GetClassDef(i).class_idx_), index.slots.size() - 1, i);
  }
  std::ranges::sort(index.classes, {}, [&](const DexClass& c) { return index.Descriptor(c); });
  dex_files_.reserve(dex_files_.size() + files.size());
  AddDexIndex(std::move(index));
  for (auto& dex : files) dex_files_.push_back(std::move(dex));
}

void ClassLinker::LoadApkDexFiles(const std::string& path, bool fallback) {
  ZipArchiveHandle handle = nullptr;
  const int32_t opened = OpenArchive(path.c_str(), &handle);
  std::unique_ptr<ZipArchive, decltype(&CloseArchive)> archive(handle, CloseArchive);
  if (opened != 0) throw std::runtime_error("APK " + path + ": " + ErrorCodeString(opened));

  DexIndex index;
  index.archive = std::shared_ptr<ZipArchive>(std::move(archive));
  index.fallback = fallback;
  size_t max_shard = 0, compressed = 0;
  for (const auto& [number, entry] : ReadDexEntries(handle, path)) {
    DexSlot slot{path + '!' + art::DexFileLoader::GetMultiDexZipEntryName(number - 1)};
    slot.entry = entry;
    slot.number = number;
    if (entry.method == kCompressDeflated) slot.cache_index = compressed++;
    max_shard = std::max(max_shard, static_cast<size_t>(entry.uncompressed_length));
    index.slots.push_back(std::move(slot));
  }
  bool warm = false, store_directory = false;
#ifdef __EMSCRIPTEN__
  index.cache = ClaimApkCache(compressed);
  if (index.cache) {
    warm = ReadClassDirectory(index);
    NoteClassDirectory(warm);
    store_directory = !warm && HasClassDirectory();
  }
#endif
  if (!warm) {
    auto scratch = std::make_unique_for_overwrite<uint8_t[]>(max_shard);
    for (size_t i = 0; i < index.slots.size(); ++i) {
      auto& slot = index.slots[i];
      const auto bytes = std::span(scratch.get(), static_cast<size_t>(slot.entry.uncompressed_length));
      bool hit = false;
#ifdef __EMSCRIPTEN__
      if (index.cache && slot.cache_index != SIZE_MAX) {
        hit = ReadCachedDex(slot.cache_index, slot.number, slot.entry.crc32, bytes.data(), bytes.size()) &&
              crc32(0, bytes.data(), bytes.size()) == slot.entry.crc32;
      }
      if (index.cache) NoteDexIndexRead(hit);
#endif
      if (!hit) ExtractDex(handle, slot.entry, slot.location, bytes);
      const DexDescriptorTable table(bytes, slot.location);
      slot.bytes = table.Size();
      slot.definitions = table.Count();
      for (uint32_t j = 0; j < table.Count(); ++j) index.Add(table.Descriptor(j), i, j);
    }
    scratch.reset();
    std::ranges::sort(index.classes, {}, [&](const DexClass& c) { return index.Descriptor(c); });
  }
  std::string resource_path;
  if (std::ranges::find(apk_paths_, path) == apk_paths_.end()) {
    resource_path = path;
    apk_paths_.reserve(apk_paths_.size() + 1);
  }
  AddDexIndex(std::move(index), store_directory);
  if (!resource_path.empty()) apk_paths_.push_back(std::move(resource_path));
}

#ifdef __EMSCRIPTEN__
bool ClassLinker::ReadClassDirectory(DexIndex& index) {
  static_assert(sizeof(DexClass) == 12 && sizeof(ClassDirectoryHeader) == 24 &&
                sizeof(ClassDirectorySlot) == 20);
  const size_t size = ClassDirectorySize();
  ClassDirectoryHeader header{};
  if (size < sizeof(header) || size > kClassDirectoryLimit ||
      !ReadClassDirectoryBytes(0, &header, sizeof(header)) ||
      header.magic != ClassDirectoryHeader{}.magic || header.version != ClassDirectoryHeader{}.version ||
      header.slots != index.slots.size() || header.names > size - sizeof(header)) return false;
  std::vector<ClassDirectorySlot> slots(header.slots);
  const size_t slot_bytes = slots.size() * sizeof(slots[0]);
  const size_t classes_at = sizeof(header) + slot_bytes;
  if (classes_at > size - header.names) return false;
  const size_t class_bytes = size - header.names - classes_at;
  if (class_bytes % sizeof(DexClass) || header.classes != class_bytes / sizeof(DexClass) ||
      !ReadClassDirectoryBytes(sizeof(header), slots.data(), slot_bytes)) return false;
  size_t definitions = 0;
  for (size_t i = 0; i < slots.size(); ++i) {
    const auto& [number, length, crc, dex_bytes, count] = slots[i];
    const auto& slot = index.slots[i];
    if (number != slot.number || length != slot.entry.uncompressed_length || crc != slot.entry.crc32 ||
        dex_bytes < sizeof(art::DexFile::Header) || dex_bytes > length || count > kMaxDexClasses ||
        count > header.classes - definitions) return false;
    definitions += count;
  }
  if (definitions != header.classes) return false;
  std::vector<DexClass> classes(header.classes);
  std::vector<char> names(header.names);
  if ((class_bytes && !ReadClassDirectoryBytes(classes_at, classes.data(), class_bytes)) ||
      (!names.empty() && !ReadClassDirectoryBytes(classes_at + class_bytes, names.data(), names.size())) ||
      header.crc != DirectoryCrc(slots, std::as_bytes(std::span(classes)), names)) return false;
  for (const auto& entry : classes) {
    if (entry.offset >= names.size() || !entry.length || entry.length > names.size() - entry.offset ||
        entry.slot >= slots.size() || entry.definition >= slots[entry.slot].definitions) return false;
  }
  for (size_t i = 0; i < slots.size(); ++i) {
    index.slots[i].bytes = slots[i].dex_bytes;
    index.slots[i].definitions = slots[i].definitions;
  }
  index.classes = std::move(classes);
  index.descriptors = std::move(names);
  return true;
}

void ClassLinker::StoreClassDirectory(const DexIndex& index) {
  const size_t overhead = sizeof(ClassDirectoryHeader) + index.slots.size() * sizeof(ClassDirectorySlot);
  if (overhead > kClassDirectoryLimit || index.descriptors.size() > kClassDirectoryLimit - overhead ||
      index.classes.size() > (kClassDirectoryLimit - overhead - index.descriptors.size()) / sizeof(DexClass)) return;
  std::vector<ClassDirectorySlot> slots;
  slots.reserve(index.slots.size());
  for (const auto& slot : index.slots) {
    slots.push_back({static_cast<uint32_t>(slot.number), static_cast<uint32_t>(slot.entry.uncompressed_length),
                    slot.entry.crc32, static_cast<uint32_t>(slot.bytes), static_cast<uint32_t>(slot.definitions)});
  }
  const auto classes = std::as_bytes(std::span(index.classes));
  const ClassDirectoryHeader header{.slots = static_cast<uint32_t>(slots.size()),
      .classes = static_cast<uint32_t>(index.classes.size()), .names = static_cast<uint32_t>(index.descriptors.size()),
      .crc = DirectoryCrc(slots, classes, index.descriptors)};
  StoreClassDirectoryBytes(&header, sizeof(header), slots.data(), slots.size() * sizeof(slots[0]),
                           classes.data(), classes.size(), index.descriptors.data(), index.descriptors.size());
}
#endif

std::optional<std::vector<uint8_t>> ClassLinker::ReadApkResource(std::string_view name) const {
  if (name.empty() || name.starts_with('/') || name.ends_with('/') || name.contains('\0')) {
    return std::nullopt;
  }
  for (const auto& path : apk_paths_) {
    ZipArchiveHandle handle = nullptr;
    if (OpenArchive(path.c_str(), &handle) != 0) continue;
    const std::unique_ptr<ZipArchive, decltype(&CloseArchive)> archive(handle, CloseArchive);
    ZipEntry64 entry{};
    if (FindEntry(handle, name, &entry) != 0) continue;
    if (entry.uncompressed_length > INT32_MAX) return std::nullopt;
    std::vector<uint8_t> bytes(entry.uncompressed_length);
    if (!bytes.empty() && ExtractToMemory(handle, &entry, bytes.data(), bytes.size()) != 0) {
      return std::nullopt;
    }
    return bytes;
  }
  return std::nullopt;
}

void ClassLinker::DexIndex::Add(std::string_view descriptor, uint16_t slot, uint16_t definition) {
  if (descriptor.size() > UINT32_MAX - descriptors.size())
    throw std::runtime_error("DEX class directory is too large");
  const auto offset = static_cast<uint32_t>(descriptors.size());
  descriptors.insert(descriptors.end(), descriptor.begin(), descriptor.end());
  classes.push_back({offset, static_cast<uint32_t>(descriptor.size()), slot, definition});
}

void ClassLinker::AddDexIndex(DexIndex index, [[maybe_unused]] bool store_directory) {
  const auto name = [&](const DexClass& entry) { return index.Descriptor(entry); };
  const auto duplicate_class = [&](const DexClass& entry) {
    return std::runtime_error("Duplicate DEX class " + std::string(name(entry)) + " from " +
                              index.slots[entry.slot].location);
  };
  auto& entries = index.classes;
  std::vector<bool> hidden(entries.size());
  bool has_hidden = false;
  const auto hide = [&](const DexClass& entry) {
    hidden[&entry - entries.data()] = true;
    has_hidden = true;
  };
  // Installed boot classes are always the parent namespace.
  for (const auto& [descriptor, cls] : classes_) {
    if (!cls.dex) {
      for (const auto& entry : std::ranges::equal_range(entries, descriptor, {}, name)) hide(entry);
    }
  }
  for (size_t i = 1; i < entries.size(); ++i) {
    if (!hidden[i] && name(entries[i - 1]) == name(entries[i])) throw duplicate_class(entries[i]);
  }
  const auto find = [](const DexIndex& source, std::string_view descriptor) -> const DexClass* {
    const auto found = std::ranges::lower_bound(source.classes, descriptor, {},
        [&](const DexClass& entry) { return source.Descriptor(entry); });
    return found != source.classes.end() && source.Descriptor(*found) == descriptor ? &*found : nullptr;
  };
  for (const auto& prior : dex_indices_) {
    const auto overlap = [&](const DexClass& entry) {
      if (hidden[&entry - entries.data()]) return;
      if (index.fallback || (index.archive && !prior.archive)) hide(entry);
      else throw duplicate_class(entry);
    };
    // Look up the smaller directory in the larger one, such as framework vs. app.
    if (prior.classes.size() <= entries.size()) {
      for (const auto& existing : prior.classes) {
        if (const auto* entry = find(index, prior.Descriptor(existing))) overlap(*entry);
      }
    } else {
      for (const auto& entry : entries) {
        if (find(prior, name(entry))) overlap(entry);
      }
    }
  }
#ifdef __EMSCRIPTEN__
  // Store the APK's full directory before applying this VM's parent namespace.
  if (store_directory) StoreClassDirectory(index);
#endif
  if (has_hidden) {
    size_t next = 0;
    for (size_t i = 0; i < entries.size(); ++i) {
      if (!hidden[i]) entries[next++] = entries[i];
    }
    entries.resize(next);
  }
  index.descriptors.shrink_to_fit();
  index.classes.shrink_to_fit();
  dex_indices_.push_back(std::move(index));
}

std::optional<ClassLinker::DexMatch> ClassLinker::FindDexClass(std::string_view descriptor) const {
  for (size_t i = 0; i < dex_indices_.size(); ++i) {
    const auto& index = dex_indices_[i];
    const auto found = std::ranges::lower_bound(index.classes, descriptor, {},
        [&](const DexClass& entry) { return index.Descriptor(entry); });
    if (found != index.classes.end() && index.Descriptor(*found) == descriptor) return DexMatch{i, *found};
  }
  return std::nullopt;
}

const art::DexFile* ClassLinker::Materialize(const DexMatch& match) {
  auto& index = dex_indices_[match.index];
  auto& slot = index.slots[match.entry.slot];
  if (!slot.dex) {
    bool hit = false;
    auto dex = OpenApkEntry(index.archive.get(), slot.entry, slot.location, runtime_.options.verify_dex,
                            /*file_backed=*/true, index.cache ? slot.cache_index : SIZE_MAX, slot.number, &hit);
    if (dex->NumClassDefs() != slot.definitions || dex->Size() != slot.bytes ||
        dex->GetTypeDescriptorView(dex->GetClassDef(match.entry.definition).class_idx_) !=
            index.Descriptor(match.entry)) {
      throw std::runtime_error("DEX directory does not match " + slot.location);
    }
    dex_files_.push_back(std::move(dex));
    slot.dex = dex_files_.back().get();
#ifdef __EMSCRIPTEN__
    if (index.cache) {
      // Hold a cache write's bytes in the DEX container, not the indexing
      // scratch buffer. Materialization can visit shards in any order.
      const auto& bytes = *slot.dex->GetContainer();
      NoteDexMaterialized(bytes.Begin(), bytes.Size(), slot.cache_index == SIZE_MAX ? 0 : slot.number,
                          slot.entry.crc32, hit);
    }
#endif
  }
  return slot.dex;
}

DexStats ClassLinker::GetDexStats() const {
  DexStats stats{0, linked_dex_classes_, {}};
  for (const auto& index : dex_indices_) {
    stats.indexed_classes += index.classes.size();
    for (const auto& slot : index.slots) {
      stats.files.push_back({slot.location, slot.bytes, slot.definitions, slot.dex != nullptr});
      if (slot.dex) {
        ++stats.loaded_dex_files;
        stats.loaded_dex_bytes += slot.dex->GetContainer()->Size();
      }
    }
  }
  return stats;
}

std::string ClassLinker::DexLocation(std::string_view descriptor) const {
  const auto match = FindDexClass(descriptor);
  return match ? dex_indices_[match->index].slots[match->entry.slot].location : std::string{};
}

Class& ClassLinker::Define(std::string_view name, std::string_view super, uint32_t flags,
                          std::initializer_list<std::string_view> interfaces) {
  if (FindDexClass(name)) throw std::logic_error("Duplicate boot class " + std::string(name));
  auto [it, added] = classes_.try_emplace(std::string(name));
  if (!added) throw std::logic_error("Duplicate boot class " + std::string(name));
  Class& cls = it->second;
  cls.descriptor = name;
  cls.kind = name.front();
  cls.superclass_descriptor = super;
  cls.flags = flags;
  cls.interface_descriptors.assign(interfaces.begin(), interfaces.end());
  return cls;
}

Field& ClassLinker::AddField(Class& cls, std::string_view name, std::string_view type,
                            bool is_static, Value initial) {
  const bool reference_root = is_static && IsReference(type.front());
  if (reference_root) TrackRoots(cls);
  auto [it, added] = cls.fields.emplace(MemberKey(name, type),
      Field{&cls, std::string(name), std::string(type), type.front(), is_static,
            false, false, is_static ? art::kAccStatic : 0u, 0, initial});
  if (!added) throw std::logic_error("Duplicate field " + cls.descriptor + "->" + std::string(name));
  cls.field_order.push_back(&it->second);
  if (reference_root) {
    cls.static_references.push_back(&it->second);
    if (cls.dex) StoreStatic(it->second, initial);
    else ExposeStaticRoot(it->second);
  }
  return it->second;
}

Method& ClassLinker::AddMethod(Class& cls, std::string_view name, std::string_view signature,
                              uint32_t flags, Builtin builtin, std::string_view shorty) {
  auto [it, added] = cls.methods.emplace(MemberKey(name, signature),
      Method{&cls, std::string(name), std::string(signature),
             shorty.empty() ? Shorty(signature) : std::string(shorty), flags});
  if (!added) throw std::logic_error("Duplicate method " + it->second.QualifiedName());
  it->second.builtin = std::move(builtin);
  return it->second;
}

Class& ClassLinker::Resolve(std::string_view descriptor) {
  auto it = classes_.find(descriptor);
  if (it == classes_.end()) {
    if (const auto match = FindDexClass(descriptor)) {
      const auto* dex = Materialize(*match);
      it = classes_.try_emplace(std::string(descriptor)).first;
      Class& cls = it->second;
      cls.descriptor = descriptor;
      cls.dex = dex;
      cls.definition = match->entry.definition;
    } else {
      if (!descriptor.starts_with('[') || descriptor.size() == 1 || descriptor.substr(1) == "V") {
        runtime_.Fail("Ljava/lang/NoClassDefFoundError;", descriptor);
      }
      Class& array = Define(descriptor, "Ljava/lang/Object;", art::kAccFinal,
                            {"Ljava/lang/Cloneable;", "Ljava/io/Serializable;"});
      Link(array);
      return array;
    }
  }
  Class& cls = it->second;
  Link(cls);
  return cls;
}

bool ClassLinker::HasClass(std::string_view descriptor) const {
  const size_t component = descriptor.find_first_not_of('[');
  if (component == std::string_view::npos || component > 255) return false;
  descriptor.remove_prefix(component);
  return (component == 0 || descriptor != "V") &&
      (classes_.contains(descriptor) || FindDexClass(descriptor));
}

void ClassLinker::AddBootNative(std::string_view owner, std::string_view name,
                                std::string_view signature, Builtin builtin) {
  boot_natives_[std::string(owner)].emplace(MemberKey(name, signature), std::move(builtin));
}

void ClassLinker::LoadMembers(Class& cls) {
  const auto& dex = *cls.dex;
  const art::ClassAccessor access(dex, dex.GetClassDef(cls.definition));
  for (const auto& field : access.GetFields()) {
    const auto& id = dex.GetFieldId(field.GetIndex());
    const auto flags = field.GetAccessFlags();
    AddField(cls, dex.GetFieldNameView(id), dex.GetFieldTypeDescriptorView(id),
             (flags & art::kAccStatic) != 0).flags = flags;
  }
  const auto bindings = boot_natives_.find(cls.descriptor);
  for (const auto& method : access.GetMethods()) {
    const auto& id = dex.GetMethodId(method.GetIndex());
    Method& target = AddMethod(cls, dex.GetMethodNameView(id), dex.GetMethodSignature(id).ToString(),
                               method.GetAccessFlags(), {}, dex.GetMethodShortyView(id));
    target.index = method.GetIndex();
    target.code = method.GetCodeItem();
    if (target.IsNative() && bindings != boot_natives_.end()) {
      const auto binding = bindings->second.find(MemberKey(target.name, target.signature));
      if (binding != bindings->second.end()) target.builtin = binding->second;
    }
  }
}

void ClassLinker::Link(Class& cls) {
  if (cls.link_state == LinkState::Linked) return;
  if (cls.link_state == LinkState::Linking) runtime_.Fail("Ljava/lang/ClassCircularityError;", cls.descriptor);
  if (cls.link_state == LinkState::Failed) {
    runtime_.Fail("Ljava/lang/NoClassDefFoundError;", cls.descriptor, cls.failure);
  }
  cls.link_state = LinkState::Linking;
  try {
    if (cls.dex) {
      const auto& def = cls.dex->GetClassDef(cls.definition);
      cls.flags = def.access_flags_;
      if (def.superclass_idx_.IsValid()) {
        cls.super = &Resolve(cls.dex->GetTypeDescriptorView(def.superclass_idx_));
      }
      if (const auto* list = cls.dex->GetInterfacesList(def)) {
        cls.interfaces.reserve(list->Size());
        for (uint32_t i = 0; i < list->Size(); ++i) {
          cls.interfaces.push_back(&Resolve(cls.dex->GetTypeDescriptorView(list->GetTypeItem(i).type_idx_)));
        }
      }
    } else {
      if (!cls.superclass_descriptor.empty()) {
        const auto& super = cls.superclass_descriptor;
        cls.super = &Resolve(!cls.fallback_boot_superclass.empty() && !HasClass(super)
            ? cls.fallback_boot_superclass : std::string_view(super));
      }
      for (const auto& iface : cls.interface_descriptors) cls.interfaces.push_back(&Resolve(iface));
      for (const auto iface : cls.optional_boot_interfaces) {
        if (HasClass(iface)) cls.interfaces.push_back(&Resolve(iface));
      }
    }
    if (cls.super) {
      cls.instance_slots = cls.super->instance_slots;
      cls.reference_slots = cls.super->reference_slots;
      cls.superclasses = cls.super->superclasses;
      cls.superclasses.push_back(cls.super);
      if (!cls.IsInterface()) cls.virtual_methods = cls.super->virtual_methods;
    }
    if (cls.IsArray()) {
      cls.component = &Resolve(std::string_view(cls.descriptor).substr(1));
      const auto component = cls.component->kind;
      if (cls.component->IsPrimitive()) cls.primitive_array_shift = PrimitiveShift(component);
      switch (component) {
        case 'F': cls.array_element_kind = 'I'; break;
        case 'D': cls.array_element_kind = 'J'; break;
        case '[': cls.array_element_kind = 'L'; break;
        default: cls.array_element_kind = component; break;
      }
    }
    if (cls.dex) LoadMembers(cls);
    for (Field* field : cls.field_order) {
      if (field->is_static) continue;
      field->slot = cls.instance_slots++;
      if (IsReference(field->value_type)) cls.reference_slots.push_back(field->slot);
    }
    std::unordered_map<std::string_view, Method*> overrides;
    for (auto& [key, method] : cls.methods) {
      if (method.IsVirtual()) overrides.emplace(key, &method);
    }

    for (Class* iface : cls.interfaces) {
      cls.all_interfaces.push_back(iface);
      cls.all_interfaces.insert(cls.all_interfaces.end(), iface->all_interfaces.begin(), iface->all_interfaces.end());
    }
    if (cls.super) {
      cls.all_interfaces.insert(cls.all_interfaces.end(), cls.super->all_interfaces.begin(),
                                cls.super->all_interfaces.end());
    }
    std::ranges::sort(cls.all_interfaces);
    const auto duplicates = std::ranges::unique(cls.all_interfaces);
    cls.all_interfaces.erase(duplicates.begin(), duplicates.end());

    // Class methods take precedence. For interface defaults, retain only the most specific
    // declaration. An abstract redeclaration also shadows a less specific default.
    std::unordered_map<std::string_view, std::vector<Method*>> candidates;
    for (Class* iface : cls.all_interfaces) {
      for (auto& [key, declaration] : iface->methods) {
        if (declaration.IsVirtual()) candidates[key].push_back(&declaration);
      }
    }
    for (const auto& [key, declarations] : candidates) {
      const auto implementation = overrides.find(key);
      Method* target = implementation != overrides.end() ? implementation->second :
          cls.super ? cls.super->FindVirtual(key) : nullptr;
      if (!target || (target->owner != &cls && target->owner->IsInterface())) {
        Method* inherited = target;
        target = nullptr;
        for (Method* candidate : declarations) {
          if (candidate->IsAbstract()) continue;
          const bool shadowed = std::ranges::any_of(declarations, [&](const Method* other) {
            return other != candidate && IsAssignable(*candidate->owner, *other->owner);
          });
          if (shadowed) continue;
          if (target) {  // No unique default.
            target = nullptr;
            break;
          }
          target = candidate;
        }
        if (target != inherited) overrides.insert_or_assign(key, target);
      }
      for (Method* declaration : declarations) cls.itable.emplace(declaration, target);
    }
    cls.vtable.assign(overrides.begin(), overrides.end());
    std::ranges::sort(cls.vtable, {}, &Class::VirtualEntry::first);
    if (!cls.IsInterface()) {
      for (const auto& [key, target] : cls.vtable) {
        if (!target || target->owner != &cls) continue;
        const auto* inherited = cls.super ? cls.super->FindVirtual(key) : nullptr;
        if (inherited && inherited->virtual_slot != SIZE_MAX) {
          target->virtual_slot = inherited->virtual_slot;
          cls.virtual_methods[target->virtual_slot] = target;
        } else {
          target->virtual_slot = cls.virtual_methods.size();
          cls.virtual_methods.push_back(target);
        }
      }
    }
#ifdef __EMSCRIPTEN__
    cls.jit_superclasses = cls.superclasses.data();
    cls.jit_virtual_methods = cls.virtual_methods.data();
    cls.jit_super_depth = cls.superclasses.size();
#endif
    cls.link_state = LinkState::Linked;
    if (cls.dex) ++linked_dex_classes_;
  } catch (const ManagedException&) {
    cls.link_state = LinkState::Failed;
    SetClassRoot(cls, cls.failure, runtime_.exception);
    throw;
  } catch (...) {
    cls.link_state = LinkState::Failed;
    throw;
  }
}

void ClassLinker::InitializeConstants(Class& cls) {
  if (!cls.dex) return;
  const auto& dex = *cls.dex;
  using Encoded = art::EncodedStaticFieldValueIterator;
  Encoded constants(dex, dex.GetClassDef(cls.definition));
  for (Field* field : cls.field_order) {
    if (!field->is_static || !constants.HasNext()) break;
    const jvalue literal = constants.GetJavaValue();
    switch (constants.GetValueType()) {
      case Encoded::kByte: field->value = Value::Int(literal.b); break;
      case Encoded::kShort: field->value = Value::Int(literal.s); break;
      case Encoded::kChar: field->value = Value::Int(literal.c); break;
      case Encoded::kInt: field->value = Value::Int(literal.i); break;
      case Encoded::kLong: field->value = Value::Long(literal.j); break;
      case Encoded::kFloat: field->value = Value::Float(literal.f); break;
      case Encoded::kDouble: field->value = Value::Double(literal.d); break;
      case Encoded::kBoolean: field->value = Value::Int(literal.z); break;
      case Encoded::kNull: field->value = {}; break;
      case Encoded::kString:
        StoreStatic(*field, Value::Ref(runtime_.InternLiteral(
            DecodeUtf8(dex.GetStringData(art::dex::StringIndex(literal.i))))));
        break;
      case Encoded::kType:
        StoreStatic(*field, Value::Ref(runtime_.ClassObject(
            Resolve(dex.GetTypeDescriptorView(art::dex::TypeIndex(literal.i))))));
        break;
      default: runtime_.Fail("Ljava/lang/VerifyError;", "Unsupported static field constant");
    }
    constants.Next();
  }
}

void ClassLinker::Initialize(Class& cls) {
  if (cls.init_state == InitState::Initializing && cls.initialization_lock &&
      !runtime_.HoldsMonitor(*cls.initialization_lock)) {
    // Class initialization holds a private lock across managed scheduler turns.
    // The owner can read its own static fields while the initializer is running.
    RootScope roots(runtime_, {}, cls.initialization_lock);
    auto& lock = *cls.initialization_lock;
    runtime_.EnterMonitor(lock, 0);
    runtime_.ExitMonitor(lock);
  }
  switch (cls.init_state) {
    case InitState::Initialized:
    case InitState::Initializing: return;
    case InitState::Failed: runtime_.Fail("Ljava/lang/NoClassDefFoundError;", cls.descriptor, cls.failure);
    case InitState::Uninitialized: break;
  }
  Link(cls);
#ifdef __EMSCRIPTEN__
  if (runtime_.options.browser_worker_scheduling && runtime_.current_thread_field &&
      runtime_.current_thread_field->value.ref()) {
    SetClassRoot(cls, cls.initialization_lock, runtime_.heap.Allocate(runtime_, Resolve("Ljava/lang/Object;")));
    runtime_.EnterMonitor(*cls.initialization_lock, std::nullopt);
  }
#endif
  cls.init_state = InitState::Initializing;
  RunInitializer(cls, {}, {});
}

void ClassLinker::ResumeInitialization(std::span<Class* const> chain,
                                       const std::function<void()>& resume) {
  RunInitializer(*chain.front(), chain.subspan(1), resume);
}

void ClassLinker::RunInitializer(Class& cls, std::span<Class* const> dependencies,
                                 const std::function<void()>& resume) {
  const Runtime::ClassInitialization current{&cls, runtime_.call_depth, runtime_.class_initialization};
  struct RestoreInitialization {
    Runtime& runtime;
    Class& cls;
    const Runtime::ClassInitialization* previous;
    ~RestoreInitialization() {
      runtime.class_initialization = previous;
      if (cls.initialization_lock && cls.init_state != InitState::Initializing)
        runtime.ExitMonitor(*std::exchange(cls.initialization_lock, nullptr));
    }
  } restore{runtime_, cls, std::exchange(runtime_.class_initialization, &current)};
  try {
    if (resume && dependencies.empty()) {
      resume();
    } else {
      if (resume) ResumeInitialization(dependencies, resume);
      else InitializeConstants(cls);
      if (!cls.IsInterface()) {
        if (cls.super) Initialize(*cls.super);
        const auto init_defaults = [&](auto&& self, Class& type) -> void {
          for (Class* iface : type.interfaces) self(self, *iface);
          if (std::ranges::any_of(type.methods, [](const auto& entry) {
                return entry.second.IsVirtual() && !entry.second.IsAbstract();
              })) {
            Initialize(type);
          }
        };
        for (Class* iface : cls.interfaces) init_defaults(init_defaults, *iface);
      }
      auto method = cls.methods.find(MemberKey("<clinit>", "()V"));
      if (method != cls.methods.end()) runtime_.Invoke(method->second, nullptr, {});
    }
    cls.init_state = InitState::Initialized;
  } catch (const ManagedException&) {
    cls.init_state = InitState::Failed;
    if (!IsAssignable(Resolve("Ljava/lang/Error;"), *runtime_.exception->type)) {
      Object* cause = runtime_.exception;
      runtime_.exception = runtime_.MakeException("Ljava/lang/ExceptionInInitializerError;", cls.descriptor);
      runtime_.exception->payload = Value::Ref(cause);
    }
    SetClassRoot(cls, cls.failure, runtime_.exception);
    throw;
  } catch (...) {
    if (!runtime_.UnwindingSuspendedDispatch()) cls.init_state = InitState::Failed;
    throw;
  }
}

Method& ClassLinker::FindMethod(Class& cls, std::string_view name,
                               std::string_view signature, bool is_static, bool dex_direct_invoke) {
  const std::string key = MemberKey(name, signature);
  // ART's DEX method resolution searches the superclass chain even for
  // invoke-direct <init> references. Optimizers can remove forwarding
  // constructors while leaving references whose owner is the allocated type.
  // Reflection and host-side construction still require a declared constructor.
  const bool constructor_reference = dex_direct_invoke && name == "<init>";
  for (Class* current = &cls; current; current = current->super) {
    auto it = current->methods.find(key);
    if (it != current->methods.end()) {
      if (it->second.IsStatic() != is_static) {
        runtime_.Fail("Ljava/lang/IncompatibleClassChangeError;", it->second.QualifiedName());
      }
      return it->second;
    }
    if ((name.starts_with('<') && !constructor_reference) || (is_static && cls.IsInterface())) break;
  }
  if (!is_static && !name.starts_with('<')) {
    if (auto* method = cls.FindVirtual(key)) return *method;
    for (const auto& [declaration, target] : cls.itable) {
      if (declaration->name == name && declaration->signature == signature) {
        return *declaration;
      }
    }
  }
  runtime_.Fail("Ljava/lang/NoSuchMethodError;", cls.descriptor + "->" + std::string(name) + std::string(signature));
}

Method& ClassLinker::VirtualMethod(Class& receiver, Method& method) {
  if (!method.IsVirtual()) return method;
  if (!IsAssignable(*method.owner, receiver)) {
    runtime_.Fail("Ljava/lang/IncompatibleClassChangeError;", method.QualifiedName());
  }
  if (method.owner->IsInterface()) {
    const auto it = receiver.itable.find(&method);
    if (it != receiver.itable.end() && it->second) return *it->second;
  } else if (!receiver.IsInterface() && method.virtual_slot != SIZE_MAX) {
    return *receiver.virtual_methods[method.virtual_slot];
  } else if (auto* target = receiver.FindVirtual(MemberKey(method.name, method.signature))) {
    return *target;
  }
  runtime_.Fail("Ljava/lang/AbstractMethodError;", method.QualifiedName());
}

Field& ClassLinker::FindField(Class& cls, std::string_view name, std::string_view type, bool is_static,
                              bool expose_static) {
  const std::string key = MemberKey(name, type);
  const auto find = [&](auto&& self, Class& current) -> Field* {
    const auto it = current.fields.find(key);
    if (it != current.fields.end()) return &it->second;
    for (Class* iface : current.interfaces) {
      if (Field* match = self(self, *iface)) return match;
    }
    return current.super ? self(self, *current.super) : nullptr;
  };
  Field* field = find(find, cls);
  if (!field) runtime_.Fail("Ljava/lang/NoSuchFieldError;", cls.descriptor + "->" + key);
  if (field->is_static != is_static) runtime_.Fail("Ljava/lang/IncompatibleClassChangeError;", key);
  if (is_static && expose_static && IsReference(field->value_type)) ExposeStaticRoot(*field);
  return *field;
}

bool ClassLinker::IsAssignable(const Class& target, const Class& source) const {
  if (&target == &source) return true;
  if (target.IsPrimitive() || source.IsPrimitive()) return false;
  if (target.IsArray()) {
    return source.IsArray() && IsAssignable(*target.component, *source.component);
  }
  if (target.IsInterface()) return std::ranges::binary_search(source.all_interfaces, &target);
  const auto depth = target.superclasses.size();
  return depth < source.superclasses.size() && source.superclasses[depth] == &target;
}

void ClassLinker::TrackRoots(Class& cls) {
  if (cls.roots_tracked) return;
  rooted_classes_.push_back(&cls);
  cls.roots_tracked = true;
}

void ClassLinker::ExposeStaticRoot(Field& field) {
  if (field.native_root_exposed) return;
  native_static_roots_.push_back(&field);
  field.native_root_exposed = true;
}

void ClassLinker::StoreStatic(Field& field, Value value) {
  assert(field.is_static);
  if (!field.native_root_exposed && !field.young_root_tracked && runtime_.heap.IsYoung(value.ref())) {
    young_static_roots_.push_back(&field);
    field.young_root_tracked = true;
  }
  field.value = value;
}

void ClassLinker::SetClassRoot(Class& cls, Object*& slot, Object* value) {
  TrackRoots(cls);
  if (runtime_.heap.IsYoung(value) && !runtime_.heap.IsYoung(slot)) young_class_roots_.push_back(&slot);
  slot = value;
}

void ClassLinker::VisitRoots(const std::function<void(Object*)>& mark, bool major) const {
  if (!major) {
    // Native code can retain aliases to these fields across collections.
    for (const auto* field : native_static_roots_) mark(field->value.ref());
    for (const auto* field : young_static_roots_) mark(field->value.ref());
    for (const auto* slot : young_class_roots_) mark(*slot);
    return;
  }
  for (const auto* cls : rooted_classes_) {
    if (cls->mirror) mark(cls->mirror);
    if (cls->failure) mark(cls->failure);
    if (cls->initialization_lock) mark(cls->initialization_lock);
    for (const Field* field : cls->static_references) {
      if (auto* value = field->value.ref()) mark(value);
    }
  }
}

void ClassLinker::PruneYoungRoots() {
  const auto& heap = runtime_.heap;
  std::erase_if(young_class_roots_, [&](const auto* slot) { return !heap.IsYoung(*slot); });
  std::erase_if(young_static_roots_, [&](Field* field) {
    if (!field->native_root_exposed && heap.IsYoung(field->value.ref())) return false;
    field->young_root_tracked = false;
    return true;
  });
}

void ClassLinker::VerifyYoungRoots() const {
  std::unordered_set<const Object*> young;
  const auto& heap = runtime_.heap;
  VisitRoots([&](const Object* object) {
    if (heap.IsYoung(object)) young.insert(object);
  }, /*major=*/false);
  VisitRoots([&](const Object* object) {
    if (heap.IsYoung(object) && !young.contains(object)) {
      throw std::logic_error("Missing class root during minor GC: " + object->type->descriptor);
    }
  }, /*major=*/true);
}

}  // namespace wa::interp
