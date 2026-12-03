#pragma once

#include <jni.h>

#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

struct addrinfo;
struct sockaddr;
struct wa_kern_fd_table;

namespace wa::interp {

struct Object;
struct Method;
class DirectBufferMemory;
struct Runtime;
struct RootScope;
using HostAddressLookup = int (*)(const char*, const char*, const addrinfo*, addrinfo**);
struct HostStreamSockets {
  int (*open)(const sockaddr*, size_t);
  int (*finish)(int);
  int (*set_option)(int, int, int, int);
  int (*shutdown)(int, int);
  int (*adopt)(wa_kern_fd_table*, int) = nullptr;
};

// References occupy their own slot, so primitive data is never traced as a pointer.
class Value {
 public:
  static Value Int(int32_t value) { return Bits(static_cast<uint32_t>(value)); }
  static Value Long(int64_t value) { return Bits(static_cast<uint64_t>(value)); }
  static Value Float(float value) { return Bits(std::bit_cast<uint32_t>(value)); }
  static Value Double(double value) { return Bits(std::bit_cast<uint64_t>(value)); }
  static Value Ref(Object* value) { return Value(0, value); }
  static Value Bits(uint64_t value) { return Value(value, nullptr); }

  Value() = default;
  uint64_t bits() const { return bits_; }
  int32_t i() const { return std::bit_cast<int32_t>(static_cast<uint32_t>(bits_)); }
  int64_t j() const { return std::bit_cast<int64_t>(bits_); }
  float f() const { return std::bit_cast<float>(static_cast<uint32_t>(bits_)); }
  double d() const { return std::bit_cast<double>(bits_); }
  Object* ref() const { return ref_; }
  static constexpr size_t BitsOffset() { return offsetof(Value, bits_); }
  static constexpr size_t ReferenceOffset() { return offsetof(Value, ref_); }

 private:
  Value(uint64_t bits, Object* ref) : bits_(bits), ref_(ref) {}
  uint64_t bits_ = 0;
  Object* ref_ = nullptr;
};

// A host engine installs the emitted, import-free module and returns a callable.
// The shorty gives the result type followed by the parameter types.
using CompiledMethod = std::function<Value(std::span<const Value>)>;
using InstallWasm = std::function<CompiledMethod(std::span<const uint8_t> module,
                                                 std::string_view export_name,
                                                 std::string_view shorty)>;
using NativeThunk = jvalue (*)(JNIEnv*, jobject, const jvalue*);

struct GuestNativeStats {
  std::string_view abi;
  size_t libraries = 0;
  uint64_t calls = 0;
  uint64_t callbacks = 0;
  uint64_t file_faults = 0;
  uint64_t jit_tier0_exits = 0;
  uint64_t tier0_dispatches = 0;
  uint64_t tier0_instructions = 0;
  uint64_t jit_units_installed = 0;
  std::string native_pool;
};

struct GuestNativeImage {
  std::string name;
  uint64_t mapped_base;
  std::string_view jni_on_load;
  uint64_t host_calls;
  uint64_t callbacks;
  std::string error;
};

struct GuestNativeHeapStats {
  uint64_t reserved = 0;
  uint64_t allocated = 0;
};

enum class NativeWorkerMode { All, Deadline, ForegroundDeadline, Checkpoint, ManagedWait };

struct PlatformMemoryStats {
  int64_t total = 0;
  int64_t free = 0;
  int64_t available = 0;
};

PlatformMemoryStats GetPlatformMemoryStats();

// The embedder supplies the APK namespace. ART continues to use its existing
// JNI adapters for platform natives.
class GuestNativeLibraries {
 public:
  virtual ~GuestNativeLibraries() = default;
  virtual std::string FindLibrary(std::string_view name) = 0;
  virtual std::string Load(std::string_view path) = 0;
  virtual std::optional<Value> Invoke(Method& method, Object* receiver, std::span<const Value> args) = 0;
  virtual std::unique_ptr<DirectBufferMemory> AllocateMemory(size_t size) = 0;
  virtual bool HasProcessEnvironment() const = 0;
  virtual std::optional<std::string> GetEnvironment(std::string_view name) const = 0;
  virtual void SetEnvironment(std::string_view name, std::string_view value, bool overwrite) = 0;
  virtual GuestNativeStats Stats() const = 0;
  virtual GuestNativeHeapStats HeapStats() const = 0;
  virtual std::vector<GuestNativeImage> Images() const = 0;
  virtual std::string ProcessMaps() const = 0;
  virtual void UpdateNativeWindowSize(Object*, int32_t, int32_t) {}
  virtual std::optional<std::chrono::steady_clock::time_point> RunReadyThreads(
      std::chrono::milliseconds budget, bool allow_callbacks, NativeWorkerMode mode) = 0;
#ifdef __EMSCRIPTEN__
  virtual std::optional<int32_t> ObserveBrowserNetwork() const = 0;
  virtual bool ForegroundThreadAvailable() const { return false; }
  virtual void WaitForBrowserNetwork(int32_t observed, std::chrono::steady_clock::time_point until) = 0;
#endif
  virtual void SyncFiles(bool preferences_only) noexcept = 0;
  virtual void Shutdown() noexcept = 0;
};

using GuestNativeFactory = std::unique_ptr<GuestNativeLibraries> (*)(
    JNIEnv*, const std::shared_ptr<const void>&);

struct Options {
  static constexpr size_t kDefaultMaxCallDepth = 384;
  size_t gc_interval = 1024;  // In allocations. Zero enables explicit collection only.
  size_t max_call_depth = kDefaultMaxCallDepth;
  uint64_t hotness_threshold = 0;
  InstallWasm install_wasm;
  bool wasm_leaf_jit = false;  // Compatibility name for wasm_jit.
  bool wasm_jit = false;
  bool verify_dex = true;  // Disable only for trusted, previously verified inputs.
  bool capture_exception_stack = false;
  bool sandboxed_files = false;
#ifdef __EMSCRIPTEN__
  bool browser_worker_scheduling = false;
#endif
  // Java's process state is supplied by the embedder.
  std::unordered_map<std::string, std::string> system_properties;
  std::unordered_map<std::string, std::string> environment;
};

struct DexFileStats {
  std::string location;
  size_t bytes;
  size_t class_definitions;
  bool loaded = false;
};

struct DexStats {
  size_t indexed_classes;
  size_t linked_classes;
  std::vector<DexFileStats> files;
  size_t loaded_dex_files = 0;
  size_t loaded_dex_bytes = 0;
};

struct GcStats {
  size_t collections = 0;
  size_t live = 0;
  size_t reclaimed = 0;
  size_t minor_count = 0;
  size_t major_count = 0;
  double pause_p95_ms = 0;
  double pause_max_ms = 0;
  double minor_pause_p95_ms = 0;
};

struct MethodStats {
  uint64_t invocations = 0;
  uint64_t interpreted = 0;
  uint64_t tier1_hits = 0;
  size_t compiled_bytes = 0;
  uint64_t returned = 0;
};

struct Tier1Stats {
  uint64_t attempts = 0;
  uint64_t compilations = 0;
  uint64_t calls = 0;
  size_t modules = 0;
  size_t compiled_bytes = 0;
  double compile_ms = 0;
#ifdef __EMSCRIPTEN__
  uint64_t cache_hits = 0;
  uint64_t cache_misses = 0;
#endif
};

// A Java exception is pending in the VM when this is propagated to the host.
struct ManagedException {};
struct ForegroundDispatchPaused {};

// System.exit terminates the guest process without unwinding through Java handlers.
struct GuestProcessExit {
  int status;
  std::string trace;
};

class Vm {
 public:
  explicit Vm(Options options = {});
  ~Vm();
  Vm(const Vm&) = delete;
  Vm& operator=(const Vm&) = delete;

  // Loads a raw DEX or an archive with consecutive classes*.dex entries as parent classes.
  void LoadDexFile(const std::string& path);
  void LoadDexFile(std::string location, std::vector<uint8_t> bytes);
  void LoadDexArchive(std::string location, std::span<const uint8_t> bytes);
  // Fills holes in the existing class path without replacing earlier definitions.
  void LoadFallbackDexFile(const std::string& path);
  void LoadFallbackDexFile(std::string location, std::vector<uint8_t> bytes);
  // Copies an immutable file into this VM's guest filesystem.
  void MountReadOnlyFile(std::string_view path, std::span<const uint8_t> bytes);
  // Read a mounted file at an offset. The callback returns bytes read or a negative error.
  using FileReader = std::function<int64_t(void*, size_t, uint64_t)>;
  void MountReadOnlyFile(std::string_view path, uint64_t size, FileReader reader);
  // Capture generated contents each time the guest opens the file.
  using FileSnapshot = std::function<std::string()>;
  void MountReadOnlyGeneratedFile(std::string_view path, FileSnapshot snapshot);
  // Opens a host-owned immutable file at the same guest path, without copying it.
  void MountReadOnlyHostFile(const std::string& path);
  // Share app-private files with native code. An empty backing path uses the guest path.
  void SetAppDataDirectory(std::string path, std::string backing = {});
  void SyncGuestNativeFiles(bool preferences_only = false) noexcept;
  // The view stays valid until the file changes or its generated contents are read again.
  std::optional<std::span<const uint8_t>> ReadGuestFile(std::string_view path) const;
  // Adds the numbered DEX entries atomically, in DEX order. DEX files loaded
  // via LoadDexFile or LoadFallbackDexFile form the parent class path.
  // Keep the APK immutable while it is in use because entries can be file-backed.
  // A companion APK may reuse dependencies already indexed from the primary APK.
  void LoadApkDexFiles(const std::string& apk_path, bool fallback = false);
  DexStats GetDexStats() const;
  Tier1Stats GetTier1Stats() const;
#ifdef __EMSCRIPTEN__
  void SetDexWasmCompileBudget(std::optional<std::chrono::microseconds> budget);
  void FlushDexWasmCache();
  void SetWaitingWorkerFramePump(std::function<bool()> pending, std::function<void()> draw);
#endif
  std::string DexLocation(std::string_view descriptor) const;
  void RegisterResourceNatives();
  // Supply a typed adapter before RegisterNatives for additional JNI libraries.
  void AddNativeAdapter(void* function, NativeThunk adapter);
  JNIEnv* JniEnv();
  // The source is opened on the first library lookup.
  void SetGuestNativeSource(GuestNativeFactory factory, std::shared_ptr<const void> source);
  void SetSystemProperty(std::string_view name, std::string_view value);
  void SetHostAddressLookup(HostAddressLookup lookup);
  void SetHostStreamSockets(const HostStreamSockets& sockets);
  void SetAndroidTargetSdkVersion(uint32_t version);
  GuestNativeStats GetGuestNativeStats() const;
  std::vector<GuestNativeImage> GetGuestNativeImages() const;
  std::string GuestNativeProcessMaps() const;
  void SetGuestLibraryObserver(std::function<void(std::string_view)> observer);
  void ReleaseGuestNativeSource() noexcept;

  Value CallStatic(std::string_view owner, std::string_view name, std::string_view signature,
                   std::span<const Value> args = {});
  Value CallVirtual(Object* receiver, std::string_view name, std::string_view signature,
                    std::span<const Value> args = {});
  Value ReadField(Object* receiver, std::string_view name, std::string_view descriptor);
  Value ReadStaticField(std::string_view owner, std::string_view name, std::string_view descriptor);
  Object* NewObject(std::string_view type, std::string_view constructor = "()V",
                    std::span<const Value> args = {});
  Object* NewString(std::string_view modified_utf8);
  std::string StringUtf8(const Object* string) const;
  std::string ExceptionSummary() const;
  std::vector<std::string> ExceptionStackTrace() const;
  void ClearException();
  void RunShutdownHooks();
  void RunReadyThreads();
  void BeginForegroundWork(bool bound_dex_wasm = false);
  void EndForegroundWork();
  bool MainThreadWaiting() const;
  bool MainDispatchReady() const;
  std::optional<std::chrono::steady_clock::time_point> PumpNativeWorkers(std::chrono::milliseconds budget);
  bool PumpNativeDeadlineWorkers(std::chrono::milliseconds budget);
  std::optional<std::chrono::steady_clock::time_point> PumpManagedWorkers(
      std::chrono::milliseconds budget);
  std::optional<std::chrono::steady_clock::time_point> NextManagedWorkerWakeup() const;

  GcStats Collect();
  void CollectIfNeeded();
  GcStats HeapStats() const;
  MethodStats GetMethodStats(std::string_view owner, std::string_view name,
                             std::string_view signature);
  MethodStats GetInstanceMethodStats(std::string_view owner, std::string_view name,
                                     std::string_view signature);
  MethodStats GetLinkedVirtualMethodStats(std::string_view owner, std::string_view name,
                                         std::string_view signature) const;
  MethodStats GetLinkedDeclaredMethodStats(std::string_view owner, std::string_view name,
                                          std::string_view signature) const;
  size_t InterpretedMethodCount(std::string_view descriptor) const;
  size_t ExecutedOpcodeCount() const;
  static size_t SupportedOpcodeCount();
  uint64_t NativeCalls(std::string_view owner) const;

  // Looks up a DEX descriptor in the VM's class namespace.
  bool HasClass(std::string_view descriptor) const;
  // Defers allocation-triggered collections. Explicit Collect() remains available.
  void SetGcPaused(bool paused);
  // Defers scheduled major collections during latency-sensitive work.
  void SetGcLatencySensitive(bool active);
  // Switches resolution caches off or on for the same loaded methods.
  // Disabling caches also pauses the direct DEX Wasm JIT, which uses resolved sites.
  void SetInlineCachesEnabled(bool enabled);

 private:
  friend class ScopedHandleScope;
  std::unique_ptr<Runtime> runtime_;
};

// Host references that survive another VM call or collection belong in this scope.
// Use a single VM thread and destroy scopes in reverse construction order.
class ScopedHandleScope {
 public:
  explicit ScopedHandleScope(Vm& vm);
  ~ScopedHandleScope();
  ScopedHandleScope(const ScopedHandleScope&) = delete;
  ScopedHandleScope& operator=(const ScopedHandleScope&) = delete;

  Object* Hold(Object* object);
  Value Hold(Value value);

 private:
  std::unique_ptr<RootScope> roots_;
};

}  // namespace wa::interp
