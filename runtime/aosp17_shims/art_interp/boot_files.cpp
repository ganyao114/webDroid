#include "boot.h"
#include "../../linker_ffi/mounted_host_file.h"
#include "linux_errno.h"
#include "posix_fd.h"
#include "wasmandroid/abi.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fcntl.h>
#include <stdexcept>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#ifdef __EMSCRIPTEN__
#include <emscripten/emscripten.h>

// The standalone ART module uses its POSIX clock as the libkern time source.
extern "C" __attribute__((weak)) int64_t host_clock_ns(int32_t realtime) {
  timespec now{};
  clock_gettime(realtime ? CLOCK_REALTIME : CLOCK_MONOTONIC, &now);
  return int64_t{now.tv_sec} * 1'000'000'000 + now.tv_nsec;
}
#endif

namespace wa::interp {
namespace {

std::u16string NormalizePath(std::u16string_view path) {
  std::u16string result;
  for (char16_t ch : path) {
    if (ch != u'/' || result.empty() || result.back() != u'/') result += ch;
  }
  if (result.size() > 1 && result.back() == u'/') result.pop_back();
  return result;
}

std::string GuestPath(std::u16string_view text) {
  if (text.empty() || text.contains(u'\0')) return {};
  auto path = (std::filesystem::path("/") / EncodeUtf8(text, false)).lexically_normal().string();
  if (path.size() > 1 && path.back() == '/') path.pop_back();
  return path;
}

std::string_view Parent(std::string_view path) {
  return path.substr(0, std::max<size_t>(1, path.rfind('/')));
}

int64_t NowMillis() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count();
}

int64_t ModifiedMillis(const struct stat& status) {
#ifdef __APPLE__
  const auto& time = status.st_mtimespec;
#else
  const auto& time = status.st_mtim;
#endif
  return int64_t{time.tv_sec} * 1000 + time.tv_nsec / 1000000;
}

// Linux errno values exposed by android.system.OsConstants.
constexpr int32_t kNoEntry = 2;
constexpr int32_t kIoError = 5;
constexpr int32_t kBadDescriptor = 9;
constexpr int32_t kOutOfMemory = 12;
constexpr int32_t kBadAddress = 14;
constexpr int32_t kNotDirectory = 20;
constexpr int32_t kInvalidArgument = 22;
constexpr int32_t kNotImplemented = 38;

[[noreturn]] void ThrowErrno(Runtime& vm, std::string_view operation, int32_t error) {
  auto& type = vm.linker.Resolve("Landroid/system/ErrnoException;");
  auto& ctor = vm.linker.FindMethod(type, "<init>", "(Ljava/lang/String;I)V", false);
  RootScope roots(vm);
  const Value args[]{roots.Hold(StringValue(vm, operation)), Value::Int(error)};
  vm.Throw(vm.NewObject(type, ctor, args));
}

#ifdef __EMSCRIPTEN__
EM_JS(int, ReadBrowserStorageEstimate, (double* result), {
  if (typeof process === 'object' && process.versions?.node) return -1;
  const estimate = Module['waStorageEstimate'];
  if (!Number.isSafeInteger(estimate?.quota) || !Number.isSafeInteger(estimate?.usage)) return 0;
  HEAPF64[result >>> 3] = estimate.quota;
  HEAPF64[(result >>> 3) + 1] = Math.max(0, estimate.quota - estimate.usage);
  return 1;
});
#endif

int32_t StatGuestSpace(Runtime& vm, std::u16string_view name, struct statvfs& info) {
  if (name.contains(u'\0')) return kInvalidArgument;
  auto path = GuestPath(name);
  if (path.empty()) return kNoEntry;
  if (vm.IsAppDataPath(path)) {
    path = vm.AppDataBackingPath(path);
    if (name.ends_with(u'/') && path != "/") path += '/';
  } else {
    if (vm.options.sandboxed_files || path.starts_with("/data/") || path.starts_with("/storage/")) {
      return kNoEntry;
    }
    path = EncodeUtf8(name, false);
  }
  const auto error = [] {
    return errno == ENOTDIR ? kNotDirectory : errno == ENOENT ? kNoEntry : kIoError;
  };
#ifdef __EMSCRIPTEN__
  double estimate[2]{};
  const int browser = ReadBrowserStorageEstimate(estimate);
  if (browser >= 0) {
    struct stat entry{};
    if (stat(path.c_str(), &entry) != 0) return error();
    if (!browser) return kNotImplemented;
    // The browser publishes bytes. Report the persistent volume in guest page units.
    info.f_bsize = info.f_frsize = WA_PAGE_SIZE;
    info.f_blocks = static_cast<uint64_t>(estimate[0] / WA_PAGE_SIZE);
    info.f_bfree = info.f_bavail = static_cast<uint64_t>(estimate[1] / WA_PAGE_SIZE);
    return 0;
  }
#endif
  return statvfs(path.c_str(), &info) == 0 ? 0 : error();
}

Value StatGuestPath(Runtime& vm, Object* name, std::string_view operation) {
  std::lock_guard namespace_lock(vm.guest_files_mutex);
  if (!name) ThrowErrno(vm, operation, kBadAddress);
  if (name->text.contains(u'\0')) ThrowErrno(vm, operation, kInvalidArgument);
  const auto path = GuestPath(name->text);
  if (path.empty()) ThrowErrno(vm, operation, kNoEntry);
  struct stat host_stat{};
  const bool host = vm.IsAppDataPath(path);
  if (host) {
    const auto backing = vm.AppDataBackingPath(path);
    if (operation == "lstat" ? lstat(backing.c_str(), &host_stat) : stat(backing.c_str(), &host_stat))
      ThrowErrno(vm, operation, errno == ENOTDIR ? kNotDirectory : kNoEntry);
  }
  const auto entry = vm.guest_files.find(path);
  if (!host && entry == vm.guest_files.end()) {
    for (auto parent = Parent(path); parent != "/"; parent = Parent(parent)) {
      const auto ancestor = vm.guest_files.find(parent);
      if (ancestor != vm.guest_files.end() && ancestor->second) {
        ThrowErrno(vm, operation, kNotDirectory);
      }
    }
    ThrowErrno(vm, operation, kNoEntry);
  }
  const auto* file = host ? nullptr : entry->second.get();
  if (file && name->text.back() == u'/') ThrowErrno(vm, operation, kNotDirectory);

  const bool read_only = !host && vm.read_only_paths.contains(entry->first);
  const int32_t mode = host ? host_stat.st_mode
      : file ? (0100000 | (read_only ? 0444 : 0644)) : (0040000 | 0755);
  const int32_t owner = read_only ? 0 : 10000;  // Process.FIRST_APPLICATION_UID
  const uint64_t size = host ? host_stat.st_size : file ? file->Size() : 0;
  const int64_t modified = host ? ModifiedMillis(host_stat) : file ? [&] {
    std::lock_guard lock(file->mutex);
    return file->last_modified;
  }() : 0;
  const int64_t seconds = modified / 1000;
  const int64_t remainder = modified % 1000;
  auto& time_type = vm.linker.Resolve("Landroid/system/StructTimespec;");
  auto& time_ctor = vm.linker.FindMethod(time_type, "<init>", "(JJ)V", false);
  const Value time_args[]{
      Value::Long(seconds - (remainder < 0)),
      Value::Long((remainder < 0 ? remainder + 1000 : remainder) * 1000000)};
  RootScope roots(vm);
  const auto time = roots.Hold(Value::Ref(vm.NewObject(time_type, time_ctor, time_args)));
  auto& stat_type = vm.linker.Resolve("Landroid/system/StructStat;");
  auto& stat_ctor = vm.linker.FindMethod(stat_type, "<init>",
      "(JJIJIIJJLandroid/system/StructTimespec;Landroid/system/StructTimespec;"
      "Landroid/system/StructTimespec;JJ)V", false);
  const Value args[]{
      Value::Long(0), Value::Long(0), Value::Int(mode), Value::Long(1), Value::Int(owner),
      Value::Int(owner), Value::Long(0), Value::Long(size), time, time, time, Value::Long(4096),
      Value::Long(size / 512 + (size % 512 != 0))};
  return Value::Ref(vm.NewObject(stat_type, stat_ctor, args));
}

Value DescribeGuestErrno(Runtime& vm, int32_t error) {
  switch (error) {
    case kNoEntry: return StringValue(vm, std::strerror(ENOENT));
    case kIoError: return StringValue(vm, std::strerror(EIO));
    case kBadDescriptor: return StringValue(vm, std::strerror(EBADF));
    case kBadAddress: return StringValue(vm, std::strerror(EFAULT));
    case kNotDirectory: return StringValue(vm, std::strerror(ENOTDIR));
    case kInvalidArgument: return StringValue(vm, std::strerror(EINVAL));
    case kNotImplemented: return StringValue(vm, std::strerror(ENOSYS));
    default: return StringValue(vm, "Unknown error " + std::to_string(error));
  }
}

bool IsReadOnlyPath(const Runtime& vm, std::string_view path) {
  std::lock_guard namespace_lock(vm.guest_files_mutex);
  for (; !path.empty(); path = Parent(path)) {
    if (vm.read_only_paths.contains(path)) return true;
    if (path == "/") break;
  }
  return false;
}

bool CreateGuestFile(Runtime& vm, std::string_view path) {
  std::lock_guard namespace_lock(vm.guest_files_mutex);
  if (vm.IsAppDataPath(path)) {
    const int fd = open(vm.AppDataBackingPath(path).c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
    return fd >= 0 && close(fd) == 0;
  }
  if (vm.guest_files.contains(path)) return false;
  if (path.empty()) vm.Fail("Ljava/io/IOException;", "Invalid file path");
  const auto parent = vm.guest_files.find(Parent(path));
  if (parent == vm.guest_files.end() || parent->second || IsReadOnlyPath(vm, path)) {
    vm.Fail("Ljava/io/IOException;", std::string(path));
  }
  vm.guest_files.emplace(path, std::make_shared<Runtime::GuestFile>(Runtime::GuestFile{{}, NowMillis()}));
  return true;
}

bool MakeGuestDirectory(Runtime& vm, std::string_view path, bool parents) {
  std::lock_guard namespace_lock(vm.guest_files_mutex);
  if (path.empty() || vm.guest_files.contains(path) || IsReadOnlyPath(vm, path)) return false;
  std::vector<std::string_view> missing{path};
  for (auto parent = Parent(path);; parent = Parent(parent)) {
    const auto entry = vm.guest_files.find(parent);
    if (entry != vm.guest_files.end()) {
      if (entry->second) return false;
      break;
    }
    if (!parents) return false;
    missing.push_back(parent);
  }
  for (auto it = missing.rbegin(); it != missing.rend(); ++it) vm.guest_files.emplace(*it, nullptr);
  return true;
}

bool MakeDirectory(Runtime& vm, std::string_view path, bool parents) {
  if (!vm.IsAppDataPath(path)) return MakeGuestDirectory(vm, path, parents);
  std::error_code error;
  const auto backing = vm.AppDataBackingPath(path);
  return parents ? std::filesystem::create_directories(backing, error)
                 : std::filesystem::create_directory(backing, error);
}

std::filesystem::file_type FileType(Runtime& vm, Object* self) {
  std::lock_guard namespace_lock(vm.guest_files_mutex);
  using Type = std::filesystem::file_type;
  const auto path = GuestPath(self->text);
  if (path.empty()) return Type::not_found;
  if (vm.IsAppDataPath(path)) {
    std::error_code error;
    const auto status = std::filesystem::status(vm.AppDataBackingPath(path), error);
    return error ? Type::not_found : status.type();
  }
  const auto entry = vm.guest_files.find(path);
  if (entry != vm.guest_files.end()) return entry->second ? Type::regular : Type::directory;
  if (vm.options.sandboxed_files || path.starts_with("/data/") || path.starts_with("/storage/")) {
    return Type::not_found;
  }
  std::error_code error;
  const auto status = std::filesystem::status(EncodeUtf8(self->text, false), error);
  return error ? Type::not_found : status.type();
}

Object& Descriptor(Runtime& vm, Object* stream) {
  const auto& field = vm.linker.FindField(*stream->type, "fd", "Ljava/io/FileDescriptor;", false);
  return vm.NonNull(stream->fields[field.slot].ref());
}

Object* NewGuestDescriptor(Runtime& vm, const Runtime::FileHandlePtr& handle) {
  auto& type = vm.linker.Resolve("Ljava/io/FileDescriptor;");
  auto& ctor = vm.linker.FindMethod(type, "<init>", "(I)V", false);
  const Value number = Value::Int(handle->number);
  auto* descriptor = vm.NewObject(type, ctor, {&number, 1});
  std::lock_guard lock(vm.file_handles_mutex);
  vm.file_handles.emplace(descriptor, handle);
  descriptor->has_native_resources = true;
  return descriptor;
}

struct OpenMemoryFile {
  std::shared_ptr<Runtime::GuestFile> file;
  uint32_t flags;
  bool readonly;
  int64_t position = 0;
  wa::FutexMutex cursor;

  int64_t Read(void* output, size_t size, int64_t offset) const {
    return (flags & 3) == WA_O_WRONLY ? WA_ERR_BADF : file->ReadAt(output, size, offset);
  }

  int64_t Write(const void* input, size_t count, int64_t offset, bool append) try {
    if (readonly || (flags & 3) == WA_O_RDONLY) return WA_ERR_BADF;
    if (!count) return 0;
    std::lock_guard lock(file->mutex);
    if (append) offset = file->bytes.size();
    if (static_cast<uint64_t>(offset) > file->bytes.max_size() ||
        count > file->bytes.max_size() - offset) return WA_ERR_OVERFLOW;
    const auto end = offset + count;
    if (end > file->bytes.size()) file->bytes.resize(end);
    std::memcpy(file->bytes.data() + offset, input, count);
    file->last_modified = NowMillis();
    if (append) position = end;
    return count;
  } catch (const std::bad_alloc&) {
    return WA_ERR_NOMEM;
  }
};

OpenMemoryFile& MemoryFile(void* context) { return *static_cast<OpenMemoryFile*>(context); }

const wa_kern_fd_backend_t memory_file_ops{
    .ops = {
        .read = [](void* context, void* output, size_t count) -> int64_t {
          auto& handle = MemoryFile(context);
          std::lock_guard lock(handle.cursor);
          const auto result = handle.Read(output, count, handle.position);
          if (result > 0) handle.position += result;
          return result;
        },
        .write = [](void* context, const void* input, size_t count) -> int64_t {
          auto& handle = MemoryFile(context);
          std::lock_guard lock(handle.cursor);
          const bool append = handle.flags & WA_O_APPEND;
          const auto result = handle.Write(input, count, handle.position, append);
          if (!append && result > 0) handle.position += result;
          return result;
        },
        .pread = [](void* context, void* output, size_t count, int64_t offset) -> int64_t {
          auto& handle = MemoryFile(context);
          std::lock_guard lock(handle.cursor);
          return handle.Read(output, count, offset);
        },
        .pwrite = [](void* context, const void* input, size_t count, int64_t offset) -> int64_t {
          auto& handle = MemoryFile(context);
          std::lock_guard lock(handle.cursor);
          return handle.Write(input, count, offset, false);
        },
        .poll_mask = [](void*) -> uint32_t { return WA_EPOLLIN | WA_EPOLLOUT | 0x140; },
        .close = [](void* context) { delete &MemoryFile(context); },
    },
    .set_status_flags = [](void* context, uint32_t flags) -> int32_t {
      auto& handle = MemoryFile(context);
      std::lock_guard lock(handle.cursor);
      handle.flags = flags;
      return WA_OK;
    },
    .seek = [](void* context, int64_t offset, int32_t whence) -> int64_t {
      auto& handle = MemoryFile(context);
      std::lock_guard lock(handle.cursor);
      if (whence < SEEK_SET || whence > SEEK_END) return WA_ERR_INVALID;
      const int64_t base = whence == SEEK_CUR ? handle.position :
                           whence == SEEK_END ? handle.file->Size() : 0;
      if (offset < -base) return WA_ERR_INVALID;
      if (offset > INT64_MAX - base) return WA_ERR_OVERFLOW;
      return handle.position = base + offset;
    },
    .stat = [](void* context, wa_stat_t* out) -> int32_t {
      const auto& handle = MemoryFile(context);
      const auto& file = *handle.file;
      std::lock_guard lock(file.mutex);
      *out = {file.reader ? file.backing_size : file.bytes.size(),
              0100000u | (handle.readonly ? 0444u : 0644u), 0, file.last_modified * 1'000'000};
      return WA_OK;
    },
    .truncate = [](void* context, int64_t length) -> int32_t {
      auto& handle = MemoryFile(context);
      std::lock_guard cursor(handle.cursor);
      if (handle.readonly || (handle.flags & 3) == WA_O_RDONLY) return WA_ERR_BADF;
      std::lock_guard lock(handle.file->mutex);
      if (static_cast<uint64_t>(length) > handle.file->bytes.max_size()) return WA_ERR_INVALID;
      try {
        handle.file->bytes.resize(length);
      } catch (const std::bad_alloc&) {
        return WA_ERR_NOMEM;
      }
      handle.file->last_modified = NowMillis();
      return WA_OK;
    },
    .sync = [](void*) -> int32_t { return WA_OK; },
    .regular_file = 1,
};

int OpenMemory(Runtime& vm, std::string_view path, uint32_t flags, bool writable, bool truncate) {
  std::shared_ptr<Runtime::GuestFile> file;
  bool readonly;
  {
    std::lock_guard lock(vm.guest_files_mutex);
    auto entry = vm.guest_files.find(path);
    readonly = IsReadOnlyPath(vm, path);
    if (path.empty() || (entry != vm.guest_files.end() && !entry->second) || (writable && readonly)) return -1;
    if (entry == vm.guest_files.end()) {
      const auto parent = vm.guest_files.find(Parent(path));
      if (!writable || parent == vm.guest_files.end() || parent->second) return -1;
      entry = vm.guest_files.emplace(path, std::make_shared<Runtime::GuestFile>(
          Runtime::GuestFile{{}, NowMillis()})).first;
    }
    file = entry->second;
  }
  if (file->snapshot) {
    auto contents = file->snapshot();
    file = std::make_shared<Runtime::GuestFile>(Runtime::GuestFile{
        std::vector<uint8_t>(contents.begin(), contents.end()), file->last_modified});
  }
  if (truncate) {
    std::lock_guard lock(file->mutex);
    file->bytes.clear();
    file->last_modified = NowMillis();
  }
  auto backing = std::unique_ptr<OpenMemoryFile>(new OpenMemoryFile{std::move(file), flags, readonly});
  const auto result = wa_kern_fd_table_register_external(vm.fds.get(), &memory_file_ops, backing.get(), flags);
  if (result >= 0) backing.release();
  return result;
}

Value Open(Runtime& vm, Object* name_object, bool readable, bool writable, bool append, bool truncate) {
  constexpr auto kMissing = "Ljava/io/FileNotFoundException;";
  const auto& name = vm.NonNull(name_object).text;
  const auto path = GuestPath(name);
  const auto flags = (writable ? (readable ? WA_O_RDWR : WA_O_WRONLY) : WA_O_RDONLY) |
                     (append ? WA_O_APPEND : 0) | WA_O_CLOEXEC;
  auto handle = std::make_shared<Runtime::FileHandle>(vm.fds);
  int number;
  if (vm.IsAppDataPath(path)) {
    auto filename = vm.AppDataBackingPath(path);
    if (name.ends_with(u'/')) filename += '/';
    const auto host_flags = fd::native_open_flags(flags | (writable ? WA_O_CREAT : 0) |
                                                   (truncate ? WA_O_TRUNC : 0));
    const int raw = open(filename.c_str(), host_flags, 0600);
    struct stat status{};
    if (raw < 0 || fstat(raw, &status) || !S_ISREG(status.st_mode)) {
      if (raw >= 0) close(raw);
      vm.Fail(kMissing, EncodeUtf8(name, false));
    }
    number = fd::adopt_posix(vm.fds.get(), raw, flags);
  } else {
    number = OpenMemory(vm, path, flags, writable, truncate);
  }
  if (number < 0) vm.Fail(kMissing, EncodeUtf8(name, false));
  handle->Bind(number);
  return Value::Ref(NewGuestDescriptor(vm, handle));
}

Runtime::FileHandlePtr Handle(Runtime& vm, Object& descriptor) {
  auto handle = vm.FindFileHandle(&descriptor);
  if (!handle || !handle->Pin()) vm.Fail("Ljava/io/IOException;", "Bad file descriptor");
  return handle;
}

Runtime::FileHandlePtr Handle(Runtime& vm, Object& descriptor, bool writable) {
  auto handle = Handle(vm, descriptor);
  const auto pin = handle->Pin();
  if (!pin || (pin->flags.load(std::memory_order_acquire) & 3) == (writable ? WA_O_RDONLY : WA_O_WRONLY))
    vm.Fail("Ljava/io/IOException;", "Bad file descriptor");
  return handle;
}

struct ByteArrayRange {
  std::span<uint8_t> bytes;
  DirectBufferMemory* memory;
  size_t offset, size;

  bool CopyFrom(size_t start, std::span<const uint8_t> source) const {
    if (source.empty()) return true;
    if (memory) return memory->Write(offset + start, source);
    std::memcpy(bytes.data() + offset + start, source.data(), source.size());
    return true;
  }

  bool CopyTo(size_t start, std::span<uint8_t> destination) const {
    if (destination.empty()) return true;
    if (memory) return memory->Read(offset + start, destination);
    std::memcpy(destination.data(), bytes.data() + offset + start, destination.size());
    return true;
  }
};

ByteArrayRange Buffer(Runtime& vm, Values args) {
  auto& array = vm.NonNull(args[0].ref());
  auto* memory = vm.DirectArray(array);
  const auto size = array.ArrayLength();
  const int32_t offset = args[1].i(), length = args[2].i();
  if (offset < 0 || length < 0 || uint64_t(offset) + length > size) {
    vm.Fail("Ljava/lang/IndexOutOfBoundsException;");
  }
  return {array.PrimitiveArrayBytes(), memory, static_cast<size_t>(offset), static_cast<size_t>(length)};
}

int32_t ReadFile(const Runtime::FileHandle& handle, const ByteArrayRange& buffer, int64_t offset = -1) {
  const auto pin = handle.Pin();
  if (!pin) return WA_ERR_BADF;
  const auto read = [&](void* data, size_t count, int64_t position) {
    int64_t result;
    do {
      result = fd::transfer(pin, data, count, false, position, true);
    } while (result == -4); // EINTR.
    return result;
  };
  if (!buffer.memory) return read(buffer.bytes.subspan(buffer.offset).data(), buffer.size, offset);

  std::vector<uint8_t> bytes(std::min<size_t>(buffer.size, 256 * 1024));
  size_t total = 0;
  while (total < buffer.size) {
    const auto chunk = std::min(bytes.size(), buffer.size - total);
    const auto count = read(bytes.data(), chunk, offset < 0 ? -1 : offset + static_cast<int64_t>(total));
    if (count < 0) return total ? static_cast<int32_t>(total) : count;
    if (!buffer.CopyFrom(total, std::span(bytes).first(count))) return WA_ERR_FAULT;
    total += count;
    if (static_cast<size_t>(count) < chunk) break;
  }
  return total;
}

void WriteFile(Runtime& vm, const Runtime::FileHandle& handle, const ByteArrayRange& buffer, int64_t offset = -1) {
  const auto pin = handle.Pin();
  if (!pin) vm.Fail("Ljava/io/IOException;", "Bad file descriptor");
  std::array<uint8_t, 4096> bytes;
  for (size_t written = 0; written < buffer.size;) {
    std::span<uint8_t> chunk;
    if (buffer.memory) {
      chunk = std::span(bytes).first(std::min(bytes.size(), buffer.size - written));
      if (!buffer.CopyTo(written, chunk)) vm.Fail("Ljava/io/IOException;", "Cannot read array backing memory");
    } else {
      chunk = buffer.bytes.subspan(buffer.offset + written, buffer.size - written);
    }
    if (offset >= 0 && written > static_cast<uint64_t>(INT64_MAX - offset))
      vm.Fail("Ljava/io/IOException;", "File is too large");
    const auto count = fd::transfer(pin, chunk.data(), chunk.size(), true,
                                    offset < 0 ? -1 : offset + static_cast<int64_t>(written), true);
    if (count == -4) continue; // EINTR.
    if (count <= 0) vm.Fail("Ljava/io/IOException;", "Cannot write file");
    written += count;
  }
}

void ResizeFile(Runtime& vm, const Runtime::FileHandle& handle, int64_t size) {
  if (fd::truncate(handle.Pin(), size) < 0) vm.Fail("Ljava/io/IOException;", "Cannot resize file");
  if (handle.Position() > size && handle.Seek(size) < 0) vm.Fail("Ljava/io/IOException;", "Cannot seek file");
}

void BindFileStreams(ClassLinker& cl, const Field& android_fd, const Field& host_fd) {
  constexpr auto kIn = "Ljava/io/FileInputStream;";
  constexpr auto kOut = "Ljava/io/FileOutputStream;";
  constexpr auto kRandom = "Ljava/io/RandomAccessFile;";
  constexpr auto kChannel = "Lsun/nio/ch/FileChannelImpl;";
  const Builtin close_stream = [&android_fd, &host_fd](Runtime& vm, Object* self, Values) {
    auto& descriptor = Descriptor(vm, self);
    vm.CloseFileHandle(&descriptor);
    descriptor.fields[android_fd.slot] = descriptor.fields[host_fd.slot] = Value::Int(-1);
    return Value{};
  };
  cl.AddBootNative(kIn, "open", "(Ljava/lang/String;)Ljava/io/FileDescriptor;",
      [](Runtime& vm, Object*, Values args) { return Open(vm, args[0].ref(), true, false, false, false); });
  cl.AddBootNative(kOut, "open", "(Ljava/lang/String;Z)Ljava/io/FileDescriptor;",
      [](Runtime& vm, Object*, Values args) {
        const bool append = args[1].i();
        return Open(vm, args[0].ref(), false, true, append, !append);
      });
  cl.AddBootNative(kRandom, "open", "(Ljava/lang/String;Z)Ljava/io/FileDescriptor;",
      [](Runtime& vm, Object*, Values args) {
        return Open(vm, args[0].ref(), true, args[1].i(), false, false);
      });
  cl.AddBootNative(kIn, "close0", "()V", close_stream);
  cl.AddBootNative(kOut, "close0", "()V", close_stream);
  cl.AddBootNative(kRandom, "close0", "()V", close_stream);
  cl.AddBootNative(kChannel, "close0", "()V", close_stream);
  cl.AddBootNative(kChannel, "size0", "()J", [](Runtime& vm, Object* self, Values) {
    return Value::Long(Handle(vm, Descriptor(vm, self))->Size());
  });
  cl.AddBootNative(kChannel, "position0", "(J)J", [](Runtime& vm, Object* self, Values args) {
    const auto handle = Handle(vm, Descriptor(vm, self));
    const auto offset = args[0].j();
    const auto pin = handle->Pin();
    if (!pin) vm.Fail("Ljava/io/IOException;", "Bad file descriptor");
    const auto value = offset >= 0 ? handle->Seek(offset) :
        pin->flags.load(std::memory_order_acquire) & WA_O_APPEND ? handle->Size() : handle->Position();
    if (static_cast<int64_t>(value) < 0) vm.Fail("Ljava/io/IOException;", "Cannot seek file");
    return Value::Long(value);
  });
  cl.AddBootNative(kChannel, "truncate0", "(J)V", [](Runtime& vm, Object* self, Values args) {
    const auto handle = Handle(vm, Descriptor(vm, self), true);
    const auto size = args[0].j();
    if (size >= 0 && static_cast<uint64_t>(size) < handle->Size()) ResizeFile(vm, *handle, size);
    return Value{};
  });
  cl.AddBootNative(kChannel, "read0", "([BIIJ)I", [](Runtime& vm, Object* self, Values args) {
    const auto buffer = Buffer(vm, args.first(3));
    const auto handle = Handle(vm, Descriptor(vm, self), false);
    const auto count = ReadFile(*handle, buffer, args[3].j());
    if (count < 0) vm.Fail("Ljava/io/IOException;", "Cannot read mounted file");
    return Value::Int(count == 0 && buffer.size ? -1 : count);
  });
  cl.AddBootNative(kChannel, "write0", "([BIIJ)V", [](Runtime& vm, Object* self, Values args) {
    const auto buffer = Buffer(vm, args.first(3));
    const auto handle = Handle(vm, Descriptor(vm, self), true);
    if (buffer.size) WriteFile(vm, *handle, buffer, args[3].j());
    return Value{};
  });
  const Builtin read = [&android_fd](Runtime& vm, Object* self, Values args) {
    const auto buffer = Buffer(vm, args);
    if (buffer.size == 0) return Value::Int(0);
    auto& descriptor = Descriptor(vm, self);
    if (descriptor.fields[android_fd.slot].i() == 0) return Value::Int(-1);
    const auto count = ReadFile(*Handle(vm, descriptor, false), buffer);
    if (count < 0) vm.Fail("Ljava/io/IOException;", "Cannot read mounted file");
    return Value::Int(count == 0 ? -1 : count);
  };
  cl.AddBootNative(kIn, "readBytes", "([BII)I", read);
  cl.AddBootNative(kRandom, "readBytes", "([BII)I", read);
  cl.AddBootNative("Landroid/system/Os;", "pread", "(Ljava/io/FileDescriptor;[BIIJ)I",
      [](Runtime& vm, Object*, Values args) {
        const auto buffer = Buffer(vm, args.subspan(1, 3));
        const auto handle = vm.FindFileHandle(args[0].ref());
        if (!handle) ThrowErrno(vm, "pread", kBadDescriptor);
        const auto offset = args[4].j();
        if (offset < 0) ThrowErrno(vm, "pread", kInvalidArgument);
        const auto count = ReadFile(*handle, buffer, offset);
        if (count < 0) ThrowErrno(vm, "pread", -count);
        return Value::Int(count);
      });
  const Builtin length = [&android_fd](Runtime& vm, Object* self, Values) {
    auto& descriptor = Descriptor(vm, self);
    return Value::Long(descriptor.fields[android_fd.slot].i() == 0 ? 0 : Handle(vm, descriptor, false)->Size());
  };
  cl.AddBootNative(kIn, "length0", "()J", length);
  cl.AddBootNative(kRandom, "length", "()J", length);
  const Builtin position = [&android_fd](Runtime& vm, Object* self, Values) {
    auto& descriptor = Descriptor(vm, self);
    return Value::Long(descriptor.fields[android_fd.slot].i() == 0 ? 0 : Handle(vm, descriptor, false)->Position());
  };
  cl.AddBootNative(kIn, "position0", "()J", position);
  cl.AddBootNative(kRandom, "getFilePointer", "()J", position);
  cl.AddBootNative(kRandom, "seek0", "(J)V", [](Runtime& vm, Object* self, Values args) {
    if (args[0].j() < 0) vm.Fail("Ljava/io/IOException;", "Negative seek offset");
    if (Handle(vm, Descriptor(vm, self), false)->Seek(args[0].j()) < 0)
      vm.Fail("Ljava/io/IOException;", "Cannot seek file");
    return Value{};
  });
  cl.AddBootNative(kRandom, "setLength0", "(J)V", [](Runtime& vm, Object* self, Values args) {
    ResizeFile(vm, *Handle(vm, Descriptor(vm, self), true), args[0].j());
    return Value{};
  });
  cl.AddBootNative(kIn, "available0", "()I", [&android_fd](Runtime& vm, Object* self, Values) {
    auto& descriptor = Descriptor(vm, self);
    if (descriptor.fields[android_fd.slot].i() == 0) return Value::Int(0);
    const auto handle = Handle(vm, descriptor, false);
    const auto size = handle->Size();
    const auto position = handle->Position();
    if (position < 0) vm.Fail("Ljava/io/IOException;", "Cannot seek file");
    const auto remaining = size - std::min<uint64_t>(size, position);
    return Value::Int(std::min<uint64_t>(INT32_MAX, remaining));
  });
  cl.AddBootNative(kIn, "skip0", "(J)J", [&android_fd](Runtime& vm, Object* self, Values args) {
    auto& descriptor = Descriptor(vm, self);
    if (descriptor.fields[android_fd.slot].i() == 0) return Value::Long(0);
    const auto handle = Handle(vm, descriptor, false);
    if (fd::seek(handle->Pin(), args[0].j(), SEEK_CUR) < 0)
      vm.Fail("Ljava/io/IOException;", "Invalid file position");
    const auto amount = args[0].j();
    return Value::Long(amount);
  });
  const Builtin write = [&android_fd](Runtime& vm, Object* self, Values args) {
    const auto buffer = Buffer(vm, args);
    if (buffer.size == 0) return Value{};
    auto& descriptor = Descriptor(vm, self);
    const auto number = descriptor.fields[android_fd.slot].i();
    if (number == 1 || number == 2) {
      auto* stream = number == 2 ? stderr : stdout;
      std::array<uint8_t, 4096> bytes;
      for (size_t written = 0; written < buffer.size;) {
        const auto count = std::min(bytes.size(), buffer.size - written);
        if (!buffer.CopyTo(written, std::span(bytes).first(count)) ||
            std::fwrite(bytes.data(), 1, count, stream) != count) {
          vm.Fail("Ljava/io/IOException;", "Console write failed");
        }
        written += count;
      }
      if (std::fflush(stream) != 0) vm.Fail("Ljava/io/IOException;", "Console flush failed");
      return Value{};
    }
    WriteFile(vm, *Handle(vm, descriptor, true), buffer);
    return Value{};
  };
  cl.AddBootNative(kOut, "writeBytes", "([BII)V", write);
  cl.AddBootNative(kRandom, "writeBytes", "([BII)V", write);
}

void MountReadOnly(Runtime& vm, std::string_view name, std::shared_ptr<Runtime::GuestFile> file) {
  std::lock_guard namespace_lock(vm.guest_files_mutex);
  const auto path = GuestPath(DecodeUtf8(name));
  if (path.empty() || vm.guest_files.contains(path)) throw std::invalid_argument("Invalid guest file mount");
  const auto parent = Parent(path);
  if (!vm.guest_files.contains(parent)) MakeGuestDirectory(vm, parent, true);
  const auto directory = vm.guest_files.find(parent);
  if (directory == vm.guest_files.end() || directory->second) {
    throw std::invalid_argument("Invalid guest file mount parent");
  }
  const auto permission = vm.read_only_paths.insert(path).first;
  try {
    vm.guest_files.emplace(path, std::move(file));
  } catch (...) {
    vm.read_only_paths.erase(permission);
    throw;
  }
}

void MountCpuFiles(Runtime& vm) {
  const auto mount = [&](std::string_view path, std::string_view data) {
    MountReadOnly(vm, path, std::make_shared<Runtime::GuestFile>(Runtime::GuestFile{
        std::vector<uint8_t>(data.begin(), data.end()), NowMillis()}));
  };
  const auto processors = vm.ProcessorCount();
  std::string cpuinfo = "Processor\t: AArch64 Processor rev 0 (aarch64)\n";
  for (int core = 0; core < processors; ++core) {
    cpuinfo += "processor\t: " + std::to_string(core) +
        "\nBogoMIPS\t: 48.00"
        "\nFeatures\t: fp asimd evtstrm aes pmull sha1 sha2 crc32"
        "\nCPU implementer\t: 0x41"
        "\nCPU architecture: 8"
        "\nCPU variant\t: 0x0"
        "\nCPU part\t: 0xd03"
        "\nCPU revision\t: 0\n\n";
    const auto cpufreq = "/sys/devices/system/cpu/cpu" + std::to_string(core) + "/cpufreq/";
    mount(cpufreq + "cpuinfo_max_freq", "2400000\n");
    mount(cpufreq + "cpuinfo_min_freq", "400000\n");
    mount(cpufreq + "scaling_cur_freq", "1800000\n");
  }
  mount("/proc/cpuinfo", cpuinfo);
  const auto cpu_range = "0-" + std::to_string(processors - 1) + '\n';
  mount("/sys/devices/system/cpu/possible", cpu_range);
  mount("/sys/devices/system/cpu/present", cpu_range);
  mount("/sys/devices/system/cpu/online", cpu_range);
}

struct ZipDirectoryHeader {
  std::array<uint8_t, 46> bytes;

  uint32_t Read16(size_t offset) const {
    return uint32_t{bytes[offset]} | (uint32_t{bytes[offset + 1]} << 8);
  }
  uint32_t Read32(size_t offset) const { return Read16(offset) | (Read16(offset + 2) << 16); }
};

std::optional<ZipDirectoryHeader> ReadZipDirectoryHeader(Runtime& vm, Object* buffer, size_t position) {
  const auto directory = vm.DirectBuffer(buffer);
  ZipDirectoryHeader header;
  if (!directory || position > directory->capacity || header.bytes.size() > directory->capacity - position ||
      !(*directory->backing)->Read(directory->offset + position, header.bytes)) return std::nullopt;
  return header;
}

}  // namespace

int64_t Runtime::GuestFile::ReadAt(void* output, size_t count, uint64_t offset) const {
  std::lock_guard lock(mutex);
  const uint64_t size = reader ? backing_size : bytes.size();
  if (offset >= size || !count) return 0;
  const auto length = std::min<uint64_t>(count, size - offset);
  if (reader) return reader(output, length, offset);
  std::memcpy(output, bytes.data() + offset, length);
  return length;
}

Runtime::FileHandle::~FileHandle() {
  if (const auto pin = entry.lock()) fd::close(table.get(), number, pin);
}

void Runtime::FileHandle::Bind(int32_t fd) {
  number = fd;
  entry = fd::get(table.get(), fd);
}

fd::DescriptorPtr Runtime::FileHandle::Pin() const {
  auto pin = fd::get(table.get(), number);
  return pin == entry.lock() ? std::move(pin) : nullptr;
}

uint64_t Runtime::FileHandle::Size() const {
  wa_stat_t status{};
  return fd::stat(Pin(), &status) < 0 ? 0 : status.size;
}

int64_t Runtime::FileHandle::Position() const { return fd::seek(Pin(), 0, SEEK_CUR); }
int64_t Runtime::FileHandle::Seek(int64_t position) const { return fd::seek(Pin(), position, SEEK_SET); }

Runtime::FileHandlePtr Runtime::FindFileHandle(const Object* object) {
  std::lock_guard lock(file_handles_mutex);
  const auto found = file_handles.find(object);
  return found == file_handles.end() ? nullptr : found->second;
}

bool Runtime::CloseFileHandle(const Object* object) {
  decltype(file_handles)::node_type closed;
  {
    std::lock_guard lock(file_handles_mutex);
    closed = file_handles.extract(object);
  }
  return !closed.empty();
}

std::string Runtime::AppDataBackingPath(std::string_view path) const {
  std::lock_guard namespace_lock(guest_files_mutex);
  if (app_data_backing.empty() || !IsAppDataPath(path)) return std::string(path);
  const auto normalized = std::filesystem::path(path).lexically_normal().string();
  if (!IsAppDataPath(normalized)) return normalized;
  return app_data_backing + normalized.substr(app_data_directory.size());
}

std::string Runtime::AppDataGuestPath(std::string_view path) const {
  std::lock_guard namespace_lock(guest_files_mutex);
  if (!app_data_backing.empty() && path.starts_with(app_data_backing) &&
      (path.size() == app_data_backing.size() || path[app_data_backing.size()] == '/')) {
    return app_data_directory + std::string(path.substr(app_data_backing.size()));
  }
  return std::string(path);
}

void Vm::SetAppDataDirectory(std::string path, std::string backing) {
  std::filesystem::create_directories(backing.empty() ? path : backing);
  std::lock_guard namespace_lock(runtime_->guest_files_mutex);
  MakeGuestDirectory(*runtime_, path, true);
  runtime_->app_data_directory = std::move(path);
  runtime_->app_data_backing = std::move(backing);
}

void Vm::SyncGuestNativeFiles(bool preferences_only) noexcept {
  if (runtime_->guest_native) runtime_->guest_native->SyncFiles(preferences_only);
}

void MountReadOnlyGuestFile(Runtime& vm, std::string_view name, std::span<const uint8_t> bytes) {
  MountReadOnly(vm, name, std::make_shared<Runtime::GuestFile>(Runtime::GuestFile{
      std::vector<uint8_t>(bytes.begin(), bytes.end()), NowMillis()}));
}

void Vm::MountReadOnlyFile(std::string_view name, std::span<const uint8_t> bytes) {
  MountReadOnlyGuestFile(*runtime_, name, bytes);
}

void Vm::MountReadOnlyFile(std::string_view name, uint64_t size, FileReader reader) {
  if (!reader) throw std::invalid_argument("Missing mounted file reader");
  MountReadOnly(*runtime_, name, std::make_shared<Runtime::GuestFile>(Runtime::GuestFile{
      {}, NowMillis(), std::move(reader), size}));
}

void Vm::MountReadOnlyGeneratedFile(std::string_view name, FileSnapshot snapshot) {
  if (!snapshot) throw std::invalid_argument("Missing mounted file generator");
  MountReadOnly(*runtime_, name, std::make_shared<Runtime::GuestFile>(Runtime::GuestFile{
      .last_modified = NowMillis(), .snapshot = std::move(snapshot)}));
}

void Vm::MountReadOnlyHostFile(const std::string& path) {
  std::shared_ptr<std::FILE> backing(std::fopen(path.c_str(), "rb"), [](std::FILE* file) {
    if (file) std::fclose(file);
  });
  struct stat status{};
  if (!backing || fstat(fileno(backing.get()), &status) != 0 || !S_ISREG(status.st_mode) || status.st_size < 0) {
    throw std::invalid_argument("Cannot open mounted guest file: " + path);
  }
  const auto size = static_cast<uint64_t>(status.st_size);
  MountReadOnlyFile(path, size, dbt::MountedHostFile{std::move(backing), size});
}

std::optional<std::span<const uint8_t>> Vm::ReadGuestFile(std::string_view path) const {
  return runtime_->ReadGuestFile(path);
}

std::optional<Runtime::MountedFile> Runtime::FindGuestFile(std::string_view name) const {
  const auto path = GuestPath(DecodeUtf8(name));
  std::shared_ptr<GuestFile> file;
  {
    std::lock_guard lock(guest_files_mutex);
    if (IsAppDataPath(path)) return std::nullopt;
    const auto entry = guest_files.find(path);
    if (entry == guest_files.end()) return std::nullopt;
    if (!entry->second) return MountedFile{.directory = true};
    file = entry->second;
  }
  if (file->snapshot) {
    auto bytes = std::make_shared<const std::string>(file->snapshot());
    return MountedFile{.size = bytes->size(), .read = [bytes](void* output, size_t size, uint64_t offset) {
      const auto count = std::min<uint64_t>(size, bytes->size() - std::min<uint64_t>(offset, bytes->size()));
      if (count) std::memcpy(output, bytes->data() + offset, count);
      return count;
    }};
  }
  if (const auto* host = file->reader.target<dbt::MountedHostFile>())
    return MountedFile{.size = host->size, .read = *host};
  return MountedFile{.size = file->Size(), .read = [file](void* output, size_t size, uint64_t offset) {
    return file->ReadAt(output, size, offset);
  }};
}

std::optional<std::span<const uint8_t>> Runtime::ReadGuestFile(std::string_view path) const {
  std::lock_guard namespace_lock(guest_files_mutex);
  const auto entry = guest_files.find(path);
  if (entry == guest_files.end() || !entry->second || entry->second->reader) return std::nullopt;
  auto& file = *entry->second;
  std::lock_guard lock(file.mutex);
  if (file.snapshot) {
    const auto contents = file.snapshot();
    file.bytes.assign(contents.begin(), contents.end());
  }
  return file.bytes;
}

void InstallFiles(Runtime& vm) {
  vm.guest_files.try_emplace("/tmp", nullptr);
  MountSystemCaFiles(vm);
  if (vm.options.sandboxed_files) MountCpuFiles(vm);
  auto& cl = vm.linker;
  cl.AddBootNative("Ljava/util/zip/ZipFile;", "readEmbeddedCentralDirectory",
      "(Ljava/io/RandomAccessFile;JLjava/nio/ByteBuffer;)V", [](Runtime& vm, Object*, Values args) {
        const auto buffer = vm.DirectBuffer(args[2].ref());
        const auto offset = args[1].j();
        if (!buffer || offset < 0) vm.Fail("Ljava/io/IOException;", "Invalid ZIP directory range");
        const auto handle = Handle(vm, Descriptor(vm, &vm.NonNull(args[0].ref())), false);
        const auto count = ReadFile(*handle, {{}, buffer->backing->get(), buffer->offset,
                                              static_cast<size_t>(buffer->capacity)}, offset);
        if (count < 0) vm.Fail("Ljava/io/IOException;", "Cannot read ZIP directory");
        if (count != buffer->capacity) vm.Fail("Ljava/io/EOFException;", "Truncated ZIP directory");
        return Value{};
      });
  cl.AddBootNative("Ljava/util/zip/ZipFile;", "readEmbeddedDirectoryHeader",
      "(Ljava/nio/ByteBuffer;I)J", [](Runtime& vm, Object*, Values args) {
        const auto header = ReadZipDirectoryHeader(vm, args[0].ref(), static_cast<uint32_t>(args[1].i()));
        if (!header || header->Read32(0) != 0x02014b50)
          vm.Fail("Ljava/util/zip/ZipException;", "invalid CEN header (bad signature)");
        return Value::Bits(header->Read32(8) | (uint64_t{header->Read32(28)} << 32));
      });
  cl.AddBootNative("Ljava/util/zip/ZipFile;", "readEmbeddedEntryHeader",
      "(Ljava/util/zip/ZipEntry;Ljava/nio/ByteBuffer;I)Z", [](Runtime& vm, Object*, Values args) {
        const auto header = ReadZipDirectoryHeader(vm, args[1].ref(), static_cast<uint32_t>(args[2].i()));
        if (!header) return Value{};
        auto& entry = vm.NonNull(args[0].ref());
        const auto write = [&](const char* name, const char* signature, Value value) {
          entry.SetField(vm.linker.FindField(*entry.type, name, signature, false).slot, value);
        };
        write("flag", "I", Value::Int(header->Read16(8)));
        write("method", "I", Value::Int(header->Read16(10)));
        write("xdostime", "J", Value::Long(header->Read32(12)));
        write("crc", "J", Value::Long(header->Read32(16)));
        write("csize", "J", Value::Long(header->Read32(20)));
        write("size", "J", Value::Long(header->Read32(24)));
        constexpr uint8_t unix_attributes = 3;
        if (header->bytes[5] == unix_attributes) write("extraAttributes", "I", Value::Int(header->Read16(40)));
        return Value::Int(true);
      });
  for (std::string_view operation : {"stat", "lstat"}) {
    cl.AddBootNative("Landroid/system/Os;", operation, "(Ljava/lang/String;)Landroid/system/StructStat;",
        [operation](Runtime& vm, Object*, Values args) {
          return StatGuestPath(vm, args[0].ref(), operation);
        });
  }
  cl.AddBootNative("Landroid/system/Os;", "statvfs", "(Ljava/lang/String;)Landroid/system/StructStatVfs;",
      [](Runtime& vm, Object*, Values args) {
        if (!args[0].ref()) ThrowErrno(vm, "statvfs", kBadAddress);
        struct statvfs info{};
        const int32_t error = StatGuestSpace(vm, args[0].ref()->text, info);
        if (error) ThrowErrno(vm, "statvfs", error);
        auto& type = vm.linker.Resolve("Landroid/system/StructStatVfs;");
        auto& ctor = vm.linker.FindMethod(type, "<init>", "(JJJJJJJJJJJ)V", false);
        const Value fields[]{Value::Long(info.f_bsize), Value::Long(info.f_frsize), Value::Long(info.f_blocks),
            Value::Long(info.f_bfree), Value::Long(info.f_bavail), Value::Long(info.f_files),
            Value::Long(info.f_ffree), Value::Long(info.f_favail), Value::Long(info.f_fsid),
            Value::Long(info.f_flag), Value::Long(info.f_namemax)};
        return Value::Ref(vm.NewObject(type, ctor, fields));
      });
  cl.AddBootNative("Landroid/system/Os;", "strerror", "(I)Ljava/lang/String;",
      [](Runtime& vm, Object*, Values args) { return DescribeGuestErrno(vm, args[0].i()); });
  cl.AddBootNative("Landroid/system/Os;", "sysconf", "(I)J",
      [](Runtime& vm, Object*, Values args) {
        switch (args[0].i()) {
          case 0x0006: return Value::Long(100); // _SC_CLK_TCK
          case 0x0027: // _SC_PAGESIZE
          case 0x0028: return Value::Long(WA_PAGE_SIZE); // _SC_PAGE_SIZE
          case 0x0060: // _SC_NPROCESSORS_CONF
          case 0x0061: return Value::Long(vm.ProcessorCount()); // _SC_NPROCESSORS_ONLN
          default: return Value::Long(-1);
        }
      });
  cl.AddBootNative("Landroid/system/Os;", "getenv", "(Ljava/lang/String;)Ljava/lang/String;",
      [](Runtime& vm, Object*, Values args) {
        const auto name = EncodeUtf8(vm.NonNull(args[0].ref()).text, false);
        const auto value = vm.GetEnvironment(name);
        return value ? StringValue(vm, *value) : Value{};
      });
  cl.AddBootNative("Landroid/system/Os;", "setenv", "(Ljava/lang/String;Ljava/lang/String;Z)V",
      [](Runtime& vm, Object*, Values args) {
        const auto& name = vm.NonNull(args[0].ref()).text;
        const auto& value = vm.NonNull(args[1].ref()).text;
        if (name.empty() || name.contains(u'=') || name.contains(u'\0') || value.contains(u'\0'))
          ThrowErrno(vm, "setenv", kInvalidArgument);
        try {
          vm.SetEnvironment(EncodeUtf8(name, false), EncodeUtf8(value, false), args[2].i() != 0);
        } catch (const std::bad_alloc&) {
          ThrowErrno(vm, "setenv", kOutOfMemory);
        }
        return Value{};
      });
  cl.AddBootNative("Landroid/net/LocalSocketImpl;", "newSocketDescriptor", "()Ljava/io/FileDescriptor;",
      [](Runtime& vm, Object*, Values) {
        auto handle = std::make_shared<Runtime::FileHandle>(vm.fds);
        const wa_kern_fd_backend_t local_socket{};
        const auto number = wa_kern_fd_table_register_external(vm.fds.get(), &local_socket, nullptr,
                                                              WA_O_RDWR | WA_O_CLOEXEC);
        if (number < 0) vm.Fail("Ljava/io/IOException;", "Cannot allocate local socket descriptor");
        handle->Bind(number);
        return Value::Ref(NewGuestDescriptor(vm, handle));
      });
  auto& file = cl.Define("Ljava/io/File;", kObject, 0, {"Ljava/io/Serializable;"});
  auto& separator = cl.AddField(file, "separator", kString, true);
  auto& path_separator = cl.AddField(file, "pathSeparator", kString, true);
  cl.AddField(file, "separatorChar", "C", true, Value::Int('/'));
  cl.AddField(file, "pathSeparatorChar", "C", true, Value::Int(':'));
  cl.AddMethod(file, "<clinit>", "()V", art::kAccStatic,
      [&separator, &path_separator](Runtime& vm, Object*, Values) {
        separator.value = StringValue(vm, "/");
        path_separator.value = StringValue(vm, ":");
        return Value{};
      });
  cl.AddMethod(file, "<init>", "(Ljava/lang/String;)V", 0,
      [](Runtime& vm, Object* self, Values a) {
        self->SetText(NormalizePath(vm.NonNull(a[0].ref()).text));
        return Value{};
      });
  const Builtin child = [](Runtime& vm, Object* self, Values a) {
    const auto& leaf = vm.NonNull(a[1].ref()).text;
    if (!a[0].ref() || a[0].ref()->text.empty()) self->SetText(NormalizePath(leaf));
    else self->SetText(NormalizePath(a[0].ref()->text + u'/' + leaf));
    return Value{};
  };
  cl.AddMethod(file, "<init>", "(Ljava/io/File;Ljava/lang/String;)V", 0, child);
  cl.AddMethod(file, "<init>", "(Ljava/lang/String;Ljava/lang/String;)V", 0, child);
  const Builtin path = [](Runtime& vm, Object* self, Values) { return StringValue(vm, self->text); };
  cl.AddMethod(file, "getPath", "()Ljava/lang/String;", 0, path);
  cl.AddMethod(file, "toString", "()Ljava/lang/String;", 0, path);
  cl.AddMethod(file, "getAbsolutePath", "()Ljava/lang/String;", 0, [](Runtime& vm, Object* self, Values) {
    if (self->text.starts_with(u'/')) return StringValue(vm, self->text);
    if (vm.options.sandboxed_files) return StringValue(vm, u"/" + self->text);
    std::error_code error;
    auto absolute = std::filesystem::current_path(error);
    if (error) vm.Fail("Ljava/io/IOException;", error.message());
    if (!self->text.empty()) absolute /= EncodeUtf8(self->text, false);
    return StringValue(vm, absolute.string());
  });
  cl.AddMethod(file, "getAbsoluteFile", "()Ljava/io/File;", art::kAccPublic,
      [&file](Runtime& vm, Object* self, Values) {
        RootScope roots(vm);
        const auto absolute = roots.Hold(CallVirtual(vm, self, "getAbsolutePath", "()Ljava/lang/String;"));
        auto* result = vm.heap.Allocate(vm, file);
        result->SetText(vm.NonNull(absolute.ref()).text);
        return Value::Ref(result);
      });
  cl.AddMethod(file, "getCanonicalPath", "()Ljava/lang/String;", 0, [](Runtime& vm, Object* self, Values) {
    std::lock_guard namespace_lock(vm.guest_files_mutex);
    const auto guest_path = self->text.empty() ? std::string("/") : GuestPath(self->text);
    if (guest_path.empty()) vm.Fail("Ljava/io/IOException;", "Invalid file path");
    if (vm.options.sandboxed_files || vm.guest_files.contains(guest_path) ||
        guest_path.starts_with("/data/") || guest_path.starts_with("/storage/")) {
      return StringValue(vm, guest_path);
    }
    std::error_code error;
    const auto absolute = std::filesystem::absolute(EncodeUtf8(self->text, false), error);
    if (error) vm.Fail("Ljava/io/IOException;", error.message());
    const auto canonical = std::filesystem::weakly_canonical(absolute, error);
    if (error) vm.Fail("Ljava/io/IOException;", error.message());
    return StringValue(vm, canonical.string());
  });
  cl.AddMethod(file, "getCanonicalFile", "()Ljava/io/File;", 0,
      [&file](Runtime& vm, Object* self, Values) {
        RootScope roots(vm);
        const auto path = roots.Hold(CallVirtual(vm, self, "getCanonicalPath", "()Ljava/lang/String;"));
        return Value::Ref(vm.NewObject(file, vm.linker.FindMethod(file, "<init>",
            "(Ljava/lang/String;)V", false), {&path, 1}));
      });
  cl.AddMethod(file, "getName", "()Ljava/lang/String;", 0, [](Runtime& vm, Object* self, Values) {
    const auto index = self->text.rfind(u'/');
    return StringValue(vm, index == self->text.npos ? self->text : self->text.substr(index + 1));
  });
  cl.AddMethod(file, "isAbsolute", "()Z", 0, [](Runtime&, Object* self, Values) {
    return Value::Int(self->text.starts_with(u'/'));
  });
  cl.AddMethod(file, "isInvalid", "()Z", 0, [](Runtime&, Object* self, Values) {
    return Value::Int(self->text.contains(u'\0'));
  });
  const auto parent_path = [](Object* self) -> std::u16string_view {
    const auto index = self->text.rfind(u'/');
    if (index == self->text.npos || self->text == u"/") return {};
    return std::u16string_view(self->text).substr(0, std::max<size_t>(1, index));
  };
  cl.AddMethod(file, "getParent", "()Ljava/lang/String;", 0,
      [parent_path](Runtime& vm, Object* self, Values) {
        const auto parent = parent_path(self);
        return parent.empty() ? Value{} : StringValue(vm, std::u16string(parent));
      });
  cl.AddMethod(file, "getParentFile", "()Ljava/io/File;", 0,
      [&file, parent_path](Runtime& vm, Object* self, Values) {
        const auto parent = parent_path(self);
        if (parent.empty()) return Value{};
        auto* result = vm.heap.Allocate(vm, file);
        result->SetText(std::u16string(parent));
        return Value::Ref(result);
      });
  using Type = std::filesystem::file_type;
  cl.AddMethod(file, "isDirectory", "()Z", 0, [](Runtime& vm, Object* self, Values) {
    return Value::Int(FileType(vm, self) == Type::directory);
  });
  cl.AddMethod(file, "isFile", "()Z", 0, [](Runtime& vm, Object* self, Values) {
    return Value::Int(FileType(vm, self) == Type::regular);
  });
  cl.AddMethod(file, "exists", "()Z", 0, [](Runtime& vm, Object* self, Values) {
    return Value::Int(FileType(vm, self) != Type::not_found);
  });
  for (const bool write : {false, true}) {
    cl.AddMethod(file, write ? "canWrite" : "canRead", "()Z", 0, [write](Runtime& vm, Object* self, Values) {
      std::lock_guard namespace_lock(vm.guest_files_mutex);
      const auto path = GuestPath(self->text);
      if (vm.IsAppDataPath(path))
        return Value::Int(access(vm.AppDataBackingPath(path).c_str(), write ? W_OK : R_OK) == 0);
      if (vm.guest_files.contains(path)) return Value::Int(!write || !IsReadOnlyPath(vm, path));
      if (vm.options.sandboxed_files || path.empty() ||
          path.starts_with("/data/") || path.starts_with("/storage/")) return Value::Int(0);
      return Value::Int(access(EncodeUtf8(self->text, false).c_str(), write ? W_OK : R_OK) == 0);
    });
  }
  cl.AddMethod(file, "createNewFile", "()Z", 0, [](Runtime& vm, Object* self, Values) {
    return Value::Int(CreateGuestFile(vm, GuestPath(self->text)));
  });
  cl.AddMethod(file, "getFreeSpace", "()J", art::kAccPublic, [](Runtime& vm, Object* self, Values) {
    struct statvfs info{};
    if (StatGuestSpace(vm, self->text, info) != 0 || !info.f_frsize) return Value::Long(0);
    return Value::Long(std::min<uint64_t>(info.f_bfree, INT64_MAX / info.f_frsize) * info.f_frsize);
  });
  auto& next_temp_file = cl.AddField(file, "tempFileSequence", "J", true);
  const Builtin temp_file = [&file, &next_temp_file](Runtime& vm, Object*, Values a) {
    const auto& prefix = vm.NonNull(a[0].ref()).text;
    if (prefix.size() < 3) vm.Fail("Ljava/lang/IllegalArgumentException;", "Prefix string too short");
    const auto suffix = a[1].ref() ? std::u16string_view(a[1].ref()->text) : u".tmp";
    if (prefix.find_first_of(std::u16string_view(u"/\0", 2)) != prefix.npos ||
        suffix.find_first_of(std::u16string_view(u"/\0", 2)) != suffix.npos) {
      vm.Fail("Ljava/io/IOException;", "Invalid temporary file name");
    }
    const auto property = vm.system_properties.find("java.io.tmpdir");
    const auto directory = a.size() == 3 && a[2].ref() ? GuestPath(a[2].ref()->text)
        : property == vm.system_properties.end() ? "/tmp" : GuestPath(DecodeUtf8(property->second));
    std::lock_guard namespace_lock(vm.guest_files_mutex);
    const auto parent = vm.guest_files.find(directory);
    std::error_code error;
    if (vm.IsAppDataPath(directory) ? !std::filesystem::is_directory(vm.AppDataBackingPath(directory), error)
                                    : parent == vm.guest_files.end() || parent->second) {
      vm.Fail("Ljava/io/IOException;", "Invalid temporary file directory");
    }
    const auto start = (directory == "/" ? directory : directory + '/') + EncodeUtf8(prefix, false);
    const auto end = EncodeUtf8(suffix, false);
    auto* result = vm.heap.Allocate(vm, file);
    for (;;) {
      const auto sequence = next_temp_file.value.j();
      if (sequence == INT64_MAX) vm.Fail("Ljava/io/IOException;", "Temporary file names exhausted");
      next_temp_file.value = Value::Long(sequence + 1);
      const auto path = start + std::to_string(sequence + 1) + end;
      if (CreateGuestFile(vm, path)) {
        result->SetText(DecodeUtf8(path));
        return Value::Ref(result);
      }
    }
  };
  cl.AddMethod(file, "createTempFile", "(Ljava/lang/String;Ljava/lang/String;)Ljava/io/File;",
               art::kAccStatic, temp_file);
  cl.AddMethod(file, "createTempFile", "(Ljava/lang/String;Ljava/lang/String;Ljava/io/File;)Ljava/io/File;",
               art::kAccStatic, temp_file);
  cl.AddMethod(file, "mkdir", "()Z", 0, [](Runtime& vm, Object* self, Values) {
    return Value::Int(MakeDirectory(vm, GuestPath(self->text), false));
  });
  cl.AddMethod(file, "mkdirs", "()Z", 0, [](Runtime& vm, Object* self, Values) {
    return Value::Int(MakeDirectory(vm, GuestPath(self->text), true));
  });
  cl.AddMethod(file, "length", "()J", 0, [](Runtime& vm, Object* self, Values) {
    std::lock_guard namespace_lock(vm.guest_files_mutex);
    const auto path = GuestPath(self->text);
    if (vm.IsAppDataPath(path)) {
      struct stat status{};
      return Value::Long(stat(vm.AppDataBackingPath(path).c_str(), &status) ? 0 : status.st_size);
    }
    const auto entry = vm.guest_files.find(path);
    return Value::Long(entry != vm.guest_files.end() && entry->second && !entry->second->snapshot
        ? entry->second->Size() : 0);
  });
  cl.AddMethod(file, "lastModified", "()J", 0, [](Runtime& vm, Object* self, Values) {
    std::lock_guard namespace_lock(vm.guest_files_mutex);
    const auto path = GuestPath(self->text);
    if (vm.IsAppDataPath(path)) {
      struct stat status{};
      return Value::Long(stat(vm.AppDataBackingPath(path).c_str(), &status) ? 0 : ModifiedMillis(status));
    }
    const auto entry = vm.guest_files.find(path);
    if (entry == vm.guest_files.end() || !entry->second) return Value::Long(0);
    std::lock_guard lock(entry->second->mutex);
    return Value::Long(entry->second->last_modified);
  });
  cl.AddMethod(file, "setLastModified", "(J)Z", 0, [](Runtime& vm, Object* self, Values args) {
    const auto time = args[0].j();
    if (time < 0) vm.Fail("Ljava/lang/IllegalArgumentException;", "Negative modification time");
    std::lock_guard namespace_lock(vm.guest_files_mutex);
    const auto path = GuestPath(self->text);
    if (vm.IsAppDataPath(path)) {
      const timespec times[]{{0, UTIME_OMIT}, {static_cast<time_t>(time / 1000),
                                             static_cast<long>(time % 1000) * 1000000}};
      return Value::Int(utimensat(AT_FDCWD, vm.AppDataBackingPath(path).c_str(), times, 0) == 0);
    }
    const auto entry = vm.guest_files.find(path);
    if (entry == vm.guest_files.end() || !entry->second || vm.read_only_paths.contains(path)) {
      return Value::Int(0);
    }
    std::lock_guard lock(entry->second->mutex);
    entry->second->last_modified = time;
    return Value::Int(1);
  });
  cl.AddMethod(file, "delete", "()Z", 0, [](Runtime& vm, Object* self, Values) {
    std::lock_guard namespace_lock(vm.guest_files_mutex);
    const auto path = GuestPath(self->text);
    if (vm.IsAppDataPath(path)) return Value::Int(std::remove(vm.AppDataBackingPath(path).c_str()) == 0);
    const auto entry = vm.guest_files.find(path);
    if (entry == vm.guest_files.end() || path == "/" || vm.read_only_paths.contains(path)) return Value::Int(0);
    if (!entry->second) {
      const auto prefix = path + '/';
      const auto child = vm.guest_files.lower_bound(prefix);
      if (child != vm.guest_files.end() && child->first.starts_with(prefix)) return Value::Int(0);
    }
    vm.guest_files.erase(entry);
    return Value::Int(1);
  });
  cl.AddMethod(file, "renameTo", "(Ljava/io/File;)Z", 0, [](Runtime& vm, Object* self, Values args) {
    std::lock_guard namespace_lock(vm.guest_files_mutex);
    const auto path = GuestPath(self->text);
    const auto target = GuestPath(vm.NonNull(args[0].ref()).text);
    if (vm.IsAppDataPath(path) || vm.IsAppDataPath(target)) {
      return Value::Int(vm.IsAppDataPath(path) && vm.IsAppDataPath(target) &&
                        std::rename(vm.AppDataBackingPath(path).c_str(), vm.AppDataBackingPath(target).c_str()) == 0);
    }
    const auto source = vm.guest_files.find(path);
    if (source == vm.guest_files.end() || !source->second || target.empty() ||
        IsReadOnlyPath(vm, source->first) || IsReadOnlyPath(vm, target)) return Value::Int(0);
    if (source->first == target) return Value::Int(1);
    const auto parent = vm.guest_files.find(Parent(target));
    const auto existing = vm.guest_files.find(target);
    if (parent == vm.guest_files.end() || parent->second ||
        (existing != vm.guest_files.end() && !existing->second)) return Value::Int(0);
    vm.guest_files.insert_or_assign(target, source->second);
    vm.guest_files.erase(source);
    return Value::Int(1);
  });
  const auto list_files = [](Runtime& vm, Object* self, Object* filter, bool names_only,
                             bool filter_files = false) {
    std::vector<std::string> paths;
    const auto path = GuestPath(self->text);
    {
      std::lock_guard namespace_lock(vm.guest_files_mutex);
      const auto entry = vm.guest_files.find(path);
      const bool host = vm.IsAppDataPath(path);
      if (!host && entry != vm.guest_files.end() && (vm.options.sandboxed_files || path != "/")) {
        if (entry->second) return Value{};
        const auto prefix = path == "/" ? path : path + '/';
        for (auto it = vm.guest_files.lower_bound(prefix);
             it != vm.guest_files.end() && it->first.starts_with(prefix); ++it) {
          const auto child = std::string_view(it->first).substr(prefix.size());
          if (!child.empty() && !child.contains('/')) paths.push_back(it->first);
        }
      } else {
        if (!host && vm.options.sandboxed_files) return Value{};
        std::error_code error;
        const std::filesystem::directory_iterator end;
        const auto directory = host ? vm.AppDataBackingPath(path) : EncodeUtf8(self->text, false);
        for (auto it = std::filesystem::directory_iterator(directory, error);
             !error && it != end; it.increment(error)) {
          paths.push_back(host ? path + '/' + it->path().filename().string() : it->path().string());
        }
        if (error) return Value{};
      }
    }
    RootScope roots(vm);
    roots.Hold(filter);
    Class& file = vm.linker.Resolve("Ljava/io/File;");
    std::vector<Object*> accepted;
    for (const auto& path : paths) {
      Object* name = nullptr;
      if ((filter && !filter_files) || names_only) {
        name = roots.Hold(vm.NewString(DecodeUtf8(std::filesystem::path(path).filename().string())));
      }
      if (filter && !filter_files && !CallVirtual(vm, filter, "accept", "(Ljava/io/File;Ljava/lang/String;)Z",
                                                 std::array{Value::Ref(self), Value::Ref(name)}).i()) continue;
      if (names_only) {
        accepted.push_back(name);
      } else {
        auto* child = roots.Hold(vm.heap.Allocate(vm, file));
        child->SetText(DecodeUtf8(path));
        if (filter && filter_files && !CallVirtual(vm, filter, "accept", "(Ljava/io/File;)Z",
                                                  std::array{Value::Ref(child)}).i()) continue;
        accepted.push_back(child);
      }
    }
    auto* array = vm.NewArray(vm.linker.Resolve(names_only ? "[Ljava/lang/String;" : "[Ljava/io/File;"),
                              accepted.size());
    array->CopyReferenceElements(0, accepted);
    return Value::Ref(array);
  };
  cl.AddMethod(file, "listFiles", "()[Ljava/io/File;", 0, [list_files](Runtime& vm, Object* self, Values) {
    return list_files(vm, self, nullptr, false);
  });
  cl.AddMethod(file, "listFiles", "(Ljava/io/FilenameFilter;)[Ljava/io/File;", 0,
               [list_files](Runtime& vm, Object* self, Values a) {
    return list_files(vm, self, a[0].ref(), false);
  });
  cl.AddMethod(file, "listFiles", "(Ljava/io/FileFilter;)[Ljava/io/File;", 0,
               [list_files](Runtime& vm, Object* self, Values a) {
    return list_files(vm, self, a[0].ref(), false, true);
  });
  cl.AddMethod(file, "list", "()[Ljava/lang/String;", 0, [list_files](Runtime& vm, Object* self, Values) {
    return list_files(vm, self, nullptr, true);
  });
  cl.AddMethod(file, "list", "(Ljava/io/FilenameFilter;)[Ljava/lang/String;", 0,
               [list_files](Runtime& vm, Object* self, Values a) {
    return list_files(vm, self, a[0].ref(), true);
  });

  auto& fd = cl.Define("Ljava/io/FileDescriptor;", kObject, art::kAccFinal);
  Field& android_fd = cl.AddField(fd, "descriptor", "I", false);
  Field& host_fd = cl.AddField(fd, "fd", "I", false);
  cl.AddField(fd, "handle", "J", false);
  const Builtin set_fd = [&android_fd, &host_fd](Runtime&, Object* self, Values a) {
    const Value descriptor = a.empty() ? Value::Int(-1) : a[0];
    self->fields[android_fd.slot] = self->fields[host_fd.slot] = descriptor;
    return Value{};
  };
  cl.AddMethod(fd, "<init>", "()V", 0, set_fd);
  cl.AddMethod(fd, "<init>", "(I)V", 0, set_fd);
  cl.AddMethod(fd, "setInt$", "(I)V", 0, set_fd);
  cl.AddMethod(fd, "getInt$", "()I", 0,
      [&android_fd](Runtime&, Object* self, Values) { return self->fields[android_fd.slot]; });
  cl.AddMethod(fd, "valid", "()Z", 0, [&android_fd](Runtime&, Object* self, Values) {
    return Value::Int(self->fields[android_fd.slot].i() >= 0);
  });
  cl.AddMethod(fd, "sync", "()V", 0, [&android_fd](Runtime& vm, Object* self, Values) {
    if (const auto handle = vm.FindFileHandle(self)) {
      if (fd::sync(handle->Pin()) < 0) vm.Fail("Ljava/io/SyncFailedException;");
    } else {
      const auto number = self->fields[android_fd.slot].i();
      if ((number != 1 && number != 2) || std::fflush(number == 1 ? stdout : stderr))
        vm.Fail("Ljava/io/SyncFailedException;");
    }
    return Value{};
  });
  const std::array standard{&cl.AddField(fd, "in", fd.descriptor, true),
      &cl.AddField(fd, "out", fd.descriptor, true), &cl.AddField(fd, "err", fd.descriptor, true)};
  cl.AddMethod(fd, "<clinit>", "()V", art::kAccStatic,
      [&fd, &android_fd, &host_fd, standard](Runtime& vm, Object*, Values) {
        for (size_t number = 0; number < standard.size(); ++number) {
          auto* descriptor = vm.heap.Allocate(vm, fd);
          descriptor->fields[android_fd.slot] = descriptor->fields[host_fd.slot] = Value::Int(number);
          standard[number]->value = Value::Ref(descriptor);
        }
        return Value{};
      });
  BindFileStreams(cl, android_fd, host_fd);

  Class& parcel_fd = cl.Define("Landroid/os/ParcelFileDescriptor;", kObject, 0, {"Ljava/io/Closeable;"});
  Field& wrapped = cl.AddField(parcel_fd, "descriptor", "Ljava/io/FileDescriptor;", false);
  cl.AddMethod(parcel_fd, "<init>", "(Ljava/io/FileDescriptor;)V", 0,
      [&wrapped](Runtime& vm, Object* self, Values a) {
        self->SetField(wrapped.slot, Value::Ref(&vm.NonNull(a[0].ref())));
        return Value{};
      });
  const Builtin detach = [&wrapped, &android_fd, &host_fd](Runtime& vm, Object* self, Values) {
    Object& fd = vm.NonNull(self->fields[wrapped.slot].ref());
    if (vm.FindFileHandle(&fd)) {
      vm.Fail("Ljava/lang/UnsupportedOperationException;", "Guest files have no operating-system descriptor");
    }
    Value current = fd.fields[android_fd.slot];
    fd.fields[host_fd.slot] = fd.fields[android_fd.slot] = Value::Int(-1);
    return current;
  };
  cl.AddMethod(parcel_fd, "detachFd", "()I", 0, detach);
  cl.AddMethod(parcel_fd, "close", "()V", 0, [detach, &wrapped, &android_fd, &host_fd](Runtime& vm, Object* self, Values a) {
    auto& descriptor = vm.NonNull(self->fields[wrapped.slot].ref());
    if (vm.CloseFileHandle(&descriptor)) {
      descriptor.fields[android_fd.slot] = descriptor.fields[host_fd.slot] = Value::Int(-1);
      return Value{};
    }
    const jint fd = detach(vm, self, a).i();
    if (fd >= 0 && wa_kern_fd_table_close(vm.fds.get(), fd) != 0) vm.Fail("Ljava/io/IOException;", "Could not close file descriptor");
    return Value{};
  });
}

}  // namespace wa::interp
