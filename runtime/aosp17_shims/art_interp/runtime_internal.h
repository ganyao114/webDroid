#pragma once

#include "art_interp.h"
#include "dex_wasm_jit.h"
#include "native_thunk.h"
#include "fd_table.h"
#include "../../linker_ffi/resumable_host_call.h"
#include "../../softmmu_opfs/boot_profile.h"

#include <array>
#include <cassert>
#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <exception>
#include <limits>
#include <list>
#include <map>
#include <set>
#include <type_traits>
#include <unordered_map>

#include "dex/code_item_accessors.h"
#include "dex/dex_file.h"
#include "dex/modifiers.h"
#include "ziparchive/zip_archive.h"

#ifdef __EMSCRIPTEN__
namespace wa::system { class AudioWorkerJni; }
#endif

namespace wa::interp {

struct Class;
struct Method;
class GcHeap;
class ShadowFrame;
class JniBridge;
struct WorkerSuspended {};
struct LoopSuspended {};
#ifdef __EMSCRIPTEN__
struct DexWasmFrame;
int32_t BrowserDnsSignal();
#endif

using Builtin = std::function<Value(Runtime&, Object*, std::span<const Value>)>;

inline bool IsReference(char shorty) { return shorty == 'L' || shorty == '['; }
inline bool IsWide(char shorty) { return shorty == 'J' || shorty == 'D'; }
constexpr uint8_t PrimitiveShift(char type) {
  switch (type) {
    case 'Z': case 'B': return 0;
    case 'C': case 'S': return 1;
    case 'J': case 'D': return 3;
    default: return 2;
  }
}
constexpr size_t PrimitiveWidth(char type) { return size_t{1} << PrimitiveShift(type); }

std::string MemberKey(std::string_view name, std::string_view signature);
std::string Shorty(std::string_view signature);
std::u16string DecodeUtf8(std::string_view text);
std::string EncodeUtf8(std::u16string_view text, bool modified = true);
inline Value Normalize(Value value, char type) {
  if (type == 'I' || type == 'F') return Value::Int(value.i());
  switch (type) {
    case 'L': case '[': return Value::Ref(value.ref());
    case 'J': case 'D': return Value::Bits(value.bits());
    case 'Z': return Value::Int(value.i() & 1);
    case 'B': return Value::Int(static_cast<int8_t>(value.i()));
    case 'C': return Value::Int(static_cast<uint16_t>(value.i()));
    case 'S': return Value::Int(static_cast<int16_t>(value.i()));
    default: return Value::Int(value.i());
  }
}

struct Field {
  Class* owner;
  std::string name;
  std::string type;
  char value_type;
  bool is_static;
  bool young_root_tracked = false;
  bool native_root_exposed = false;
  uint32_t flags;
  size_t slot;
  Value value;
};

struct MemberCache {
  void* resolved = nullptr;  // Field, class or string, as determined by the site's opcode.
  Class* receiver = nullptr;
};

struct InvokeRegisters {
  InvokeRegisters(const art::Instruction& instruction, bool range);
  uint32_t operator[](size_t i) const { return range ? first + i : registers[i]; }
  size_t size() const { return count; }

  bool range;
  uint8_t count;
  uint16_t first = 0;
  // The non-range DEX format encodes each register in four bits.
  std::array<uint8_t, art::Instruction::kMaxVarArgRegs> registers{};
};

struct InvokeCache {
  struct Dispatch {
    Class* receiver = nullptr;
    Method* target = nullptr;
  };

  InvokeCache(InvokeRegisters operands, bool moves_result) : operands(operands), moves_result(moves_result) {}

  InvokeRegisters operands;
  bool moves_result;
  Class* owner = nullptr;
  Method* declaration = nullptr;
  std::array<Dispatch, 4> receivers{};
  unsigned replacement = 0;
};

#ifdef __EMSCRIPTEN__
struct DexWasmEntry {
  uint32_t frame_bytes;
  uint32_t registers;
  uint32_t first_arg;
  uint32_t direct_returns = 0;
  uint32_t direct_return_wraps = 0;
  bool inline_eligible;
  std::vector<std::pair<uint32_t, uint32_t>> handlers;
  DexWasmRootMap roots;
};

struct DexWasmCacheCandidate {
  Method* method;
  bool has_monitors;
  std::vector<uint8_t> body;
  std::vector<DexWasmCapture> captures;
};
#endif

struct MethodCodeCache {
  struct CharArrayScan {
    uint32_t backedge;
    unsigned index, limit, array, match;
    int32_t second, third;
  };

  MethodCodeCache(const art::DexFile& dex, const art::dex::CodeItem* item);
  void VerifyRegisters(Runtime& runtime, const Method& method);
  void PrepareSites();

  art::CodeItemDataAccessor code;
  bool normalizes_text = false;
  std::vector<uint8_t> instruction_widths;
  std::vector<uint32_t> site_indices;
  std::vector<MemberCache> members;
  std::vector<InvokeCache> invokes;
  std::vector<CharArrayScan> char_array_scans;
#ifdef __EMSCRIPTEN__
  std::unique_ptr<DexWasmEntry> jit_entry;
  uint64_t jit_pending_until = 0;
#endif
  bool sites_prepared = false;
};

struct Method {
  Class* owner;
  std::string name;
  std::string signature;
  std::string shorty;
  uint32_t flags;
  uint32_t index = 0;
  const art::dex::CodeItem* code = nullptr;
  Builtin builtin;
  NativeThunk native = nullptr;
  std::function<Value(Object*, std::span<const Value>)> compiled;
  MethodStats stats;
  std::unique_ptr<MethodCodeCache> code_cache;
  size_t virtual_slot = SIZE_MAX;  // Index into a non-interface receiver's dispatch table.
#ifdef __EMSCRIPTEN__
  uint32_t jit_slot = 0;
  DexWasmEntry* jit_entry = nullptr;  // Owned by code_cache once installed.
  uint32_t jit_loop_credit = 0;
  uint8_t jit_backedges = 0;
  uint8_t jit_kind = 0;
  bool jit_attempted = false;
  bool jit_pending = false;

  uint64_t DirectJitCalls() const {
    return jit_entry ? (uint64_t{jit_entry->direct_return_wraps} << 32) + jit_entry->direct_returns : 0;
  }
#endif

  MethodStats ReportStats() const;
  bool IsStatic() const { return (flags & art::kAccStatic) != 0; }
  bool IsNative() const { return (flags & art::kAccNative) != 0; }
  bool IsAbstract() const { return (flags & art::kAccAbstract) != 0; }
  bool IsVirtual() const;
  std::string QualifiedName() const;
};

enum class LinkState { Unlinked, Linking, Linked, Failed };
enum class InitState { Uninitialized, Initializing, Initialized, Failed };

struct Class {
  static constexpr uint8_t kNotPrimitiveArray = 0xff;

  std::string descriptor;
  char kind = 'L';
  char array_element_kind = '\0';  // The DEX get/put opcode category.
  uint8_t primitive_array_shift = kNotPrimitiveArray;
  std::string_view builtin_generic_signature;
  std::string_view fallback_boot_superclass;
  std::span<const std::string_view> optional_boot_interfaces;
  const art::DexFile* dex = nullptr;
  uint16_t definition = 0;
  uint32_t flags = 0;
  std::string superclass_descriptor;
  std::vector<std::string> interface_descriptors;
  Class* super = nullptr;
  Class* component = nullptr;
  std::vector<Class*> interfaces;
  std::vector<const Class*> superclasses;  // From Object to the immediate superclass.
  std::vector<Class*> all_interfaces;
  LinkState link_state = LinkState::Unlinked;
  InitState init_state = InitState::Uninitialized;
  Object* initialization_lock = nullptr;
  size_t instance_slots = 0;
  std::vector<uint32_t> reference_slots;
  uint64_t native_calls = 0;
  std::map<std::string, Field> fields;
  std::vector<Field*> field_order;
  std::vector<Field*> static_references;
  std::map<std::string, Method> methods;
  using VirtualEntry = std::pair<std::string_view, Method*>;
  // Keys refer to the owning class's declared method keys. Subclasses keep
  // only changes to the inherited table, including a null to hide a default.
  std::vector<VirtualEntry> vtable;
  std::vector<Method*> virtual_methods;
#ifdef __EMSCRIPTEN__
  const Class* const* jit_superclasses = nullptr;
  Method* const* jit_virtual_methods = nullptr;
  uint32_t jit_super_depth = 0;
#endif
  std::unordered_map<Method*, Method*> itable;
  Object* mirror = nullptr;
  Object* failure = nullptr;
  bool roots_tracked = false;

  bool IsArray() const { return kind == '['; }
  bool IsPrimitiveArray() const { return primitive_array_shift != kNotPrimitiveArray; }
  bool IsInterface() const { return (flags & art::kAccInterface) != 0; }
  bool IsPrimitive() const { return !IsReference(kind); }
  Method* FindVirtual(std::string_view key) const;
};

struct HashEntries {
  using Order = std::list<Object*>;
  Order order;
  std::unordered_multimap<int32_t, Order::iterator> buckets;
  size_t initial_capacity = 0;
  bool access_order = false;
};

struct Object {
  // The guest JNI bridge also assigns this slot directly when saving a
  // pending exception on an attached Java thread. It is the first member
  // so the assignment operator can recover the owning Object.
  class Payload {
   public:
    Payload() = default;
    Payload(Value value) : value_(value) {}
    Payload& operator=(const Payload& other) noexcept;
    Value Get() const { return value_; }
    Object* ref() const { return value_.ref(); }

   private:
    Value value_;
  } payload;
  Class* type = nullptr;
  Class* represented_class = nullptr;  // Set for java.lang.Class instances.
  union {
    Method* reflected_method = nullptr;
    Field* reflected_field;
  };
  Object* weak_referent = nullptr;
  Object* weak_queue = nullptr;
  union {
    Object* next_free = nullptr;  // Free or retired slot.
    size_t heap_index;           // Allocated slot.
  };
  enum class GcShape : uint8_t { NoReferenceFields, ReferenceFields, ReferenceArray, PrimitiveArray };
  GcShape gc_shape = GcShape::NoReferenceFields;
  bool weak_enqueued = false;
  bool dex_literal = false;
  bool read_only = false;
  bool stack_at_construction = false;
  uint8_t dirty_old = 0;
  bool has_native_resources = false;
  unsigned monitor_depth = 0;
  Object* monitor_owner = nullptr;
  uint32_t modifications = 0;
  int32_t text_hash = 0;
  std::vector<Value> fields;
  std::vector<Value> native_values;  // State used by builtins on non-array objects.
  std::u16string text;
  GcHeap* heap = nullptr;
  struct FreeArrayData {
    void operator()(void* data) const { std::free(data); }
  };
  std::unique_ptr<void, FreeArrayData> array_storage;
  // The length also covers arrays backed by guest memory, which have no host data pointer.
  void* jit_elements_data = nullptr;
  uint32_t jit_elements_len = 0;
#ifdef __EMSCRIPTEN__
  Value* jit_fields_data = nullptr;
  const char16_t* jit_text_data = nullptr;
  uint32_t jit_text_len = 0;
#endif

  void ResizeFields(size_t size) {
    fields.resize(size);
#ifdef __EMSCRIPTEN__
    jit_fields_data = fields.data();
#endif
  }
  void AllocateArrayElements(uint32_t length);
  size_t ArrayLength() const { return jit_elements_len; }
  bool HasArrayData() const { return jit_elements_data != nullptr; }
  std::span<uint8_t> PrimitiveArrayBytes() {
    assert(type->IsPrimitiveArray());
    return {static_cast<uint8_t*>(jit_elements_data),
            HasArrayData() ? ArrayLength() << type->primitive_array_shift : 0};
  }
  std::span<const uint8_t> PrimitiveArrayBytes() const {
    assert(type->IsPrimitiveArray());
    return {static_cast<const uint8_t*>(jit_elements_data),
            HasArrayData() ? ArrayLength() << type->primitive_array_shift : 0};
  }
  std::span<Object* const> ReferenceArray() const {
    assert(type->IsArray() && !type->IsPrimitiveArray());
    return {static_cast<Object* const*>(jit_elements_data), ArrayLength()};
  }
  std::vector<Value> CopyReferenceValues() const;

  template<class T> T* ArrayDataAs() { return static_cast<T*>(jit_elements_data); }
  template<class T> const T* ArrayDataAs() const { return static_cast<const T*>(jit_elements_data); }
  uint8_t* ByteArrayData() { return ArrayDataAs<uint8_t>(); }
  const uint8_t* ByteArrayData() const { return ArrayDataAs<uint8_t>(); }
  char16_t* CharArrayData() { return ArrayDataAs<char16_t>(); }
  const char16_t* CharArrayData() const { return ArrayDataAs<char16_t>(); }
  int32_t* IntArrayData() { return ArrayDataAs<int32_t>(); }
  const int32_t* IntArrayData() const { return ArrayDataAs<int32_t>(); }
  float* FloatArrayData() { return ArrayDataAs<float>(); }
  const float* FloatArrayData() const { return ArrayDataAs<float>(); }
  int64_t* LongArrayData() { return ArrayDataAs<int64_t>(); }
  const int64_t* LongArrayData() const { return ArrayDataAs<int64_t>(); }
  double* DoubleArrayData() { return ArrayDataAs<double>(); }
  const double* DoubleArrayData() const { return ArrayDataAs<double>(); }
  Value GetArrayElement(size_t i) const;
  void SetArrayElement(size_t i, Value value);
  void SetReferenceElement(size_t i, Object* value);
  void FillReferenceElements(size_t first, size_t count, Object* value);
  void CopyReferenceElements(size_t first, std::span<Object* const> source);
  void SetField(size_t slot, Value value);
  void SetNativeValue(size_t slot, Value value);
  void AppendNativeValue(Value value);
  void SetWeakReferent(Object* value);
  void SetWeakQueue(Object* value);

  void SyncJitText() {
    text_hash = 0;
#ifdef __EMSCRIPTEN__
    jit_text_data = text.data();
    jit_text_len = static_cast<uint32_t>(text.size());
#endif
  }
  void SetText(std::u16string value) {
    text = std::move(value);
    SyncJitText();
  }
  int32_t StringHashCode() noexcept;

  std::unique_ptr<HashEntries> table;
  struct TraceFrame {
    const Method* method;
    uint32_t dex_pc;
  };
  std::unique_ptr<std::vector<TraceFrame>> exception_stack;
  const std::u16string* interned_key = nullptr;

 private:
  void RememberReference(Object* value) noexcept;
  std::span<Object*> MutableReferenceArray() {
    assert(type->IsArray() && !type->IsPrimitiveArray());
    return {static_cast<Object**>(jit_elements_data), ArrayLength()};
  }
};

class DirectBufferMemory {
 public:
  explicit DirectBufferMemory(size_t size) : size(size) {}
  virtual ~DirectBufferMemory() = default;
  virtual bool Read(size_t offset, std::span<uint8_t> bytes) const = 0;
  virtual bool Write(size_t offset, std::span<const uint8_t> bytes) = 0;
  virtual uint64_t GuestAddress() const { return 0; }
  virtual uint64_t Address() const { return GuestAddress(); }
  const size_t size;
};

using DirectArrays = std::unordered_map<const Object*, std::unique_ptr<DirectBufferMemory>>;
struct ZlibStream;
struct TlsClient;

struct DirectBufferView {
  std::unique_ptr<DirectBufferMemory>* backing;
  size_t offset;
  int32_t capacity;
};

class ClassLinker {
 public:
  explicit ClassLinker(Runtime& runtime) : runtime_(runtime) {}
  void LoadDexFile(const std::string& path, bool fallback = false);
  void LoadDexFile(std::string location, std::vector<uint8_t> bytes, bool fallback = false);
  void LoadDexArchive(std::string location, std::span<const uint8_t> bytes, bool fallback = false);
  void LoadApkDexFiles(const std::string& path, bool fallback);
  std::optional<std::vector<uint8_t>> ReadApkResource(std::string_view name) const;
  DexStats GetDexStats() const;
  std::span<const std::unique_ptr<const art::DexFile>> LoadedDexFiles() const { return dex_files_; }
  std::string DexLocation(std::string_view descriptor) const;
  Class& Define(std::string_view name, std::string_view super, uint32_t flags = 0,
                std::initializer_list<std::string_view> interfaces = {});
  Field& AddField(Class& cls, std::string_view name, std::string_view type, bool is_static,
                  Value initial = {});
  Method& AddMethod(Class& cls, std::string_view name, std::string_view signature, uint32_t flags,
                    Builtin builtin = {}, std::string_view shorty = {});
  void AddBootNative(std::string_view owner, std::string_view name, std::string_view signature,
                     Builtin builtin);
  Class& Resolve(std::string_view descriptor);
  const Class* FindLinkedClass(std::string_view descriptor) const;
  bool HasClass(std::string_view descriptor) const;
  void Initialize(Class& cls);
  void ResumeInitialization(std::span<Class* const> chain, const std::function<void()>& resume);
  Method& FindMethod(Class& cls, std::string_view name, std::string_view signature, bool is_static,
                     bool dex_direct_invoke = false);
  Method& VirtualMethod(Class& receiver, Method& method);
  // Native callers may keep writable aliases to exposed static slots.
  Field& FindField(Class& cls, std::string_view name, std::string_view type, bool is_static,
                   bool expose_static = true);
  bool IsAssignable(const Class& target, const Class& source) const;
  void StoreStatic(Field& field, Value value);
  void SetClassRoot(Class& cls, Object*& slot, Object* value);
  void VisitRoots(const std::function<void(Object*)>& mark, bool major) const;
  void PruneYoungRoots();
  void VerifyYoungRoots() const;

 private:
  void TrackRoots(Class& cls);
  void ExposeStaticRoot(Field& field);
  void RunInitializer(Class& cls, std::span<Class* const> dependencies,
                      const std::function<void()>& resume);
  struct DexClass {
    uint32_t offset;
    uint32_t length;
    uint16_t slot;
    uint16_t definition;
  };
  struct DexSlot {
    std::string location;
    size_t bytes = 0;
    size_t definitions = 0;
    const art::DexFile* dex = nullptr;
    ZipEntry64 entry{};
    size_t number = 0;
    size_t cache_index = SIZE_MAX;
  };
  struct DexIndex {
    std::vector<char> descriptors;
    std::vector<DexClass> classes;
    std::vector<DexSlot> slots;
    std::shared_ptr<ZipArchive> archive;
    bool fallback = false;
    bool cache = false;

    std::string_view Descriptor(const DexClass& entry) const {
      return {descriptors.data() + entry.offset, entry.length};
    }
    void Add(std::string_view descriptor, uint16_t slot, uint16_t definition);
  };
  struct DexMatch {
    size_t index;
    DexClass entry;
  };
  struct DescriptorHash {
    using is_transparent = void;
    size_t operator()(std::string_view name) const noexcept {
      return std::hash<std::string_view>{}(name);
    }
  };
  using DexFiles = std::vector<std::unique_ptr<const art::DexFile>>;

  void AddDexIndex(DexIndex index, bool store_directory = false);
  std::optional<DexMatch> FindDexClass(std::string_view descriptor) const;
  const art::DexFile* Materialize(const DexMatch& match);
#ifdef __EMSCRIPTEN__
  static bool ReadClassDirectory(DexIndex& index);
  static void StoreClassDirectory(const DexIndex& index);
#endif
  void Link(Class& cls);
  void LoadMembers(Class& cls);
  void InitializeConstants(Class& cls);
  Runtime& runtime_;
  DexFiles dex_files_;
  std::vector<std::string> apk_paths_;
  std::vector<DexIndex> dex_indices_;
  std::unordered_map<std::string, Class, DescriptorHash, std::equal_to<>> classes_;
  std::vector<Class*> rooted_classes_;
  std::vector<Field*> native_static_roots_;
  std::vector<Field*> young_static_roots_;
  std::vector<Object* const*> young_class_roots_;
  std::map<std::string, std::map<std::string, Builtin>, std::less<>> boot_natives_;
  size_t linked_dex_classes_ = 0;
};

struct RootScope {
  explicit RootScope(Runtime& runtime, std::span<const Value> borrowed = {},
                     Object* receiver = nullptr);
  ~RootScope();
  RootScope(const RootScope&) = delete;
  RootScope& operator=(const RootScope&) = delete;

  Value Hold(Value value) { values.push_back(value); return value; }
  Object* Hold(Object* object) { return Hold(Value::Ref(object)).ref(); }

  Runtime& runtime;
  RootScope* previous;
  std::span<const Value> borrowed;
  Object* receiver;
  std::vector<Value> values;
  Class* declaring_class = nullptr;
};

class GcHeap {
 public:
  // A null value records a mutation without checking its target.
  void WriteBarrier(Object* holder, Object* value) noexcept {
    if (holder && holder->heap_index < old_end_ && !holder->dirty_old &&
        (!value || value->heap_index >= old_end_)) {
      assert(remembered_.size() < remembered_.capacity());
      remembered_.push_back(holder);
      holder->dirty_old = 1;
    }
  }
  const size_t* OldEndAddress() const { return &old_end_; }
  bool IsYoung(const Object* object) const { return object && object->heap_index >= old_end_; }
  void VerifyRememberedSet() const;
  Object* Allocate(Runtime& runtime, Class& cls);
  Object* TryAllocate(Runtime& runtime, Class& cls) noexcept;
  bool ShouldCollect(size_t interval) const;
  void CollectIfNeeded(Runtime& runtime);
  void SetLatencySensitive(bool active);
  GcStats Collect(Runtime& runtime);
  bool IsLiveForCollection(const Object* object) const;
  bool RecoverAllocation(Runtime& runtime);
  GcStats Stats() const;
  size_t ObjectCapacity() const { return slabs_.size() * kSlabSize; }
  size_t LastMinorOldObjectsTraced() const { return last_minor_old_objects_traced_; }

 private:
  Object* AllocateFromFreeList(Class& cls);
  void Collect(Runtime& runtime, bool major, bool reclaim_immediately);
  void Retire(Runtime& runtime, Object* object);
  void ReclaimRetired(std::optional<size_t> reuse_fields = std::nullopt);
  void ReclaimPending();
  void SweepMinor(Runtime& runtime, size_t promotion_limit);
  void SweepMajor(Runtime& runtime);
  void RememberPromotedObjects(size_t previous_old_end);
  bool IsMarked(size_t index) const;
  static constexpr size_t kSlabSize = 256;
  static constexpr size_t kMaxMinorHeadroom = 64 * 1024;
  std::vector<std::unique_ptr<Object[]>> slabs_;
  // Old objects, two batches of survivors (oldest first), then new allocations.
  std::vector<Object*> allocated_;
  size_t old_end_ = 0;
  size_t promotion_end_ = 0;  // End of the older survivor batch.
  size_t survivor_end_ = 0;
  size_t last_major_live_ = 0;
  size_t last_minor_old_objects_traced_ = 0;
  size_t minor_headroom_ = kMaxMinorHeadroom;
  size_t playback_minor_headroom_ = kMaxMinorHeadroom;
  bool latency_sensitive_ = false;
  bool verify_remembered_set_ = std::getenv("WA_GC_VERIFY_REMEMBERED_SET") != nullptr;
  size_t trace_begin_ = 0;
  size_t old_literal_end_ = 0;
  size_t promotion_literal_end_ = 0;
  size_t survivor_literal_end_ = 0;
  std::vector<uint64_t> marks_;
  std::vector<Object*> worklist_;
  std::vector<Object*> remembered_;
  std::vector<Object*> weak_references_;
  mutable std::vector<double> pause_ms_;
  mutable std::vector<double> minor_pause_ms_;
  mutable size_t summarized_pauses_ = 0;
  mutable double pause_p95_ms_ = 0;
  mutable double minor_pause_p95_ms_ = 0;
  Object* free_ = nullptr;
  Object* retired_ = nullptr;
  GcStats stats_;
};

inline void Object::RememberReference(Object* value) noexcept {
  if (value) heap->WriteBarrier(this, value);
}

inline Object::Payload& Object::Payload::operator=(const Payload& other) noexcept {
  static_assert(std::is_standard_layout_v<Object> && offsetof(Object, payload) == 0);
  auto* holder = reinterpret_cast<Object*>(this);
  holder->RememberReference(other.ref());
  value_ = other.value_;
  return *this;
}

inline void Object::SetField(size_t slot, Value value) {
  RememberReference(value.ref());
  fields[slot] = value;
}

inline void Object::SetNativeValue(size_t slot, Value value) {
  RememberReference(value.ref());
  native_values[slot] = value;
}

inline void Object::AppendNativeValue(Value value) {
  RememberReference(value.ref());
  native_values.push_back(value);
}

inline void Object::SetWeakReferent(Object* value) {
  RememberReference(value);
  weak_referent = value;
}

inline void Object::SetWeakQueue(Object* value) {
  RememberReference(value);
  weak_queue = value;
}

inline void Object::SetReferenceElement(size_t i, Object* value) {
  RememberReference(value);
  MutableReferenceArray()[i] = value;
}

struct Runtime {
  explicit Runtime(Options options);
  ~Runtime();
  void InstallBootClasses();
  // The sandboxed Android device profile has four virtual CPUs.
  int32_t ProcessorCount() const { return options.sandboxed_files ? 4 : 1; }
  enum class DexExit : uint8_t { Returned, Exception, WorkerSuspended, ForegroundPaused, LoopSuspended };
  struct CallDepth {
    size_t& depth;
    explicit CallDepth(size_t& depth) : depth(depth) { ++depth; }
    ~CallDepth() { --depth; }
  };
  struct SuspendedFrame {
    Method* method;
    uint32_t dex_pc;
    std::vector<Value> slots;
    std::vector<Value> monitors;
    Object* method_monitor = nullptr;
    bool repeat_instruction = false;
    char reflected_return = 0;
    const Method* proxy_return = nullptr;
    Object* constructed_result = nullptr;
    bool repeat_after_child = false;
    std::vector<Class*> initializers;
  };
  struct ReflectionCall {
    const ReflectionCall* caller;
    size_t depth;
    char return_type;
    const Method* proxy_method = nullptr;
    Object* constructed_result = nullptr;
  };
  const ReflectionCall* reflection_call = nullptr;
  struct ScopedReflectionCall {
    Runtime& runtime;
    const ReflectionCall frame;

    ScopedReflectionCall(Runtime& vm, char type, const Method* proxy = nullptr, Object* constructed = nullptr)
        : runtime(vm), frame{vm.reflection_call, vm.call_depth, type, proxy, constructed} {
      runtime.reflection_call = &frame;
    }
    ~ScopedReflectionCall() { runtime.reflection_call = frame.caller; }
    ScopedReflectionCall(const ScopedReflectionCall&) = delete;
    ScopedReflectionCall& operator=(const ScopedReflectionCall&) = delete;
  };
  Value BoxReflectionResult(Value value, char type);
  Value UnboxProxyResult(Value value, const Method& method);

  template<class InvokeTarget> Value ProxyCall(const Method& method, const InvokeTarget& invoke_target) {
    const ScopedReflectionCall reflect(*this, 0, &method);
    return UnboxProxyResult(invoke_target(), method);
  }

  template<class InvokeTarget> Value ReflectiveCall(char type, const InvokeTarget& invoke_target,
                                                    Object* constructed = nullptr) {
    const ScopedReflectionCall reflect(*this, type, nullptr, constructed);
    Value result;
    try {
      result = invoke_target();
    } catch (const ManagedException&) {
      Fail("Ljava/lang/reflect/InvocationTargetException;", {}, exception);
    }
    return constructed ? Value::Ref(constructed) : BoxReflectionResult(result, type);
  }
  template<bool dex_caller = false>
  [[gnu::always_inline]] Value Invoke(Method& method, Object* receiver, std::span<const Value> args) {
    if (args.size() + 1 != method.shorty.size())
      Fail("Ljava/lang/VerifyError;", "Wrong argument count for " + method.QualifiedName());
    if (call_depth >= options.max_call_depth) Fail("Ljava/lang/StackOverflowError;");
    if (!method.IsStatic()) NonNull(receiver);
    constexpr auto monitor = art::kAccSynchronized | art::kAccDeclaredSynchronized;
    if (method.code && !(method.flags & monitor) &&
        (!method.IsStatic() || method.owner->init_state == InitState::Initialized)) {
#ifdef __EMSCRIPTEN__
      if (method.jit_slot && inline_caches) {
        CallDepth depth(call_depth);
        ++method.stats.invocations;
        const Value result = InvokeDexWasm(method, receiver, args);
        if constexpr (!dex_caller) PropagateDexExit();
        return result;
      }
#endif
      if (!method.compiled && !ShouldPromoteOnInvoke(method)) {
        CallDepth depth(call_depth);
        ++method.stats.invocations;
        ++method.stats.interpreted;
        const Value result = Interpret(method, receiver, args);
        if (dex_exit == DexExit::Returned) ++method.stats.returned;
        if constexpr (!dex_caller) PropagateDexExit();
        return result;
      }
    }
    return InvokeSlow(method, receiver, args, dex_caller);
  }
  Value InvokeCompiled(Method& method, Object* receiver, std::span<const Value> args) {
    Value result = method.compiled(receiver, args);
    ++tier1.calls;
    ++method.stats.tier1_hits;
    ++method.stats.returned;
    return result;
  }
  Value InvokeSlow(Method& method, Object* receiver, std::span<const Value> args, bool dex_caller);
  void SetDexException(Object* throwable);
  Value SetDexException(std::string_view type, std::string_view message);
  [[noreturn, gnu::noinline]] void ThrowDexExit();
  void PropagateDexExit() {
    if (dex_exit != DexExit::Returned) [[unlikely]] ThrowDexExit();
  }
  DexExit dex_exit = DexExit::Returned;
  bool ShouldPromoteOnInvoke(const Method& method) const {
#ifdef __EMSCRIPTEN__
    if (UsesDexWasmJit()) {
      if (method.jit_pending) return !DeferDexWasmFlush() &&
          method.stats.invocations + 1 >= method.code_cache->jit_pending_until &&
          tier1.compile_ms < jit_compile_limit_ms;
      return ShouldPromoteDex(method, method.stats.invocations + 1);
    }
#endif
    return method.stats.invocations + 1 == options.hotness_threshold && options.install_wasm;
  }
  [[gnu::always_inline]] Value Interpret(Method& method, Object* receiver, std::span<const Value> args,
                                        std::span<const SuspendedFrame> suspended = {}) {
    if (BootProfile::active) [[unlikely]] return InterpretProfiled(method, receiver, args, suspended);
    return InterpretCode(method, receiver, args, suspended);
  }
  Value InterpretProfiled(Method& method, Object* receiver, std::span<const Value> args,
                          std::span<const SuspendedFrame> suspended);
  Value InterpretCode(Method& method, Object* receiver, std::span<const Value> args,
                      std::span<const SuspendedFrame> suspended);
  MethodCodeCache& GetCodeCache(Method& method);
  Value InterpretFrame(Method& method, ShadowFrame& frame, uint32_t& pc,
                       std::span<const SuspendedFrame> suspended, bool entry_checkpoint = true);
  Value ResumeSuspendedLoop(std::span<const SuspendedFrame> frames, bool dex_caller = false);
  Value DispatchMainMessage(Object& looper, Value now);
  void SuspendMainLooper();
  void StartThread(Object* thread);
  bool HasThread(const Object* thread) const;
  bool WakeThread(Object* thread, bool interrupt);
  bool EnqueueReference(Object& reference);
  bool HoldsMonitor(const Object& monitor) const;
  void EnterMonitor(Object& monitor, std::optional<size_t> native_frames);
  void ExitMonitor(Object& monitor);
  void ReleaseMonitor(Object& monitor);
  void UnwindFrameMonitor(Object& monitor);
  void NotifyWaiters(Object& monitor, bool all);
  bool WaitOnMonitor(Object& monitor, std::optional<int64_t> timeout);
  static constexpr auto kManagedWaitSlice = std::chrono::milliseconds(2);
  void RunReadyThreads(const Value* park_permit = nullptr, const Value* interrupt_flag = nullptr,
                       const Object* awaited_monitor = nullptr,
                       std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::time_point::max(),
                       const Object* preferred_thread = nullptr, bool cpu_timed = false);
  std::optional<std::chrono::steady_clock::time_point> RunReadyNativeThreads(
      NativeWorkerMode mode = NativeWorkerMode::All,
      std::chrono::milliseconds budget = std::chrono::milliseconds(5), bool allow_callbacks = true);
  std::optional<std::chrono::steady_clock::time_point> RunNativeWorkers(
      std::chrono::milliseconds budget, bool allow_callbacks, NativeWorkerMode mode);
  std::optional<std::chrono::steady_clock::time_point> NextThreadWakeup() const;
  std::optional<int32_t> ObserveBrowserNetwork() const;
  void WaitUntil(std::chrono::steady_clock::time_point until, std::optional<int32_t> network_signal);
  void Promote(Method& method);
  Object* AllocateUninitialized(Class& type);
  Object* NewObject(Class& cls, Method& constructor, std::span<const Value> args,
                    bool reflected_constructor = false);
  Object* NewArray(Class& cls, int32_t length);
  Object* NewNonMovableArray(Class& cls, int32_t length);
  Object* NewString(std::u16string text);
  Object* Intern(Object* string);
  Object* InternLiteral(std::u16string text);
  Object* ClassObject(Class& cls);
  Object& NonNull(Object* object) {
    if (!object) Fail("Ljava/lang/NullPointerException;");
    return *object;
  }
  size_t ArrayLength(const Object& array) const { return array.ArrayLength(); }
  Value ArrayElement(const Object& array, int32_t index);
  void StoreArrayElement(Object& array, int32_t index, Value value);
  void ReadPrimitiveArray(const Object& array, size_t byte_offset, std::span<uint8_t> bytes);
  void WritePrimitiveArray(Object& array, size_t byte_offset, std::span<const uint8_t> bytes);
  void CopyArrayElements(Object& to, size_t dst, const Object& from, size_t src, size_t count);
  DirectBufferMemory* DirectArray(const Object& array) const;
  Object* NewReflectedMethod(Method& method, uint64_t guest_address = 0);
  Object* NewDirectBuffer(int32_t capacity, std::unique_ptr<DirectBufferMemory> memory = {});
  std::optional<DirectBufferView> DirectBuffer(Object* buffer);
  GuestNativeLibraries* NativeLibraries();
  std::optional<std::string> GetEnvironment(std::string_view name);
  void SetEnvironment(std::string_view name, std::string_view value, bool overwrite);
  void ReleaseGuestNativeSource() noexcept;
  Object* MakeException(std::string_view type, std::string_view message);
  void CaptureThrowableStack(Object& throwable);
  void AppendExceptionFrame(const Method& method, uint32_t pc);
  [[noreturn]] void Fail(std::string_view type, std::string_view message = {}, Object* cause = nullptr);
  [[noreturn]] void Throw(Object* exception);
  std::string ExceptionSummary() const;
  static std::string DescribeException(const Object* thrown);
  std::vector<std::string> ExceptionStackTrace() const;

  decltype(Options::system_properties) system_properties;
  decltype(Options::environment) environment;
  const Options options;
  Tier1Stats tier1;
  std::optional<GuestProcessExit> process_exit;
  Object* uncaught_exception = nullptr;
  void CheckProcessExit() const {
    if (process_exit) [[unlikely]] throw *process_exit;
  }
  HostAddressLookup host_address_lookup = nullptr;
  HostStreamSockets host_stream_sockets{};
  uint32_t target_sdk_version = 10'000;
  float target_heap_utilization = 0.75f;
  uint64_t native_allocated_bytes = 0;
  std::vector<std::u16string> hidden_api_exemptions;
  std::vector<int64_t> disabled_compat_changes;
  ClassLinker linker;
  GcHeap heap;
  std::unique_ptr<JniBridge> jni;
  GuestNativeFactory guest_native_factory = nullptr;
  std::shared_ptr<const void> guest_native_source;
  std::unique_ptr<GuestNativeLibraries> guest_native;
#ifdef __EMSCRIPTEN__
  std::shared_ptr<system::AudioWorkerJni> audio_worker_jni;
#endif
  std::function<void(std::string_view)> guest_library_observer;
  std::unique_ptr<DirectArrays> direct_arrays;
  DirectArrays& GetDirectArrays() {
    if (!direct_arrays) direct_arrays = std::make_unique<DirectArrays>();
    return *direct_arrays;
  }
  struct GuestFile {
    std::vector<uint8_t> bytes;
    int64_t last_modified;
    Vm::FileReader reader;
    uint64_t backing_size = 0;
    Vm::FileSnapshot snapshot;

    mutable wa::FutexMutex mutex;

    uint64_t Size() const {
      std::lock_guard lock(mutex);
      return reader ? backing_size : bytes.size();
    }
    int64_t ReadAt(void* output, size_t count, uint64_t offset) const;
  };

  struct FileHandle {
    explicit FileHandle(std::shared_ptr<wa_kern_fd_table_t> table) : table(std::move(table)) {}
    ~FileHandle();
    void Bind(int32_t number);
    fd::DescriptorPtr Pin() const;
    uint64_t Size() const;
    int64_t Position() const;
    int64_t Seek(int64_t position) const;

    const std::shared_ptr<wa_kern_fd_table_t> table;
    int32_t number = -1;
    std::weak_ptr<fd::Descriptor> entry;
  };
  using FileHandlePtr = std::shared_ptr<FileHandle>;
  const std::shared_ptr<wa_kern_fd_table_t> fds;
  mutable std::recursive_mutex guest_files_mutex;
  mutable wa::FutexMutex file_handles_mutex;
  std::string app_data_directory;
  std::string app_data_backing;
  bool IsAppDataPath(std::string_view path) const {
    std::lock_guard lock(guest_files_mutex);
    return !app_data_directory.empty() && path.starts_with(app_data_directory) &&
        (path.size() == app_data_directory.size() || path[app_data_directory.size()] == '/') &&
        !read_only_paths.contains(path);
  }
  std::string AppDataBackingPath(std::string_view path) const;
  std::string AppDataGuestPath(std::string_view path) const;
  // An empty pointer denotes a directory. Open descriptions keep unlinked files alive.
  std::map<std::string, std::shared_ptr<GuestFile>, std::less<>> guest_files{{"/", {}}};
  std::set<std::string, std::less<>> read_only_paths;
  struct MountedFile {
    uint64_t size = 0;
    bool directory = false;
    Vm::FileReader read;
  };
  std::optional<MountedFile> FindGuestFile(std::string_view path) const;
  std::optional<std::span<const uint8_t>> ReadGuestFile(std::string_view path) const;
  FileHandlePtr FindFileHandle(const Object* object);
  bool CloseFileHandle(const Object* object);
  std::unordered_map<const Object*, FileHandlePtr> file_handles;
  std::unordered_map<const Object*, std::shared_ptr<ZlibStream>> zlib_streams;
  std::unordered_map<const Object*, std::shared_ptr<TlsClient>> tls_clients;
  std::unordered_map<const Object*, FileHandlePtr> stream_sockets;
  std::unordered_map<const Object*, std::shared_ptr<const void>> regex_programs;
  RootScope* roots = nullptr;
  Object* exception = nullptr;
  struct InternedString {
    Object* object;
    const std::u16string* previous_key;
  };
  std::unordered_map<std::u16string, InternedString> interned;  // Weak entries.
  std::vector<Object*> dex_literals;
  Class* string_class = nullptr;
  std::array<Value, 2048> frame_registers;
  size_t register_top = 0;
  std::array<uint8_t, 256> executed_opcodes{};
  size_t call_depth = 0;
  struct ActiveTraceFrame {
    Method* method;
    const uint32_t* dex_pc;
    ActiveTraceFrame* caller;
    const RootScope* frame_roots;
    size_t depth;
#ifdef __EMSCRIPTEN__
    DexWasmFrame* jit_frame = nullptr;
#endif
    std::span<const Value> Monitors() const {
      return frame_roots ? std::span<const Value>(frame_roots->values) : std::span<const Value>{};
    }
  };
  ActiveTraceFrame* active_trace = nullptr;
  struct MethodMonitor {
    Object* object;
    size_t depth;
    const MethodMonitor* caller;
  };
  const MethodMonitor* method_monitor = nullptr;
  struct ClassInitialization {
    Class* type;
    size_t depth;
    const ClassInitialization* caller;
  };
  const ClassInitialization* class_initialization = nullptr;
  bool UnwindingSuspendedDispatch() const;
  struct LoopDispatch {
    ActiveTraceFrame* boundary;
    size_t depth;
  };
  const LoopDispatch* loop_dispatch = nullptr;
  std::vector<std::vector<SuspendedFrame>> suspended_loops;
  std::vector<SuspendedFrame> pending_loop_frames;
  std::optional<std::vector<SuspendedFrame>> CaptureSuspendedFrames(const LoopDispatch& dispatch,
      bool allow_monitors, size_t native_frames, bool budget_preemption = false, bool validate_only = false);
  bool TrySuspendMainDispatch(Object* monitor, std::chrono::steady_clock::time_point deadline,
                              bool waiting, size_t native_frames, Object* dependency = nullptr);
  bool CanSuspendWorker() const;
  bool TrySuspendWorker(std::optional<int64_t> delay_ns, bool interruptible, Object* monitor,
                        Object* acquire = nullptr, size_t native_frames = 1, bool parked = false);
  void CheckForegroundBudget();
  bool HasForegroundBudget() const {
    bool bounded = worker_deadline != std::chrono::steady_clock::time_point::max();
#ifdef __EMSCRIPTEN__
    bounded |= !active_worker && foreground_message_deadline.has_value();
    bounded |= options.browser_worker_scheduling && attached_native_callbacks;
#endif
    return bounded;
  }
#ifdef __EMSCRIPTEN__
  std::function<bool()> waiting_worker_frame_pending;
  std::function<void()> waiting_worker_frame_draw;
  bool drawing_waiting_worker_frame = false;
  void DrawWhileWorkerWaits();
  void CheckpointNativeProgress(std::chrono::steady_clock::time_point now);
  bool SuspendWorkerForDns(std::chrono::steady_clock::time_point deadline, int32_t observed);
  bool UsesDexWasmJit() const { return inline_caches && (options.wasm_jit || options.wasm_leaf_jit); }
  bool ShouldPromoteDex(const Method& method, uint64_t invocations) const;
  void PromoteDexWasm(Method& method, bool immediate = true);
  bool DeferDexWasmFlush() const {
    using Clock = std::chrono::steady_clock;
    return foreground_jit_deadline != Clock::time_point::max() && Clock::now() >= foreground_jit_deadline;
  }
  void FlushDexWasm();
  void FlushDexWasmCache();
  void GrowDexWasmFrames();
  Value InvokeDexWasm(Method& method, Object* receiver, std::span<const Value> args);
  Value ResumeDexWasmFast(Method& method, uint32_t pc, bool checkpoint);
  void ReleaseDexWasm();
  std::exception_ptr jit_unwind;
  uint32_t jit_dispatch_slot = 0;
  double jit_compile_limit_ms = std::numeric_limits<double>::infinity();
  std::chrono::steady_clock::time_point foreground_jit_deadline = std::chrono::steady_clock::time_point::max();
  uint32_t jit_throw_pc = 0;
  std::vector<Method*> jit_pending;
  std::unique_ptr<std::byte[]> jit_frame_storage;
  std::byte* jit_frame_top = nullptr;
  std::byte* jit_frame_end = nullptr;
  size_t jit_frame_requested = 0;
  // Fast entries do not call out or recurse. On a side exit the interpreter
  // copies this register file before running any managed code.
  std::vector<Value> jit_fast_slots;
  Value* jit_fast_slots_data = nullptr;
  uint32_t jit_next_slot = 1;
  std::vector<DexWasmCacheCandidate> jit_cache_pending;
  std::vector<uint8_t> jit_cache_scratch;
  std::vector<uint8_t> jit_install_bytes;
#endif
  struct MonitorWait {
    Object& monitor;
    Object* thread;
    MonitorWait* previous;
    bool ready = false;
  };
  MonitorWait* monitor_wait = nullptr;
  struct SuspendedMainDispatch {
    std::vector<SuspendedFrame> frames;
    Object* monitor;
    Object* thread;
    std::chrono::steady_clock::time_point deadline;
    uint32_t depth;
    bool ready = false;
    Object* dependency = nullptr;
  };
  std::optional<SuspendedMainDispatch> suspended_main_dispatch;
  bool unwinding_main_wait = false;
  struct WorkerSuspension {
    std::vector<SuspendedFrame> frames;
    std::optional<std::chrono::steady_clock::time_point> due;
    bool interruptible = false;
    Object* monitor = nullptr;
    Object* acquire = nullptr;
    bool parked = false;
  };
  void SaveWorkerSuspension(WorkerSuspension suspension);
  struct WorkerTurn;
  struct Worker {
    Object* thread;
    uint64_t wake_order = 0;
    std::vector<SuspendedFrame> frames;
    std::optional<std::chrono::steady_clock::time_point> due = std::chrono::steady_clock::time_point::min();
    bool interruptible = false;
    bool interrupted = false;
    bool parked = false;
    bool running = false;
    bool finished = false;
    Object* monitor = nullptr;
    Object* acquire = nullptr;
    Object* uncaught = nullptr;
    bool unwinding_for_suspend = false;
    const Object* releasing = nullptr;
    std::optional<WorkerSuspension> suspension;
    std::optional<dbt::ResumableHostCall::Wakeup> native_wakeup;
#ifdef __EMSCRIPTEN__
    uint32_t dns_request = 0;
    int32_t dns_observed = 0;
    std::chrono::steady_clock::time_point dns_deadline;
    bool NetworkChanged() const { return dns_request && BrowserDnsSignal() != dns_observed; }
#endif

    bool RunnableAt(std::chrono::steady_clock::time_point now) const {
      return !running && !finished && due && (!acquire || !acquire->monitor_depth) &&
          (*due <= now
#ifdef __EMSCRIPTEN__
           || NetworkChanged()
#endif
          );
    }
    void ApplySuspension();
  };
  Value InvokeAttachedCallback(const dbt::ResumableHostCall& call, Method& method, Object* receiver,
                               std::span<const Value> args);
  // Native traps own the wake deadlines and resume these frames through JNI.
  std::map<const Object*, Worker> attached_workers;
  std::list<Worker> workers;
  std::list<Worker>::iterator next_worker = workers.end();
  uint64_t worker_wake_order = 0;
  unsigned consecutive_worker_wakes = 0;
  Worker* active_worker = nullptr;
  const LoopDispatch* worker_dispatch = nullptr;
  const Value* worker_park_permit = nullptr;
  std::optional<std::chrono::steady_clock::time_point> foreground_message_deadline;
  std::chrono::steady_clock::time_point worker_deadline = std::chrono::steady_clock::time_point::max();
  bool worker_uses_cpu_time = false;
#ifdef __EMSCRIPTEN__
  std::chrono::steady_clock::time_point next_native_checkpoint{};
#endif
  unsigned worker_checkpoints = 0;
  unsigned attached_native_callbacks = 0;
  Field* current_thread_field = nullptr;
  bool gc_paused = false;
  bool inline_caches = true;
};

#ifdef __EMSCRIPTEN__
// The generated caller can link this record without constructing a C++ frame.
// Helper calls borrow its slots. A native entry keeps a ShadowFrame for monitors.
struct alignas(Value) DexWasmFrame {
  enum : uint32_t { kExceptionTraced = 1, kInterpreting = 2 };

  Runtime* runtime;
  Value* slots;
  ShadowFrame* shadow;
  Runtime::ActiveTraceFrame trace;
  uint32_t pc = 0;
  uint32_t flags = 0;

  Method& Target() const { return *trace.method; }
  std::span<Value> Slots() const { return {slots, size_t{Target().jit_entry->registers} + 2}; }
  std::span<const uint32_t> LiveReferences() const { return Target().jit_entry->roots.At(pc); }
  void ClearDeadReferences(std::span<Value> saved) const;
};
#endif

}  // namespace wa::interp
