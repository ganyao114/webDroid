#include "boot.h"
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
  const int64_t modified = host ? ModifiedMillis(host_stat) : file ? file->last_modified : 0;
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
  for (; !path.empty(); path = Parent(path)) {
    if (vm.read_only_paths.contains(path)) return true;
    if (path == "/") break;
  }
  return false;
}

bool CreateGuestFile(Runtime& vm, std::string_view path) {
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

Object* NewGuestDescriptor(Runtime& vm, std::string_view exhaustion = "Ljava/io/IOException;") {
  if (vm.next_file_descriptor == INT32_MAX)
    vm.Fail(exhaustion, "File descriptors exhausted");
  auto& type = vm.linker.Resolve("Ljava/io/FileDescriptor;");
  auto& ctor = vm.linker.FindMethod(type, "<init>", "(I)V", false);
  const Value number = Value::Int(vm.next_file_descriptor++);
  return vm.NewObject(type, ctor, {&number, 1});
}

Value Open(Runtime& vm, Object* name_object, bool readable, bool writable, bool append, bool truncate) {
  constexpr auto kMissing = "Ljava/io/FileNotFoundException;";
  const auto& name = vm.NonNull(name_object).text;
  const auto path = GuestPath(name);
  if (vm.IsAppDataPath(path)) {
    auto backing = std::make_shared<Runtime::FileHandle::HostFile>(-1);
    int flags = writable ? (readable ? O_RDWR : O_WRONLY) | O_CREAT : O_RDONLY;
    if (truncate) flags |= O_TRUNC;
    // Preserve the trailing slash check done by the OS for regular files.
    auto filename = vm.AppDataBackingPath(path);
    if (name.ends_with(u'/')) filename += '/';
    backing->fd = open(filename.c_str(), flags, 0600);
    struct stat status{};
    if (backing->fd < 0 || fstat(backing->fd, &status) || !S_ISREG(status.st_mode)) {
      vm.Fail(kMissing, EncodeUtf8(name, false));
    }
    auto* descriptor = NewGuestDescriptor(vm, kMissing);
    vm.file_handles.emplace(descriptor, Runtime::FileHandle{
        {}, 0, readable, writable, append, std::move(backing)});
    return Value::Ref(descriptor);
  }
  auto entry = vm.guest_files.find(path);
  if (path.empty() || (entry != vm.guest_files.end() && !entry->second) ||
      (writable && IsReadOnlyPath(vm, path))) {
    vm.Fail(kMissing, EncodeUtf8(name, false));
  }
  if (entry == vm.guest_files.end()) {
    const auto parent = vm.guest_files.find(Parent(path));
    if (!writable || parent == vm.guest_files.end() || parent->second) {
      vm.Fail(kMissing, EncodeUtf8(name, false));
    }
  }
  auto* descriptor = NewGuestDescriptor(vm, kMissing);
  if (entry == vm.guest_files.end()) {
    entry = vm.guest_files.emplace(path,
        std::make_shared<Runtime::GuestFile>(Runtime::GuestFile{{}, NowMillis()})).first;
  }
  auto file = entry->second;
  if (file->snapshot) {
    const auto contents = file->snapshot();
    file = std::make_shared<Runtime::GuestFile>(Runtime::GuestFile{
        std::vector<uint8_t>(contents.begin(), contents.end()), file->last_modified});
  }
  vm.file_handles.emplace(descriptor, Runtime::FileHandle{std::move(file), 0, readable, writable, append});
  if (truncate) {
    entry->second->bytes.clear();
    entry->second->last_modified = NowMillis();
  }
  return Value::Ref(descriptor);
}

Runtime::FileHandle& Handle(Runtime& vm, Object& descriptor) {
  const auto entry = vm.file_handles.find(&descriptor);
  if (entry == vm.file_handles.end()) {
    vm.Fail("Ljava/io/IOException;", "Bad file descriptor");
  }
  return entry->second;
}

Runtime::FileHandle& Handle(Runtime& vm, Object& descriptor, bool writable) {
  auto& handle = Handle(vm, descriptor);
  if (!(writable ? handle.writable : handle.readable)) vm.Fail("Ljava/io/IOException;", "Bad file descriptor");
  return handle;
}

struct ByteArrayRange {
  std::span<Value> elements;
  DirectBufferMemory* memory;
  size_t offset, size;

  bool CopyFrom(size_t start, std::span<const uint8_t> source) const {
    if (source.empty()) return true;
    if (memory) return memory->Write(offset + start, source);
    for (size_t i = 0; i < source.size(); ++i) {
      elements[offset + start + i] = Value::Int(static_cast<int8_t>(source[i]));
    }
    return true;
  }

  bool CopyTo(size_t start, std::span<uint8_t> destination) const {
    if (destination.empty()) return true;
    if (memory) return memory->Read(offset + start, destination);
    for (size_t i = 0; i < destination.size(); ++i) {
      destination[i] = static_cast<uint8_t>(elements[offset + start + i].i());
    }
    return true;
  }
};

ByteArrayRange Buffer(Runtime& vm, Values args) {
  auto& array = vm.NonNull(args[0].ref());
  auto* memory = vm.DirectArray(array);
  const auto size = memory ? memory->size : array.elements.size();
  const int32_t offset = args[1].i(), length = args[2].i();
  if (offset < 0 || length < 0 || uint64_t(offset) + length > size) {
    vm.Fail("Ljava/lang/IndexOutOfBoundsException;");
  }
  return {array.elements, memory, static_cast<size_t>(offset), static_cast<size_t>(length)};
}

int32_t ReadBackingFile(Runtime::FileHandle& handle, const ByteArrayRange& buffer, size_t length,
                        std::span<uint8_t> bytes) {
  size_t total = 0;
  while (total < length) {
    const auto size = std::min(bytes.size(), length - total);
    const auto count = handle.backing ? pread(handle.backing->fd, bytes.data(), size, handle.position)
                                     : handle.file->reader(bytes.data(), size, handle.position);
    if (handle.backing && count < 0 && errno == EINTR) continue;
    if (count < 0 || static_cast<uint64_t>(count) > size) return -1;
    if (count == 0) break;
    if (!buffer.CopyFrom(total, bytes.first(count))) return -1;
    handle.position += count;
    total += count;
  }
  return total;
}

int32_t ReadFile(Runtime::FileHandle& handle, const ByteArrayRange& buffer) {
  const auto size = handle.Size();
  if (handle.position >= size) return 0;
  const auto count = std::min<uint64_t>(buffer.size, size - handle.position);
  if (handle.backing || handle.file->reader) {
    if (buffer.memory && count > 4096) {
      // Bulk reads into mapped buffers avoid one host file read per page.
      std::vector<uint8_t> bytes(std::min<uint64_t>(count, 256 * 1024));
      return ReadBackingFile(handle, buffer, count, bytes);
    }
    std::array<uint8_t, 4096> bytes;
    return ReadBackingFile(handle, buffer, count, bytes);
  }
  if (!buffer.CopyFrom(0, std::span(handle.file->bytes).subspan(handle.position, count))) return -1;
  handle.position += count;
  return count;
}

void WriteFile(Runtime& vm, Runtime::FileHandle& handle, const ByteArrayRange& buffer) {
  const auto position = handle.append ? handle.Size() : handle.position;
  if (handle.backing) {
    if (position > INT64_MAX || buffer.size > INT64_MAX - position)
      vm.Fail("Ljava/io/IOException;", "File is too large");
    std::array<uint8_t, 4096> bytes;
    for (size_t written = 0; written < buffer.size;) {
      auto chunk = std::span(bytes).first(std::min(bytes.size(), buffer.size - written));
      if (!buffer.CopyTo(written, chunk)) vm.Fail("Ljava/io/IOException;", "Cannot read array backing memory");
      const auto count = pwrite(handle.backing->fd, chunk.data(), chunk.size(), position + written);
      if (count < 0 && errno == EINTR) continue;
      if (count <= 0) vm.Fail("Ljava/io/IOException;", "Cannot write app data file");
      written += count;
    }
    handle.position = position + buffer.size;
    return;
  }
  auto& bytes = handle.file->bytes;
  if (position > bytes.max_size() || buffer.size > bytes.max_size() - position) {
    vm.Fail("Ljava/io/IOException;", "File is too large");
  }
  const auto end = position + buffer.size;
  if (end > bytes.size()) bytes.resize(end);
  if (!buffer.CopyTo(0, std::span(bytes).subspan(position, buffer.size))) {
    vm.Fail("Ljava/io/IOException;", "Cannot read array backing memory");
  }
  handle.position = end;
  handle.file->last_modified = NowMillis();
}

void ResizeFile(Runtime& vm, Runtime::FileHandle& handle, uint64_t size) {
  if (handle.backing) {
    if (size > INT64_MAX || ftruncate(handle.backing->fd, size))
      vm.Fail("Ljava/io/IOException;", "Cannot resize app data file");
  } else {
    if (size > handle.file->bytes.max_size()) vm.Fail("Ljava/io/IOException;", "Invalid file length");
    handle.file->bytes.resize(size);
    handle.file->last_modified = NowMillis();
  }
  handle.position = std::min(size, handle.position);
}

void BindFileStreams(ClassLinker& cl, const Field& android_fd, const Field& host_fd) {
  constexpr auto kIn = "Ljava/io/FileInputStream;";
  constexpr auto kOut = "Ljava/io/FileOutputStream;";
  constexpr auto kRandom = "Ljava/io/RandomAccessFile;";
  constexpr auto kChannel = "Lsun/nio/ch/FileChannelImpl;";
  const Builtin close_stream = [&android_fd, &host_fd](Runtime& vm, Object* self, Values) {
    auto& descriptor = Descriptor(vm, self);
    vm.file_handles.erase(&descriptor);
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
    return Value::Long(Handle(vm, Descriptor(vm, self)).Size());
  });
  cl.AddBootNative(kChannel, "position0", "(J)J", [](Runtime& vm, Object* self, Values args) {
    auto& handle = Handle(vm, Descriptor(vm, self));
    if (args[0].j() >= 0) handle.position = args[0].j();
    return Value::Long(handle.append && args[0].j() < 0 ? handle.Size() : handle.position);
  });
  cl.AddBootNative(kChannel, "truncate0", "(J)V", [](Runtime& vm, Object* self, Values args) {
    auto& handle = Handle(vm, Descriptor(vm, self), true);
    const auto size = static_cast<uint64_t>(args[0].j());
    if (size < handle.Size()) ResizeFile(vm, handle, size);
    else handle.position = std::min(handle.position, size);
    return Value{};
  });
  cl.AddBootNative(kChannel, "read0", "([BIIJ)I", [](Runtime& vm, Object* self, Values args) {
    const auto buffer = Buffer(vm, args.first(3));
    auto& handle = Handle(vm, Descriptor(vm, self), false);
    auto positioned = handle;
    const auto offset = args[3].j();
    if (offset >= 0) positioned.position = offset;
    const auto count = ReadFile(offset < 0 ? handle : positioned, buffer);
    if (count < 0) vm.Fail("Ljava/io/IOException;", "Cannot read mounted file");
    return Value::Int(count == 0 && buffer.size ? -1 : count);
  });
  cl.AddBootNative(kChannel, "write0", "([BIIJ)V", [](Runtime& vm, Object* self, Values args) {
    const auto buffer = Buffer(vm, args.first(3));
    auto& handle = Handle(vm, Descriptor(vm, self), true);
    auto positioned = handle;
    const auto offset = args[3].j();
    if (offset >= 0) {
      positioned.position = offset;
      positioned.append = false;
    }
    if (buffer.size) WriteFile(vm, offset < 0 ? handle : positioned, buffer);
    return Value{};
  });
  const Builtin read = [&android_fd](Runtime& vm, Object* self, Values args) {
    const auto buffer = Buffer(vm, args);
    if (buffer.size == 0) return Value::Int(0);
    auto& descriptor = Descriptor(vm, self);
    if (descriptor.fields[android_fd.slot].i() == 0) return Value::Int(-1);
    const auto count = ReadFile(Handle(vm, descriptor, false), buffer);
    if (count < 0) vm.Fail("Ljava/io/IOException;", "Cannot read mounted file");
    return Value::Int(count == 0 ? -1 : count);
  };
  cl.AddBootNative(kIn, "readBytes", "([BII)I", read);
  cl.AddBootNative(kRandom, "readBytes", "([BII)I", read);
  cl.AddBootNative("Landroid/system/Os;", "pread", "(Ljava/io/FileDescriptor;[BIIJ)I",
      [](Runtime& vm, Object*, Values args) {
        const auto buffer = Buffer(vm, args.subspan(1, 3));
        const auto entry = vm.file_handles.find(args[0].ref());
        if (entry == vm.file_handles.end() || !entry->second.readable) {
          ThrowErrno(vm, "pread", kBadDescriptor);
        }
        const auto offset = args[4].j();
        if (offset < 0) ThrowErrno(vm, "pread", kInvalidArgument);
        auto handle = entry->second;
        handle.position = offset;
        const auto count = ReadFile(handle, buffer);
        if (count < 0) ThrowErrno(vm, "pread", kIoError);
        return Value::Int(count);
      });
  const Builtin length = [&android_fd](Runtime& vm, Object* self, Values) {
    auto& descriptor = Descriptor(vm, self);
    return Value::Long(descriptor.fields[android_fd.slot].i() == 0 ? 0 : Handle(vm, descriptor, false).Size());
  };
  cl.AddBootNative(kIn, "length0", "()J", length);
  cl.AddBootNative(kRandom, "length", "()J", length);
  const Builtin position = [&android_fd](Runtime& vm, Object* self, Values) {
    auto& descriptor = Descriptor(vm, self);
    return Value::Long(descriptor.fields[android_fd.slot].i() == 0 ? 0 : Handle(vm, descriptor, false).position);
  };
  cl.AddBootNative(kIn, "position0", "()J", position);
  cl.AddBootNative(kRandom, "getFilePointer", "()J", position);
  cl.AddBootNative(kRandom, "seek0", "(J)V", [](Runtime& vm, Object* self, Values args) {
    if (args[0].j() < 0) vm.Fail("Ljava/io/IOException;", "Negative seek offset");
    Handle(vm, Descriptor(vm, self), false).position = args[0].j();
    return Value{};
  });
  cl.AddBootNative(kRandom, "setLength0", "(J)V", [](Runtime& vm, Object* self, Values args) {
    ResizeFile(vm, Handle(vm, Descriptor(vm, self), true), args[0].j());
    return Value{};
  });
  cl.AddBootNative(kIn, "available0", "()I", [&android_fd](Runtime& vm, Object* self, Values) {
    auto& descriptor = Descriptor(vm, self);
    if (descriptor.fields[android_fd.slot].i() == 0) return Value::Int(0);
    const auto& handle = Handle(vm, descriptor, false);
    const auto size = handle.Size();
    const auto remaining = size - std::min<uint64_t>(size, handle.position);
    return Value::Int(std::min<uint64_t>(INT32_MAX, remaining));
  });
  cl.AddBootNative(kIn, "skip0", "(J)J", [&android_fd](Runtime& vm, Object* self, Values args) {
    auto& descriptor = Descriptor(vm, self);
    if (descriptor.fields[android_fd.slot].i() == 0) return Value::Long(0);
    auto& handle = Handle(vm, descriptor, false);
    const auto position = static_cast<int64_t>(handle.position), amount = args[0].j();
    if (amount < -position || amount > INT64_MAX - position) {
      vm.Fail("Ljava/io/IOException;", "Invalid file position");
    }
    handle.position = position + amount;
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
    WriteFile(vm, Handle(vm, descriptor, true), buffer);
    return Value{};
  };
  cl.AddBootNative(kOut, "writeBytes", "([BII)V", write);
  cl.AddBootNative(kRandom, "writeBytes", "([BII)V", write);
}

void MountReadOnly(Runtime& vm, std::string_view name, std::shared_ptr<Runtime::GuestFile> file) {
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
  std::string cpuinfo = "Processor\t: AArch64 Processor rev 0 (aarch64)\n";
  for (int core = 0; core < 4; ++core) {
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
  mount("/sys/devices/system/cpu/possible", "0-3\n");
  mount("/sys/devices/system/cpu/present", "0-3\n");
  mount("/sys/devices/system/cpu/online", "0-3\n");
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

Runtime::FileHandle::HostFile::~HostFile() {
  if (fd >= 0) close(fd);
}

uint64_t Runtime::FileHandle::Size() const {
  if (!backing) return file->Size();
  struct stat status{};
  return fstat(backing->fd, &status) ? 0 : status.st_size;
}

std::string Runtime::AppDataBackingPath(std::string_view path) const {
  if (app_data_backing.empty() || !IsAppDataPath(path)) return std::string(path);
  const auto normalized = std::filesystem::path(path).lexically_normal().string();
  if (!IsAppDataPath(normalized)) return normalized;
  return app_data_backing + normalized.substr(app_data_directory.size());
}

std::string Runtime::AppDataGuestPath(std::string_view path) const {
  if (!app_data_backing.empty() && path.starts_with(app_data_backing) &&
      (path.size() == app_data_backing.size() || path[app_data_backing.size()] == '/')) {
    return app_data_directory + std::string(path.substr(app_data_backing.size()));
  }
  return std::string(path);
}

void Vm::SetAppDataDirectory(std::string path, std::string backing) {
  std::filesystem::create_directories(backing.empty() ? path : backing);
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
  MountReadOnlyFile(path, static_cast<uint64_t>(status.st_size),
      [backing = std::move(backing)](void* data, size_t count, uint64_t offset) {
        ssize_t result;
        do {
          result = pread(fileno(backing.get()), data, count, static_cast<off_t>(offset));
        } while (result < 0 && errno == EINTR);
        return result;
      });
}

std::optional<std::span<const uint8_t>> Vm::ReadGuestFile(std::string_view path) const {
  return runtime_->ReadGuestFile(path);
}

std::optional<std::span<const uint8_t>> Runtime::ReadGuestFile(std::string_view path) const {
  const auto entry = guest_files.find(path);
  if (entry == guest_files.end() || !entry->second || entry->second->reader) return std::nullopt;
  auto& file = *entry->second;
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
        auto handle = Handle(vm, Descriptor(vm, &vm.NonNull(args[0].ref())), false);
        handle.position = offset;
        const auto count = ReadFile(handle, {{}, buffer->backing->get(), buffer->offset,
                                             static_cast<size_t>(buffer->capacity)});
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
          entry.fields[vm.linker.FindField(*entry.type, name, signature, false).slot] = value;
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
      [](Runtime&, Object*, Values args) {
        switch (args[0].i()) {
          case 0x0006: return Value::Long(100); // _SC_CLK_TCK
          case 0x0027: // _SC_PAGESIZE
          case 0x0028: return Value::Long(WA_PAGE_SIZE); // _SC_PAGE_SIZE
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
      [](Runtime& vm, Object*, Values) { return Value::Ref(NewGuestDescriptor(vm)); });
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
    const auto path = GuestPath(self->text);
    if (vm.IsAppDataPath(path)) {
      struct stat status{};
      return Value::Long(stat(vm.AppDataBackingPath(path).c_str(), &status) ? 0 : ModifiedMillis(status));
    }
    const auto entry = vm.guest_files.find(path);
    return Value::Long(entry != vm.guest_files.end() && entry->second ? entry->second->last_modified : 0);
  });
  cl.AddMethod(file, "setLastModified", "(J)Z", 0, [](Runtime& vm, Object* self, Values args) {
    const auto time = args[0].j();
    if (time < 0) vm.Fail("Ljava/lang/IllegalArgumentException;", "Negative modification time");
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
    entry->second->last_modified = time;
    return Value::Int(1);
  });
  cl.AddMethod(file, "delete", "()Z", 0, [](Runtime& vm, Object* self, Values) {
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
    for (size_t i = 0; i < accepted.size(); ++i) array->elements[i] = Value::Ref(accepted[i]);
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
    const auto handle = vm.file_handles.find(self);
    if (handle != vm.file_handles.end()) {
      if (handle->second.backing && fsync(handle->second.backing->fd)) vm.Fail("Ljava/io/SyncFailedException;");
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
        self->fields[wrapped.slot] = Value::Ref(&vm.NonNull(a[0].ref()));
        return Value{};
      });
  const Builtin detach = [&wrapped, &android_fd, &host_fd](Runtime& vm, Object* self, Values) {
    Object& fd = vm.NonNull(self->fields[wrapped.slot].ref());
    if (vm.file_handles.contains(&fd)) {
      vm.Fail("Ljava/lang/UnsupportedOperationException;", "Guest files have no operating-system descriptor");
    }
    Value current = fd.fields[android_fd.slot];
    fd.fields[host_fd.slot] = fd.fields[android_fd.slot] = Value::Int(-1);
    return current;
  };
  cl.AddMethod(parcel_fd, "detachFd", "()I", 0, detach);
  cl.AddMethod(parcel_fd, "close", "()V", 0, [detach, &wrapped, &android_fd, &host_fd](Runtime& vm, Object* self, Values a) {
    auto& descriptor = vm.NonNull(self->fields[wrapped.slot].ref());
    if (vm.file_handles.erase(&descriptor)) {
      descriptor.fields[android_fd.slot] = descriptor.fields[host_fd.slot] = Value::Int(-1);
      return Value{};
    }
    const jint fd = detach(vm, self, a).i();
    if (fd >= 0 && close(fd) != 0) vm.Fail("Ljava/io/IOException;", "Could not close file descriptor");
    return Value{};
  });
}

}  // namespace wa::interp
