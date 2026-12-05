#include "boot.h"
#include "posix_fd.h"
#include "linux_errno.h"

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <bit>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <fstream>
#include <limits>
#include <net/if.h>
#include <numbers>
#include <netdb.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sstream>
#include <thread>
#include <tuple>
#include <unordered_set>
#include <sys/ioctl.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <unistd.h>

#include <android-base/parsebool.h>
#include <android-base/parseint.h>
#include <android-base/properties.h>

#if defined(__EMSCRIPTEN__)
#include <emscripten/emscripten.h>
#include <emscripten/heap.h>
#include <linebreak.h>
#elif defined(__APPLE__)
#include <ifaddrs.h>
#include <mach/mach.h>
#elif defined(__linux__)
#include <ifaddrs.h>
#include <sys/sysinfo.h>
#endif

#include "interpreter/safe_math.h"
#include "software_raster.h"

namespace wa::interp {

#ifdef __EMSCRIPTEN__
namespace {
std::atomic<int32_t> browser_dns_signal{0};
}

int32_t BrowserDnsSignal() { return browser_dns_signal.load(std::memory_order_relaxed); }
#endif



PlatformMemoryStats GetPlatformMemoryStats() {
#if defined(__EMSCRIPTEN__)
  const auto total = static_cast<int64_t>(emscripten_get_heap_size());
  const auto used = reinterpret_cast<uintptr_t>(sbrk(0));
  const auto free = total - std::min<uint64_t>(used, total);
  return {total, static_cast<int64_t>(free), static_cast<int64_t>(free)};
#elif defined(__APPLE__)
  const auto page_size = std::max(0L, sysconf(_SC_PAGESIZE));
  const auto total = static_cast<int64_t>(std::max(0L, sysconf(_SC_PHYS_PAGES))) * page_size;
  vm_statistics64_data_t info{};
  mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
  const auto host = mach_host_self();
  const auto status = host_statistics64(host, HOST_VM_INFO64, reinterpret_cast<host_info64_t>(&info), &count);
  mach_port_deallocate(mach_task_self(), host);
  if (status != KERN_SUCCESS) return {.total = total};
  // Mach includes speculative pages in free_count.
  const auto free = static_cast<int64_t>(info.free_count - std::min(info.free_count, info.speculative_count)) * page_size;
  const auto available = (static_cast<int64_t>(info.free_count) + info.inactive_count) * page_size;
  return {total, std::min(free, total), std::min(available, total)};
#elif defined(__linux__)
  struct sysinfo info{};
  if (sysinfo(&info) != 0) return {};
  const auto total = static_cast<int64_t>(info.totalram) * info.mem_unit;
  const auto free = static_cast<int64_t>(info.freeram) * info.mem_unit;
  const auto available = free + static_cast<int64_t>(info.bufferram) * info.mem_unit;
  return {total, std::min(free, total), std::min(available, total)};
#else
  return {};
#endif
}

namespace {

Value ArrayCopy(Runtime& vm, Object*, Values args) {
  auto& from = vm.NonNull(args[0].ref());
  auto& to = vm.NonNull(args[2].ref());
  if (!from.type->IsArray() || !to.type->IsArray()) vm.Fail("Ljava/lang/ArrayStoreException;");
  if ((from.type->IsPrimitiveArray() || to.type->IsPrimitiveArray()) && from.type != to.type) {
    vm.Fail("Ljava/lang/ArrayStoreException;");
  }
  const auto src = args[1].i(), dst = args[3].i(), len = args[4].i();
  if (src < 0 || dst < 0 || len < 0 || static_cast<uint64_t>(src) + len > vm.ArrayLength(from) ||
      static_cast<uint64_t>(dst) + len > vm.ArrayLength(to)) {
    vm.Fail("Ljava/lang/ArrayIndexOutOfBoundsException;");
  }
  vm.CopyArrayElements(to, dst, from, src, len);
  return {};
}

template<class Integer> Integer JavaRound(double value) {
  if (std::isnan(value)) return 0;
  if (value >= static_cast<double>(std::numeric_limits<Integer>::max())) return std::numeric_limits<Integer>::max();
  if (value <= static_cast<double>(std::numeric_limits<Integer>::min())) return std::numeric_limits<Integer>::min();
  const double floor = std::floor(value);
  return static_cast<Integer>(floor + (value - floor >= 0.5));
}

template<class T> T Clamp(Runtime& vm, T value, T low, T high) {
  if constexpr (std::is_floating_point_v<T>) {
    if (std::isnan(low) || std::isnan(high) || low > high ||
        (low == 0 && high == 0 && !std::signbit(low) && std::signbit(high))) {
      vm.Fail("Ljava/lang/IllegalArgumentException;");
    }
    if (value == 0) {
      if (high == 0 && std::signbit(high)) return high;
      if (low == 0 && !std::signbit(low)) return low;
    }
  } else if (low > high) {
    vm.Fail("Ljava/lang/IllegalArgumentException;");
  }
  return std::clamp(value, low, high);
}

void InstallMath(ClassLinker& cl, std::string_view descriptor) {
  Class& math = cl.Define(descriptor, kObject, art::kAccFinal);
  cl.AddField(math, "E", "D", true, Value::Double(std::numbers::e));
  cl.AddField(math, "PI", "D", true, Value::Double(std::numbers::pi));
  auto& random = cl.AddField(math, "randomNumberGenerator", "Ljava/util/Random;", true);
  random.flags |= art::kAccPrivate;
  cl.AddMethod(math, "random", "()D", art::kAccStatic, [&random](Runtime& vm, Object*, Values) {
    if (!random.value.ref()) {
      RootScope roots(vm);
      auto& type = vm.linker.Resolve("Ljava/util/Random;");
      vm.linker.Initialize(type);
      auto* instance = roots.Hold(vm.heap.Allocate(vm, type));
      vm.Invoke(vm.linker.FindMethod(type, "<init>", "()V", false), instance, {});
      random.value = Value::Ref(instance);
    }
    return CallVirtual(vm, random.value.ref(), "nextDouble", "()D");
  });
  cl.AddMethod(math, "abs", "(I)I", art::kAccStatic, [](Runtime&, Object*, Values a) {
    return Value::Int(a[0].i() < 0 ? art::interpreter::SafeSub(0, a[0].i()) : a[0].i());
  });
  cl.AddMethod(math, "abs", "(J)J", art::kAccStatic, [](Runtime&, Object*, Values a) {
    return Value::Long(a[0].j() < 0 ? art::interpreter::SafeSub(int64_t{0}, a[0].j()) : a[0].j());
  });
  cl.AddMethod(math, "abs", "(F)F", art::kAccStatic,
      [](Runtime&, Object*, Values a) { return Value::Float(std::fabs(a[0].f())); });
  cl.AddMethod(math, "abs", "(D)D", art::kAccStatic,
      [](Runtime&, Object*, Values a) { return Value::Double(std::fabs(a[0].d())); });
  const auto exact = [&]<typename Operation>(const char* name, Operation operation) {
    cl.AddMethod(math, name, "(II)I", art::kAccStatic, [operation](Runtime& vm, Object*, Values a) {
      int32_t result;
      if (operation(a[0].i(), a[1].i(), &result)) vm.Fail("Ljava/lang/ArithmeticException;", "integer overflow");
      return Value::Int(result);
    });
    cl.AddMethod(math, name, "(JJ)J", art::kAccStatic, [operation](Runtime& vm, Object*, Values a) {
      int64_t result;
      if (operation(a[0].j(), a[1].j(), &result)) vm.Fail("Ljava/lang/ArithmeticException;", "long overflow");
      return Value::Long(result);
    });
  };
  exact("addExact", [](auto x, auto y, auto* result) { return __builtin_add_overflow(x, y, result); });
  exact("subtractExact", [](auto x, auto y, auto* result) { return __builtin_sub_overflow(x, y, result); });
  exact("multiplyExact", [](auto x, auto y, auto* result) { return __builtin_mul_overflow(x, y, result); });
  cl.AddMethod(math, "multiplyExact", "(JI)J", art::kAccStatic, [](Runtime& vm, Object*, Values a) {
    int64_t result;
    if (__builtin_mul_overflow(a[0].j(), a[1].i(), &result)) vm.Fail("Ljava/lang/ArithmeticException;", "long overflow");
    return Value::Long(result);
  });
  const auto floor_operation = [](Runtime& vm, int64_t x, int64_t y, bool divide) {
    if (y == 0) vm.Fail("Ljava/lang/ArithmeticException;", "/ by zero");
    if (x == INT64_MIN && y == -1) return divide ? x : int64_t{0};
    const auto remainder = x % y;
    const bool round_down = remainder != 0 && (remainder < 0) != (y < 0);
    return divide ? x / y - round_down : remainder + (round_down ? y : 0);
  };
  for (const bool divide : {true, false}) {
    const auto* name = divide ? "floorDiv" : "floorMod";
    cl.AddMethod(math, name, "(II)I", art::kAccStatic, [floor_operation, divide](Runtime& vm, Object*, Values a) {
      return Value::Int(static_cast<int32_t>(floor_operation(vm, a[0].i(), a[1].i(), divide)));
    });
    cl.AddMethod(math, name, "(JJ)J", art::kAccStatic, [floor_operation, divide](Runtime& vm, Object*, Values a) {
      return Value::Long(floor_operation(vm, a[0].j(), a[1].j(), divide));
    });
    cl.AddMethod(math, name, divide ? "(JI)J" : "(JI)I", art::kAccStatic,
        [floor_operation, divide](Runtime& vm, Object*, Values a) {
          const auto result = floor_operation(vm, a[0].j(), a[1].i(), divide);
          return divide ? Value::Long(result) : Value::Int(static_cast<int32_t>(result));
        });
  }
  const auto ulp = [](auto value) {
    using Float = decltype(value);
    using Limits = std::numeric_limits<Float>;
    value = std::fabs(value);
    if (!std::isfinite(value)) return value;
    if (value < Limits::min()) return Limits::denorm_min();
    return std::ldexp(Float{1}, std::ilogb(value) - (Limits::digits - 1));
  };
  cl.AddMethod(math, "ulp", "(F)F", art::kAccStatic,
      [ulp](Runtime&, Object*, Values a) { return Value::Float(ulp(a[0].f())); });
  cl.AddMethod(math, "ulp", "(D)D", art::kAccStatic,
      [ulp](Runtime&, Object*, Values a) { return Value::Double(ulp(a[0].d())); });
  for (bool max : {false, true}) {
    const auto name = max ? "max" : "min";
    cl.AddMethod(math, name, "(II)I", art::kAccStatic, [max](Runtime&, Object*, Values a) {
      return Value::Int(max ? std::max(a[0].i(), a[1].i()) : std::min(a[0].i(), a[1].i()));
    });
    cl.AddMethod(math, name, "(JJ)J", art::kAccStatic, [max](Runtime&, Object*, Values a) {
      return Value::Long(max ? std::max(a[0].j(), a[1].j()) : std::min(a[0].j(), a[1].j()));
    });
    const auto pick = [max](auto left, auto right) {
      if (std::isnan(left)) return left;
      if (std::isnan(right)) return right;
      if (left == 0 && right == 0) {
        const bool negative = max ? std::signbit(left) && std::signbit(right)
                                  : std::signbit(left) || std::signbit(right);
        return negative ? -decltype(left){0} : decltype(left){0};
      }
      return max ? std::max(left, right) : std::min(left, right);
    };
    cl.AddMethod(math, name, "(FF)F", art::kAccStatic, [pick](Runtime&, Object*, Values a) {
      return Value::Float(pick(a[0].f(), a[1].f()));
    });
    cl.AddMethod(math, name, "(DD)D", art::kAccStatic, [pick](Runtime&, Object*, Values a) {
      return Value::Double(pick(a[0].d(), a[1].d()));
    });
  }
  using Unary = double (*)(double);
  for (const auto& [name, function] : std::initializer_list<std::pair<const char*, Unary>>{
           {"floor", std::floor}, {"ceil", std::ceil}, {"rint", [](double value) { return __builtin_roundeven(value); }},
           {"sqrt", std::sqrt}, {"cbrt", std::cbrt},
           {"exp", std::exp}, {"log", std::log}, {"sin", std::sin}, {"cos", std::cos}, {"tan", std::tan},
           {"acos", std::acos}, {"atan", std::atan},
           {"toRadians", [](double degrees) { return degrees * (std::numbers::pi / 180.0); }},
           {"toDegrees", [](double radians) { return radians * (180.0 / std::numbers::pi); }},
           {"signum", [](double value) { return value == 0 || std::isnan(value) ? value : std::copysign(1., value); }}}) {
    cl.AddMethod(math, name, "(D)D", art::kAccStatic,
        [function](Runtime&, Object*, Values a) { return Value::Double(function(a[0].d())); });
  }
  using Binary = double (*)(double, double);
  for (const auto& [name, function] : std::initializer_list<std::pair<const char*, Binary>>{
           {"pow", [](double base, double exp) {
              if (std::isinf(exp) && std::fabs(base) == 1) return std::numeric_limits<double>::quiet_NaN();
              return std::pow(base, exp);
            }}, {"atan2", std::atan2}, {"hypot", std::hypot}}) {
    cl.AddMethod(math, name, "(DD)D", art::kAccStatic,
        [function](Runtime&, Object*, Values a) { return Value::Double(function(a[0].d(), a[1].d())); });
  }
  cl.AddMethod(math, "signum", "(F)F", art::kAccStatic, [](Runtime&, Object*, Values a) {
    const float value = a[0].f();
    return Value::Float(value == 0 || std::isnan(value) ? value : std::copysign(1.f, value));
  });
  cl.AddMethod(math, "round", "(F)I", art::kAccStatic,
      [](Runtime&, Object*, Values a) { return Value::Int(JavaRound<int32_t>(a[0].f())); });
  cl.AddMethod(math, "round", "(D)J", art::kAccStatic,
      [](Runtime&, Object*, Values a) { return Value::Long(JavaRound<int64_t>(a[0].d())); });
  cl.AddMethod(math, "clamp", "(JII)I", art::kAccStatic,
      [](Runtime& vm, Object*, Values a) { return Value::Int(Clamp<int64_t>(vm, a[0].j(), a[1].i(), a[2].i())); });
  cl.AddMethod(math, "clamp", "(JJJ)J", art::kAccStatic,
      [](Runtime& vm, Object*, Values a) { return Value::Long(Clamp(vm, a[0].j(), a[1].j(), a[2].j())); });
  cl.AddMethod(math, "clamp", "(FFF)F", art::kAccStatic,
      [](Runtime& vm, Object*, Values a) { return Value::Float(Clamp(vm, a[0].f(), a[1].f(), a[2].f())); });
  cl.AddMethod(math, "clamp", "(DDD)D", art::kAccStatic,
      [](Runtime& vm, Object*, Values a) { return Value::Double(Clamp(vm, a[0].d(), a[1].d(), a[2].d())); });
}

std::string NativePathError(Runtime& vm, Object* path_object) {
  const auto path = EncodeUtf8(vm.NonNull(path_object).text, false);
  if (path.empty() || path.front() != '/' || path.find('\0') != path.npos)
    return "Expected an absolute native library path: " + path;
  auto* libraries = vm.NativeLibraries();
  return libraries ? libraries->Load(path) : "No APK native library source for " + path;
}

Value LoadNativePath(Runtime& vm, Object* path) {
  const auto error = NativePathError(vm, path);
  if (!error.empty()) vm.Fail("Ljava/lang/UnsatisfiedLinkError;", error);
  return {};
}

Value LoadNativeName(Runtime& vm, Object* loader, Object* name_object) {
  const auto name = EncodeUtf8(vm.NonNull(name_object).text, false);
  if (vm.guest_library_observer) vm.guest_library_observer(name);
  if (name.empty() || name.find_first_of("/\\") != name.npos || name.find('\0') != name.npos)
    vm.Fail("Ljava/lang/UnsatisfiedLinkError;", "Invalid native library name: " + name);
  if (loader) {
    const Value arg = Value::Ref(name_object);
    RootScope roots(vm);
    auto* path = roots.Hold(CallVirtual(vm, loader, "findLibrary", "(Ljava/lang/String;)Ljava/lang/String;", {&arg, 1}).ref());
    if (path) return LoadNativePath(vm, path);
    vm.Fail("Ljava/lang/UnsatisfiedLinkError;", "ClassLoader could not find lib" + name + ".so");
  }
  auto* libraries = vm.NativeLibraries();
  const auto path = libraries ? libraries->FindLibrary(name) : std::string{};
  if (path.empty()) vm.Fail("Ljava/lang/UnsatisfiedLinkError;", "APK does not contain lib" + name + ".so");
  const auto error = libraries->Load(path);
  if (!error.empty()) vm.Fail("Ljava/lang/UnsatisfiedLinkError;", error);
  return {};
}

Value LoadNativeForClass(Runtime& vm, Object* cls, Object* name) {
  RootScope roots(vm);
  auto* loader = cls ? roots.Hold(CallVirtual(vm, cls, "getClassLoader", "()Ljava/lang/ClassLoader;").ref()) : nullptr;
  return LoadNativeName(vm, loader, name);
}

struct SocketAddress {
  sockaddr_storage storage{};
  socklen_t length = 0;

  sockaddr* Address() { return reinterpret_cast<sockaddr*>(&storage); }
  const sockaddr* Address() const { return reinterpret_cast<const sockaddr*>(&storage); }
};

SocketAddress MakeSocketAddress(Runtime& vm, Object* bytes, int port, uint32_t scope) {
  auto& array = vm.NonNull(bytes);
  const auto count = vm.ArrayLength(array);
  SocketAddress result;
  const auto copy = [&](void* address) { vm.ReadPrimitiveArray(array, 0, {static_cast<uint8_t*>(address), count}); };
  if (count == sizeof(in_addr)) {
    sockaddr_in ip{};
    ip.sin_family = AF_INET;
    ip.sin_port = htons(port);
#ifdef __APPLE__
    ip.sin_len = sizeof(ip);
#endif
    copy(&ip.sin_addr);
    result.length = sizeof(ip);
    std::memcpy(&result.storage, &ip, sizeof(ip));
  } else if (count == sizeof(in6_addr)) {
    sockaddr_in6 ip{};
    ip.sin6_family = AF_INET6;
    ip.sin6_port = htons(port);
    ip.sin6_scope_id = scope;
#ifdef __APPLE__
    ip.sin6_len = sizeof(ip);
#endif
    copy(&ip.sin6_addr);
    result.length = sizeof(ip);
    std::memcpy(&result.storage, &ip, sizeof(ip));
  } else {
    vm.Fail("Ljava/net/UnknownHostException;", "Invalid IP address length");
  }
  return result;
}

SocketAddress ReadSocketAddress(Runtime& vm, Object* address, int port) {
  RootScope roots(vm, {}, address);
  auto* bytes = roots.Hold(CallVirtual(vm, address, "getAddress", "()[B").ref());
  const auto scope = address->type->descriptor == "Ljava/net/Inet6Address;"
      ? CallVirtual(vm, address, "getScopeId", "()I").i() : 0;
  return MakeSocketAddress(vm, bytes, port, scope);
}

struct SocketPin {
  fd::DescriptorPtr descriptor;
  operator int() const { return fd::posix_fd(descriptor)->fd; }
};

SocketPin StreamFd(Runtime& vm, Object* self) {
  Runtime::FileHandlePtr socket;
  {
    std::lock_guard lock(vm.file_handles_mutex);
    const auto it = vm.stream_sockets.find(self);
    if (it != vm.stream_sockets.end()) socket = it->second;
  }
  auto pin = socket ? socket->Pin() : nullptr;
  if (!fd::posix_fd(pin)) vm.Fail("Ljava/net/SocketException;", "Socket is not connected");
  return {std::move(pin)};
}

[[noreturn]] void SocketFailure(Runtime& vm, int error, bool connecting = false) {
  const char* type = error == ETIMEDOUT ? "Ljava/net/SocketTimeoutException;" :
      connecting && error == ECONNREFUSED ? "Ljava/net/ConnectException;" :
      connecting && (error == ENETUNREACH || error == EHOSTUNREACH) ? "Ljava/net/NoRouteToHostException;" :
      "Ljava/net/SocketException;";
  vm.Fail(type, std::strerror(error));
}

void InstallStreamSockets(Runtime& vm) {
  constexpr auto owner = "Ljava/net/EmbeddedSocketImpl;";
  auto& linker = vm.linker;
  linker.AddBootNative(owner, "open", "(Ljava/net/InetAddress;I)V", [](Runtime& vm, Object* self, Values args) {
    if (!vm.host_stream_sockets.open) vm.Fail("Ljava/net/SocketException;", "No hosted TCP transport is available");
    const auto address = ReadSocketAddress(vm, &vm.NonNull(args[0].ref()), args[1].i());
    auto socket = std::make_shared<Runtime::FileHandle>(vm.fds);
    const int raw = vm.host_stream_sockets.open(address.Address(), address.length);
    if (raw < 0) SocketFailure(vm, errno, true);
    const auto adopt = vm.host_stream_sockets.adopt;
    const auto number = adopt ? adopt(vm.fds.get(), raw) :
        fd::adopt_posix(vm.fds.get(), raw, WA_O_RDWR | WA_O_NONBLOCK | WA_O_CLOEXEC);
    if (number < 0) SocketFailure(vm, adopt ? errno : wa::host_errno(-number), true);
    socket->Bind(number);
    std::lock_guard lock(vm.file_handles_mutex);
    vm.stream_sockets.insert_or_assign(self, std::move(socket));
    self->has_native_resources = true;
    return Value{};
  });
  linker.AddBootNative(owner, "finishConnect", "()Z", [](Runtime& vm, Object* self, Values) {
    const auto result = vm.host_stream_sockets.finish(StreamFd(vm, self));
    if (result < 0 && errno != EINTR) SocketFailure(vm, errno, true);
    return Value::Int(result > 0);
  });
  for (const bool write : {false, true}) {
    linker.AddBootNative(owner, write ? "send" : "receive", "([BII)I", [write](Runtime& vm, Object* self, Values args) {
      const auto fd = StreamFd(vm, self);
      auto& array = vm.NonNull(args[0].ref());
      const auto offset = args[1].i();
      const auto length = args[2].i();
      if (offset < 0 || length < 0 || static_cast<uint64_t>(offset) + length > vm.ArrayLength(array))
        vm.Fail("Ljava/lang/IndexOutOfBoundsException;");
      if (length == 0) return Value::Int(0);
      std::array<uint8_t, 16 * 1024> buffer;
      const auto count = std::min<int>(length, buffer.size());
      if (write) vm.ReadPrimitiveArray(array, offset, std::span(buffer).first(count));
      const auto processed = fd::transfer(fd.descriptor, buffer.data(), count, write, -1, true);
      if (processed < 0) {
        const auto error = wa::host_errno(-processed);
        if (error == EAGAIN || error == EWOULDBLOCK || error == EINTR) return Value::Int(-2);
        SocketFailure(vm, error);
      }
      if (!write) {
        if (processed == 0) return Value::Int(-1);
        vm.WritePrimitiveArray(array, offset, std::span(buffer).first(processed));
      }
      return Value::Int(processed);
    });
  }
  linker.AddBootNative(owner, "available", "()I", [](Runtime& vm, Object* self, Values) {
    int available = 0;
    if (ioctl(StreamFd(vm, self), FIONREAD, &available) < 0) SocketFailure(vm, errno);
    return Value::Int(available);
  });
  linker.AddBootNative(owner, "applyOption", "(II)V", [](Runtime& vm, Object* self, Values args) {
    const auto fd = StreamFd(vm, self);
    const int id = args[0].i();
    const int level = id == 1 ? IPPROTO_TCP : SOL_SOCKET;
    const int option = id == 1 ? TCP_NODELAY : id == 8 ? SO_KEEPALIVE : id == 4097 ? SO_SNDBUF :
                       id == 4098 ? SO_RCVBUF : id == 4 ? SO_REUSEADDR : -1;
    if (option < 0) vm.Fail("Ljava/net/SocketException;", "Unsupported TCP socket option");
    if (vm.host_stream_sockets.set_option(fd, level, option, args[1].i()) < 0) SocketFailure(vm, errno);
    return Value{};
  });
  linker.AddBootNative(owner, "shutdown", "(I)V", [](Runtime& vm, Object* self, Values args) {
    if (vm.host_stream_sockets.shutdown(StreamFd(vm, self), args[0].i()) < 0) SocketFailure(vm, errno);
    return Value{};
  });
  linker.AddBootNative(owner, "dispose", "()V", [](Runtime& vm, Object* self, Values) {
    decltype(vm.stream_sockets)::node_type closed;
    {
      std::lock_guard lock(vm.file_handles_mutex);
      closed = vm.stream_sockets.extract(self);
    }
    return Value{};
  });
}

Value NewInetAddress(Runtime& vm, const sockaddr& address, Object* hostname) {
  const bool ipv6 = address.sa_family == AF_INET6;
  const size_t length = ipv6 ? sizeof(in6_addr) : sizeof(in_addr);
  const auto* ip6 = reinterpret_cast<const sockaddr_in6*>(&address);
  const auto* ip4 = reinterpret_cast<const sockaddr_in*>(&address);
  const auto* bytes = reinterpret_cast<const uint8_t*>(ipv6
      ? static_cast<const void*>(&ip6->sin6_addr) : static_cast<const void*>(&ip4->sin_addr));
  RootScope roots(vm, {}, hostname);
  auto* array = roots.Hold(vm.NewArray(vm.linker.Resolve("[B"), length));
  vm.WritePrimitiveArray(*array, 0, {bytes, length});
  auto& type = vm.linker.Resolve("Ljava/net/InetAddress;");
  auto& method = vm.linker.FindMethod(type, "getByAddress", "(Ljava/lang/String;[BI)Ljava/net/InetAddress;", true);
  const int scope = ipv6 && ip6->sin6_scope_id ? static_cast<int>(ip6->sin6_scope_id) : -1;
  const Value args[]{Value::Ref(hostname), Value::Ref(array), Value::Int(scope)};
  return vm.Invoke(method, nullptr, args);
}

#if defined(__APPLE__) || defined(__linux__)
std::span<const uint8_t> IpBytes(const sockaddr& address) {
  if (address.sa_family == AF_INET) {
    const auto& ip = reinterpret_cast<const sockaddr_in&>(address).sin_addr;
    return {reinterpret_cast<const uint8_t*>(&ip), sizeof(ip)};
  }
  if (address.sa_family != AF_INET6) return {};
  const auto& ip = reinterpret_cast<const sockaddr_in6&>(address).sin6_addr;
  return {reinterpret_cast<const uint8_t*>(&ip), sizeof(ip)};
}

std::string ResolverInterface(const std::vector<sockaddr_storage>& servers, const ifaddrs* interfaces) {
  for (const auto& server : servers) {
    const auto& address = reinterpret_cast<const sockaddr&>(server);
    const int socket_fd = socket(address.sa_family, SOCK_DGRAM, 0);
    if (socket_fd < 0) continue;
    const socklen_t size = address.sa_family == AF_INET ? sizeof(sockaddr_in) : sizeof(sockaddr_in6);
    sockaddr_storage local{};
    socklen_t local_size = sizeof(local);
    const auto result = connect(socket_fd, &address, size) == 0 &&
        getsockname(socket_fd, reinterpret_cast<sockaddr*>(&local), &local_size) == 0;
    close(socket_fd);
    if (!result) continue;
    const auto bytes = IpBytes(reinterpret_cast<const sockaddr&>(local));
    for (auto* item = interfaces; item; item = item->ifa_next) {
      if (item->ifa_addr && (item->ifa_flags & (IFF_UP | IFF_LOOPBACK)) == IFF_UP &&
          std::ranges::equal(bytes, IpBytes(*item->ifa_addr))) return item->ifa_name;
    }
  }
  return {};
}

Value PopulateHostedLinkProperties(Runtime& vm, Object*, Values args) {
  auto* properties = args[0].ref();
  std::ifstream resolver("/etc/resolv.conf");
  std::vector<sockaddr_storage> servers;
  std::string domains;
  for (std::string line; std::getline(resolver, line);) {
    if (const auto comment = line.find('#'); comment != line.npos) line.resize(comment);
    std::istringstream fields(line);
    std::string key, value;
    if (!(fields >> key >> value)) continue;
    if (key == "search" || key == "domain") {
      domains = value;
      while (fields >> value) domains += ' ' + value;
    } else if (key == "nameserver") {
      addrinfo hints{};
      hints.ai_flags = AI_NUMERICHOST | AI_NUMERICSERV;
      hints.ai_socktype = SOCK_DGRAM;
      addrinfo* raw = nullptr;
      if (getaddrinfo(value.c_str(), "53", &hints, &raw) != 0) continue;
      const std::unique_ptr<addrinfo, decltype(&freeaddrinfo)> result(raw, freeaddrinfo);
      if (!result || result->ai_addrlen > sizeof(sockaddr_storage) || IpBytes(*result->ai_addr).empty()) continue;
      auto& server = servers.emplace_back();
      std::memcpy(&server, result->ai_addr, result->ai_addrlen);
    }
  }
  for (const auto& server : servers) {
    const auto ip = NewInetAddress(vm, reinterpret_cast<const sockaddr&>(server), nullptr);
    const Value value[]{ip};
    CallVirtual(vm, properties, "addDnsServer", "(Ljava/net/InetAddress;)Z", value);
  }
  if (!domains.empty()) {
    const Value value[]{StringValue(vm, domains)};
    CallVirtual(vm, properties, "setDomains", "(Ljava/lang/String;)V", value);
  }

  ifaddrs* raw = nullptr;
  if (getifaddrs(&raw) != 0) return {};
  const std::unique_ptr<ifaddrs, decltype(&freeifaddrs)> interfaces(raw, freeifaddrs);
  const auto name = ResolverInterface(servers, raw);
  if (name.empty()) return {};
  RootScope roots(vm, args);
  const auto interface_name = roots.Hold(StringValue(vm, name));
  CallVirtual(vm, properties, "setInterfaceName", "(Ljava/lang/String;)V", {&interface_name, 1});
  auto& link = vm.linker.Resolve("Landroid/net/LinkAddress;");
  auto& link_constructor = vm.linker.FindMethod(link, "<init>", "(Ljava/net/InetAddress;I)V", false);
  auto& prefix = vm.linker.Resolve("Landroid/net/IpPrefix;");
  auto& prefix_constructor = vm.linker.FindMethod(prefix, "<init>", "(Ljava/net/InetAddress;I)V", false);
  auto& route = vm.linker.Resolve("Landroid/net/RouteInfo;");
  auto& route_constructor = vm.linker.FindMethod(route, "<init>",
      "(Landroid/net/IpPrefix;Ljava/net/InetAddress;Ljava/lang/String;)V", false);
  for (auto* item = raw; item; item = item->ifa_next) {
    if (!item->ifa_name || name != item->ifa_name || !item->ifa_addr || !item->ifa_netmask) continue;
    const auto mask = IpBytes(*item->ifa_netmask);
    if (mask.empty() || mask.size() != IpBytes(*item->ifa_addr).size()) continue;
    int width = 0;
    for (const auto byte : mask) width += std::popcount(byte);
    RootScope entry(vm);
    const auto address = entry.Hold(NewInetAddress(vm, *item->ifa_addr, nullptr));
    const Value link_args[]{address, Value::Int(width)};
    const Value link_address = entry.Hold(Value::Ref(vm.NewObject(link, link_constructor, link_args)));
    CallVirtual(vm, properties, "addLinkAddress", "(Landroid/net/LinkAddress;)Z", {&link_address, 1});
    const auto destination = entry.Hold(Value::Ref(vm.NewObject(prefix, prefix_constructor, link_args)));
    const Value route_args[]{destination, Value::Ref(nullptr), interface_name};
    const Value connected = entry.Hold(Value::Ref(vm.NewObject(route, route_constructor, route_args)));
    CallVirtual(vm, properties, "addRoute", "(Landroid/net/RouteInfo;)Z", {&connected, 1});
  }
  return {};
}
#endif

Value HostedInterfaceAddresses(Runtime& vm, Object*, Values) {
  auto& array_type = vm.linker.Resolve("[Landroid/system/StructIfaddrs;");
#ifdef __EMSCRIPTEN__
  // The browser's TCP bridge does not expose the host's network interfaces.
  return Value::Ref(vm.NewArray(array_type, 0));
#else
  ifaddrs* first = nullptr;
  if (getifaddrs(&first) != 0) SocketFailure(vm, errno);
  const std::unique_ptr<ifaddrs, decltype(&freeifaddrs)> interfaces(first, freeifaddrs);
  std::vector<const ifaddrs*> ip_addresses;
  for (auto* item = first; item; item = item->ifa_next) {
    if (item->ifa_name && item->ifa_addr && !IpBytes(*item->ifa_addr).empty()) ip_addresses.push_back(item);
  }

  RootScope roots(vm);
  auto* entries = roots.Hold(vm.NewArray(array_type, ip_addresses.size()));
  auto& type = *array_type.component;
  auto& constructor = vm.linker.FindMethod(type, "<init>",
      "(Ljava/lang/String;ILjava/net/InetAddress;Ljava/net/InetAddress;Ljava/net/InetAddress;[B)V", false);
  for (size_t i = 0; i < ip_addresses.size(); ++i) {
    const auto& item = *ip_addresses[i];
    RootScope fields(vm);
    const auto name = fields.Hold(StringValue(vm, item.ifa_name));
    const auto address = fields.Hold(NewInetAddress(vm, *item.ifa_addr, nullptr));
    const auto mask = item.ifa_netmask && !IpBytes(*item.ifa_netmask).empty()
        ? fields.Hold(NewInetAddress(vm, *item.ifa_netmask, nullptr)) : Value{};
    const auto broadcast = (item.ifa_flags & IFF_BROADCAST) && item.ifa_broadaddr &&
        item.ifa_broadaddr->sa_family == AF_INET
        ? fields.Hold(NewInetAddress(vm, *item.ifa_broadaddr, nullptr)) : Value{};
    int flags = 0;
    for (const auto [host, android] : {std::pair{IFF_UP, 1}, {IFF_LOOPBACK, 8},
         {IFF_POINTOPOINT, 16}, {IFF_RUNNING, 64}, {IFF_MULTICAST, 4096}}) {
      if (item.ifa_flags & host) flags |= android;
    }
    const Value args[]{name, Value::Int(flags), address, mask, broadcast, Value{}};
    vm.StoreArrayElement(*entries, i, Value::Ref(vm.NewObject(type, constructor, args)));
  }
  return Value::Ref(entries);
#endif
}

#ifdef __EMSCRIPTEN__
constexpr int kDnsPending = INT32_MIN;

EM_JS(double, StartHostedDns, (const char* host, std::atomic<int32_t>* signal), {
  const bridge = Module['waNetBridge'];
  if (!bridge?.bindNativeClientSignal?.(wasmMemory, signal >>> 0)) return -2147483648;
  return bridge.startResolve(UTF8ToString(host), 0, 0);
});

EM_JS(int, ReadHostedDns, (uint32_t request, char* output, size_t capacity), {
  const bridge = Module['waNetBridge'];
  bridge.pump();
  return bridge.readResolve(request >>> 0, HEAPU8.subarray(output >>> 0, (output + capacity) >>> 0)) ??
      -2147483648;
});

EM_JS(int, WaitHostedDns, (uint32_t request, char* output, size_t capacity, double timeout), {
  return Module['waNetBridge'].waitResolve(request >>> 0,
      HEAPU8.subarray(output >>> 0, (output + capacity) >>> 0), timeout);
});

EM_JS(void, FinishHostedDns, (uint32_t request), {
  Module['waNetBridge'].finishResolve(request >>> 0);
});

int HostedDnsStatus(int result) {
  // The bridge sends Linux errno values even when the resolver runs on macOS.
  if (!result || result == -2) return EAI_NONAME;
  if (result == -11 || result == -110) return EAI_AGAIN;
  errno = result == -13 ? EACCES : result == -1 ? EPERM : EIO;
  return EAI_SYSTEM;
}

std::optional<int> LookupBrowserAddress(Runtime& vm, const char* host, const addrinfo& hints, addrinfo** list) {
  auto* worker = vm.active_worker;
  if (!vm.options.browser_worker_scheduling || !worker || worker->native_wakeup ||
      vm.current_thread_field->value.ref() != worker->thread)
    return std::nullopt;
  using Clock = std::chrono::steady_clock;
  using namespace std::chrono_literals;
  struct ReleaseRequest {
    uint32_t& request;
    bool suspended = false;
    ~ReleaseRequest() {
      if (request && !suspended) FinishHostedDns(std::exchange(request, 0));
    }
  } release{worker->dns_request};
  if (!worker->dns_request) {
    std::array<uint8_t, 16> numeric{};
    if (inet_pton(AF_INET, host, numeric.data()) == 1 || inet_pton(AF_INET6, host, numeric.data()) == 1)
      return std::nullopt;
    const auto request = StartHostedDns(host, &browser_dns_signal);
    if (request == kDnsPending) return std::nullopt;
    if (request < 0) return HostedDnsStatus(static_cast<int>(request));
    worker->dns_request = static_cast<uint32_t>(request);
    worker->dns_deadline = Clock::now() + 30s;
  }

  // Sample before draining the ring so a DNS reply racing the drain wakes the
  // saved Java frame. Other guest threads and UI frames can run in the meantime.
  const auto observed = BrowserDnsSignal();
  std::array<char, 32 * (INET6_ADDRSTRLEN + IF_NAMESIZE)> addresses;
  const auto capacity = addresses.size() - 1;
  auto length = ReadHostedDns(worker->dns_request, addresses.data(), capacity);
  if (length == kDnsPending) {
    const auto remaining = worker->dns_deadline - Clock::now();
    if (remaining > Clock::duration::zero()) {
      if (vm.SuspendWorkerForDns(worker->dns_deadline, observed)) {
        release.suspended = true;
        return 0;
      }
      // A JNI callback can leave native frames on the stack. Keep the
      // synchronous ABI for that case and finish the same DNS request.
      length = WaitHostedDns(worker->dns_request, addresses.data(), capacity,
          std::chrono::duration<double, std::milli>(remaining).count());
    } else {
      length = -11;
    }
  }
  if (length <= 0) return HostedDnsStatus(length);

  addrinfo numeric = hints;
  numeric.ai_flags = AI_NUMERICHOST;
  addresses[length] = '\0';
  auto** tail = list;
  for (char* address = addresses.data(); address && address < addresses.data() + length;) {
    char* end = std::strchr(address, '\n');
    if (end) *end++ = '\0';
    if (getaddrinfo(address, nullptr, &numeric, tail) == 0) {
      while (*tail) tail = &(*tail)->ai_next;
    }
    address = end;
  }
  return *list ? 0 : EAI_NONAME;
}
#endif

Value LookupInetAddress(Runtime& vm, Object* hostname, bool numeric, int32_t network) {
  constexpr auto unknown = "Ljava/net/UnknownHostException;";
  if (network != 0) vm.Fail(unknown, "The specified Android network is unavailable");
  if (numeric && !hostname) return {};
  const auto host = EncodeUtf8(vm.NonNull(hostname).text);
  if (host.empty() || host.contains('\0')) {
    if (numeric) return {};
    vm.Fail(unknown, "Invalid host name");
  }
  if (numeric && !host.contains(':')) {
    sockaddr_in ipv4{};
    ipv4.sin_family = AF_INET;
    if (inet_pton(AF_INET, host.c_str(), &ipv4.sin_addr) != 1) return {};
    return NewInetAddress(vm, reinterpret_cast<const sockaddr&>(ipv4), nullptr);
  }
  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_flags = numeric ? AI_NUMERICHOST : AI_ADDRCONFIG;
  addrinfo* raw = nullptr;
  const auto lookup = vm.host_address_lookup ? vm.host_address_lookup : ::getaddrinfo;
#ifdef __EMSCRIPTEN__
  const auto browser_status = numeric ? std::nullopt : LookupBrowserAddress(vm, host.c_str(), hints, &raw);
  if (vm.dex_exit == Runtime::DexExit::WorkerSuspended) return {};
  const auto status = browser_status ? *browser_status : lookup(host.c_str(), nullptr, &hints, &raw);
#else
  const auto status = lookup(host.c_str(), nullptr, &hints, &raw);
#endif
  const std::unique_ptr<addrinfo, decltype(&freeaddrinfo)> list(raw, freeaddrinfo);
  if (status) {
    if (numeric) return {};
    if (status == EAI_SYSTEM && (errno == EACCES || errno == EPERM))
      vm.Fail("Ljava/lang/SecurityException;", "Hostname lookup permission denied");
    vm.Fail(unknown, host + ": " + gai_strerror(status));
  }
  std::vector<const sockaddr*> addresses;
  for (auto* entry = list.get(); entry; entry = entry->ai_next) {
    if (!entry->ai_addr) continue;
    const auto family = entry->ai_family;
    if ((family == AF_INET && entry->ai_addrlen >= sizeof(sockaddr_in)) ||
        (family == AF_INET6 && entry->ai_addrlen >= sizeof(sockaddr_in6))) {
      addresses.push_back(entry->ai_addr);
    }
  }
  if (addresses.empty()) {
    if (numeric) return {};
    vm.Fail(unknown, host);
  }
  if (numeric) return NewInetAddress(vm, *addresses.front(), nullptr);
  RootScope roots(vm, {}, hostname);
  auto* array = roots.Hold(vm.NewArray(vm.linker.Resolve("[Ljava/net/InetAddress;"), addresses.size()));
  for (size_t i = 0; i < addresses.size(); ++i) vm.StoreArrayElement(
      *array, i, NewInetAddress(vm, *addresses[i], hostname));
  return Value::Ref(array);
}

bool ProbeInetAddress(Runtime& vm, Values args, bool icmp) {
  const auto destination = ReadSocketAddress(vm, args[0].ref(), icmp ? 0 : 7);
  const auto family = destination.Address()->sa_family;
  const bool ipv6 = family == AF_INET6;
  const auto ttl = args[3].i();
  const auto timeout = args[2].i();
  struct Socket {
    int fd;
    ~Socket() { if (fd >= 0) close(fd); }
  } socket{::socket(family, icmp ? SOCK_DGRAM : SOCK_STREAM,
                    icmp ? (ipv6 ? IPPROTO_ICMPV6 : IPPROTO_ICMP) : 0)};
  if (socket.fd < 0) return false;
  if (ttl > 0 && setsockopt(socket.fd, ipv6 ? IPPROTO_IPV6 : IPPROTO_IP,
                            ipv6 ? IPV6_UNICAST_HOPS : IP_TTL, &ttl, sizeof(ttl)) < 0) return false;
  if (args[1].ref()) {
    const auto source = ReadSocketAddress(vm, args[1].ref(), 0);
    if (bind(socket.fd, source.Address(), source.length) < 0) return false;
  }
  if (!icmp) {
    if (fcntl(socket.fd, F_SETFL, O_NONBLOCK) < 0) return false;
    if (connect(socket.fd, destination.Address(), destination.length) == 0) return true;
    if (errno == ECONNREFUSED) return true;
    if (errno != EINPROGRESS && errno != EWOULDBLOCK) return false;
    pollfd ready{socket.fd, POLLOUT, 0};
    if (poll(&ready, 1, timeout) <= 0) return false;
    int error = 0;
    socklen_t length = sizeof(error);
    return getsockopt(socket.fd, SOL_SOCKET, SO_ERROR, &error, &length) == 0 &&
        (error == 0 || error == ECONNREFUSED);
  }

  // ICMP datagram sockets let the host kernel manage the echo identifier.
  std::array<uint8_t, 8> packet{static_cast<uint8_t>(ipv6 ? 128 : 8), 0, 0, 0, 0, 0, 0, 1};
  if (!ipv6) {
    const auto checksum = static_cast<uint16_t>(~((packet[0] << 8) + packet[7]));
    packet[2] = checksum >> 8;
    packet[3] = checksum;
  }
  if (sendto(socket.fd, packet.data(), packet.size(), 0, destination.Address(), destination.length)
      != static_cast<ssize_t>(packet.size())) return false;
  pollfd ready{socket.fd, POLLIN, 0};
  if (poll(&ready, 1, timeout) <= 0) return false;
  std::array<uint8_t, 128> response{};
  const auto received = recv(socket.fd, response.data(), response.size(), MSG_DONTWAIT);
  const auto offset = !ipv6 && response[0] >> 4 == 4 ? (response[0] & 15) * 4 : 0;
  return received >= offset + 8 && response[offset] == (ipv6 ? 129 : 0) &&
      response[offset + 1] == 0 && response[offset + 6] == 0 && response[offset + 7] == 1;
}

void InstallInetAddresses(ClassLinker& cl) {
  constexpr auto interfaces = "Ljava/net/NetworkInterface;";
  cl.AddBootNative(interfaces, "getHostedIfaddrs", "()[Landroid/system/StructIfaddrs;", HostedInterfaceAddresses);
  cl.AddBootNative(interfaces, "getHostedIndex", "(Ljava/lang/String;)I", [](Runtime& vm, Object*, Values args) {
#ifdef __EMSCRIPTEN__
    return Value::Int(0);
#else
    const auto name = EncodeUtf8(vm.NonNull(args[0].ref()).text);
    return Value::Int(if_nametoindex(name.c_str()));
#endif
  });
  cl.AddBootNative(interfaces, "getMTU", "()I", [](Runtime& vm, Object* self, Values) -> Value {
#ifdef __EMSCRIPTEN__
    SocketFailure(vm, ENOPROTOOPT);
#else
    const auto& name_field = vm.linker.FindField(*self->type, "name", "Ljava/lang/String;", false);
    const auto name = EncodeUtf8(vm.NonNull(self->fields[name_field.slot].ref()).text);
    ifreq request{};
    if (name.size() >= sizeof(request.ifr_name)) SocketFailure(vm, ENODEV);
    std::memcpy(request.ifr_name, name.c_str(), name.size() + 1);
    fd::PosixFd socket{::socket(AF_INET, SOCK_DGRAM, 0), true, true, false, {}};
    if (socket.fd < 0 || ioctl(socket.fd, SIOCGIFMTU, &request) < 0) SocketFailure(vm, errno);
    return Value::Int(request.ifr_mtu);
#endif
  });
  constexpr auto implementation = "Ljava/net/Inet6AddressImpl;";
  cl.AddBootNative(implementation, "lookupHostedAddresses", "(Ljava/lang/String;I)[Ljava/net/InetAddress;",
      [](Runtime& vm, Object*, Values args) { return LookupInetAddress(vm, args[0].ref(), false, args[1].i()); });
  cl.AddBootNative("Llibcore/net/InetAddressUtils;", "parseNumericAddressNoThrow",
      "(Ljava/lang/String;)Ljava/net/InetAddress;",
      [](Runtime& vm, Object*, Values args) { return LookupInetAddress(vm, args[0].ref(), true, 0); });
  cl.AddBootNative("Ljava/net/InetAddress;", "getHostedHostName", "()Ljava/lang/String;",
      [](Runtime& vm, Object*, Values) {
        std::array<char, 256> host{};
        if (gethostname(host.data(), host.size() - 1)) vm.Fail("Ljava/net/UnknownHostException;");
        return StringValue(vm, host.data());
      });
  cl.AddBootNative(implementation, "getHostByAddr0", "([B)Ljava/lang/String;",
      [](Runtime& vm, Object*, Values args) {
        const auto address = MakeSocketAddress(vm, args[0].ref(), 0, 0);
        std::array<char, NI_MAXHOST> host{};
        const auto status = getnameinfo(address.Address(), address.length, host.data(), host.size(),
                                        nullptr, 0, NI_NAMEREQD);
        if (status) vm.Fail("Ljava/net/UnknownHostException;", gai_strerror(status));
        return StringValue(vm, host.data());
      });
  cl.AddBootNative("Ljava/net/Inet6Address;", "formatHostedAddress", "([B)Ljava/lang/String;",
      [](Runtime& vm, Object*, Values args) {
        const auto socket = MakeSocketAddress(vm, args[0].ref(), 0, 0);
        const auto& address = reinterpret_cast<const sockaddr_in6&>(socket.storage).sin6_addr;
        std::array<char, INET6_ADDRSTRLEN> host{};
        if (!inet_ntop(AF_INET6, &address, host.data(), host.size())) vm.Fail("Ljava/lang/IllegalStateException;");
        return StringValue(vm, host.data());
      });
  for (const bool icmp : {false, true}) {
    cl.AddBootNative(implementation, icmp ? "icmpHostedAddress" : "probeHostedAddress",
        "(Ljava/net/InetAddress;Ljava/net/InetAddress;II)Z",
        [icmp](Runtime& vm, Object*, Values args) { return Value::Int(ProbeInetAddress(vm, args, icmp)); });
  }
}

template<typename Function>
Function HostIcuApi(Runtime& vm, const char* name) {
#if defined(__APPLE__)
  static void* const icu = dlopen("/usr/lib/libicucore.A.dylib", RTLD_LOCAL | RTLD_LAZY);
  if (icu) {
    if (auto* symbol = dlsym(icu, name)) return reinterpret_cast<Function>(symbol);
  }
#elif defined(__linux__) && !defined(__EMSCRIPTEN__)
  static void* const icu = dlopen("libicuuc.so", RTLD_LOCAL | RTLD_LAZY);
  if (icu) {
    if (auto* symbol = dlsym(icu, name)) return reinterpret_cast<Function>(symbol);
    // Linux ICU prefixes exported entry points with the library's major ABI suffix.
    static const auto suffix = [] {
      for (int version = 40; version <= 120; ++version) {
        const auto suffix = "_" + std::to_string(version);
        if (dlsym(icu, ("u_getVersion" + suffix).c_str())) return suffix;
      }
      return std::string{};
    }();
    if (!suffix.empty()) {
      if (auto* symbol = dlsym(icu, (name + suffix).c_str())) return reinterpret_cast<Function>(symbol);
    }
  }
#endif
  vm.Fail("Ljava/lang/UnsupportedOperationException;", std::string("Host ICU is unavailable for ") + name);
}

#ifdef __EMSCRIPTEN__
std::vector<int32_t> LineBoundaries(std::u16string_view text, const char* locale) {
  std::vector<int32_t> boundaries{0};
  if (text.empty()) return boundaries;
  const std::vector<utf16_t> units(text.begin(), text.end());
  std::vector<char> breaks(units.size());
  set_linebreaks_utf16(units.data(), units.size(), locale, breaks.data());
  for (size_t i = 0; i + 1 < breaks.size(); ++i) {
    if (breaks[i] == LINEBREAK_ALLOWBREAK || breaks[i] == LINEBREAK_MUSTBREAK) {
      boundaries.push_back(static_cast<int32_t>(i + 1));
    }
  }
  boundaries.push_back(static_cast<int32_t>(units.size()));
  return boundaries;
}

EM_JS_DEPS(wa_break_iterator, "$UTF8ToString");
EM_JS(int, SegmentBoundaries, (const char16_t* input, int length, const char* locale, int type, int32_t* boundaries), {
  if (typeof Intl.Segmenter !== 'function') return -1;
  const granularity = ['grapheme', 'word', null, 'sentence'][type];
  const start = input >>> 1;
  let text = "";
  for (let offset = 0; offset < length; offset += 4096) {
    text += String.fromCharCode(...HEAPU16.subarray(start + offset,
        start + Math.min(length, offset + 4096)));
  }
  // Android resource locales can represent a region as "-rXX".
  const languageTag = UTF8ToString(locale).replace(/-r(?=(?:[a-z]{2}|[0-9]{3})(?:-|$))/i, '-');
  let segmenter;
  try {
    segmenter = new Intl.Segmenter(languageTag, { granularity });
  } catch (error) {
    if (!(error instanceof RangeError)) throw error;
    segmenter = new Intl.Segmenter(undefined, { granularity });
  }
  let count = 0;
  const output = boundaries >>> 2;
  for (const segment of segmenter.segment(text)) HEAP32[output + count++] = segment.index;
  HEAP32[output + count++] = length;
  return count;
});
#endif

void InstallBreakIterator(ClassLinker& cl) {
  cl.AddBootNative("Ljava/text/BreakIterator$PlatformBreakIterator;", "getBoundaries",
      "(Ljava/lang/String;Ljava/lang/String;I)[I", [](Runtime& vm, Object*, Values args) {
        const auto& text = vm.NonNull(args[0].ref()).text;
        const auto locale = EncodeUtf8(vm.NonNull(args[1].ref()).text);
        // The Java factories pass the ICU UBreakIteratorType values.
        const auto type = args[2].i();
        std::vector<int32_t> boundaries;
#ifdef __EMSCRIPTEN__
        constexpr int32_t line = 2;
        // Intl.Segmenter has no line granularity. Use UAX #14 for UTF-16 line offsets.
        if (type == line) {
          boundaries = LineBoundaries(text, locale.c_str());
        } else {
          boundaries.resize(text.size() + 1);
          const auto count = SegmentBoundaries(text.data(), text.size(), locale.c_str(), type, boundaries.data());
          if (count < 0) vm.Fail("Ljava/lang/UnsupportedOperationException;", "Intl.Segmenter is unavailable");
          boundaries.resize(count);
        }
#else
        using Open = void* (*)(int, const char*, const char16_t*, int32_t, int32_t*);
        using Close = void (*)(void*);
        using Next = int32_t (*)(void*);
        const auto open = HostIcuApi<Open>(vm, "ubrk_open");
        const auto close = HostIcuApi<Close>(vm, "ubrk_close");
        const auto next = HostIcuApi<Next>(vm, "ubrk_next");
        int32_t status = 0;
        const std::unique_ptr<void, Close> iterator(
            open(type, locale.c_str(), text.data(), text.size(), &status), close);
        if (status > 0 || !iterator) vm.Fail("Ljava/lang/IllegalArgumentException;", "ICU could not segment text");
        boundaries.push_back(0);
        for (auto offset = next(iterator.get()); offset >= 0; offset = next(iterator.get())) {
          boundaries.push_back(offset);
        }
#endif
        auto* result = vm.NewArray(vm.linker.Resolve("[I"), boundaries.size());
        if (!boundaries.empty()) std::ranges::copy(boundaries, result->IntArrayData());
        return Value::Ref(result);
      });
}

bool IsValidAsciiDomain(std::u16string_view domain, bool std3) {
  if (domain.size() > 255) return false;
  while (!domain.empty()) {
    const auto separator = domain.find(u'.');
    const auto label = domain.substr(0, separator);
    if (label.empty() || label.size() > 63) return false;
    if (std3 && (label.front() == u'-' || label.back() == u'-' ||
                 label.find_first_not_of(u"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-")
                     != std::u16string_view::npos)) {
      return false;
    }
    if (separator == std::u16string_view::npos) break;
    domain.remove_prefix(separator + 1);
  }
  return true;
}

void InstallIdn(ClassLinker& cl) {
  auto& type = cl.Define("Ljava/net/IDN;", kObject, art::kAccFinal);
  cl.AddField(type, "ALLOW_UNASSIGNED", "I", true, Value::Int(1)).flags |= art::kAccFinal;
  constexpr int32_t std3_rules = 2;
  cl.AddField(type, "USE_STD3_ASCII_RULES", "I", true, Value::Int(std3_rules)).flags |= art::kAccFinal;
  for (bool ascii : {true, false}) {
    const Builtin convert = [ascii](Runtime& vm, Object*, Values args) {
      const auto& input = vm.NonNull(args[0].ref()).text;
      if (ascii && input == u".") return args[0];
      const int32_t flags = args.size() == 2 ? args[1].i() : 0;
      // IDNA2003 leaves ASCII labels unchanged after length and optional STD3 checks.
      if (ascii && std::ranges::all_of(input, [](char16_t ch) { return ch <= 0x7f; })) {
        if (!IsValidAsciiDomain(input, (flags & std3_rules) != 0)) {
          vm.Fail("Ljava/lang/IllegalArgumentException;", "Invalid international domain name");
        }
        return args[0];
      }
      if (input.size() > INT32_MAX) vm.Fail("Ljava/lang/OutOfMemoryError;");
      using Convert = int32_t (*)(const char16_t*, int32_t, char16_t*, int32_t, int32_t, void*, int*);
      const auto operation = HostIcuApi<Convert>(vm, ascii ? "uidna_IDNToASCII" : "uidna_IDNToUnicode");
      std::array<char16_t, 256> buffer;
      int error = 0;
      int32_t length = operation(input.data(), input.size(), buffer.data(), buffer.size(), flags, nullptr, &error);
      std::u16string result;
      if (length > static_cast<int32_t>(buffer.size())) {
        result.resize(length);
        error = 0;
        length = operation(input.data(), input.size(), result.data(), result.size(), flags, nullptr, &error);
      } else if (error <= 0 && length >= 0) {
        result.assign(buffer.data(), length);
      }
      if (error > 0 || length < 0 || static_cast<size_t>(length) > result.size()) {
        if (!ascii) return args[0];
        vm.Fail("Ljava/lang/IllegalArgumentException;", "Invalid international domain name");
      }
      result.resize(length);
      if (!ascii) {
        for (char16_t& ch : result) {
          if (ch == u'\u3002' || ch == u'\uff0e' || ch == u'\uff61') ch = u'.';
        }
      }
      return StringValue(vm, std::move(result));
    };
    const auto name = ascii ? "toASCII" : "toUnicode";
    cl.AddMethod(type, name, "(Ljava/lang/String;)Ljava/lang/String;", art::kAccStatic, convert);
    cl.AddMethod(type, name, "(Ljava/lang/String;I)Ljava/lang/String;", art::kAccStatic, convert);
  }
}

void InstallCurrency(ClassLinker& cl) {
  constexpr auto type = "Ljava/util/Currency;";
  cl.AddBootNative(type, "isHostedCurrencyCode", "(Ljava/lang/String;)Z",
      [](Runtime& vm, Object*, Values args) {
        const auto& code = vm.NonNull(args[0].ref()).text;
        if (code.size() != 3 || !std::ranges::all_of(code, [](char16_t c) { return c >= u'A' && c <= u'Z'; }))
          return Value::Int(false);
        const auto available = HostIcuApi<int8_t(*)(const char16_t*, double, double, int*)>(
            vm, "ucurr_isAvailable");
        int error = 0;
        constexpr auto maximum = std::numeric_limits<double>::max();
        return Value::Int(available(code.c_str(), -maximum, maximum, &error) && error <= 0);
      });
  cl.AddBootNative(type, "hostedCurrencyForCountry", "(Ljava/lang/String;)Ljava/lang/String;",
      [](Runtime& vm, Object*, Values args) {
        const auto country = EncodeUtf8(vm.NonNull(args[0].ref()).text);
        const auto countries = HostIcuApi<const char* const*(*)()>(vm, "uloc_getISOCountries")();
        const char* const* entry = countries;
        while (*entry && *entry != country) ++entry;
        if (!*entry) vm.Fail("Ljava/lang/IllegalArgumentException;", "Unsupported ISO 3166 country: " + country);
        const auto currency = HostIcuApi<int(*)(const char*, char16_t*, int, int*)>(vm, "ucurr_forLocale");
        std::array<char16_t, 4> code{};
        int error = 0;
        const auto length = currency(("_" + country).c_str(), code.data(), code.size(), &error);
        if (error > 0 || length != 3) return Value{};
        return Value::Ref(vm.NewString(std::u16string(code.data(), length)));
      });
  cl.AddBootNative(type, "hostedCurrencyCodes", "()[Ljava/lang/String;",
      [](Runtime& vm, Object*, Values) {
        const auto open = HostIcuApi<void*(*)(uint32_t, int*)>(vm, "ucurr_openISOCurrencies");
        const auto close = HostIcuApi<void(*)(void*)>(vm, "uenum_close");
        const auto next = HostIcuApi<const char*(*)(void*, int*, int*)>(vm, "uenum_next");
        int error = 0;
        const std::unique_ptr<void, decltype(close)> currencies(open(INT32_MAX, &error), close);
        if (!currencies || error > 0) vm.Fail("Ljava/lang/IllegalStateException;", "Cannot enumerate host currencies");
        std::vector<std::string> codes;
        int length = 0;
        while (const auto* code = next(currencies.get(), &length, &error)) codes.emplace_back(code, length);
        if (error > 0) vm.Fail("Ljava/lang/IllegalStateException;", "Cannot enumerate host currencies");
        RootScope roots(vm);
        auto* array = roots.Hold(vm.NewArray(vm.linker.Resolve("[Ljava/lang/String;"), codes.size()));
        for (size_t i = 0; i < codes.size(); ++i) vm.StoreArrayElement(*array, i, StringValue(vm, codes[i]));
        return Value::Ref(array);
      });
  cl.AddBootNative(type, "hostedCurrencyName", "(Ljava/lang/String;Ljava/lang/String;Z)Ljava/lang/String;",
      [](Runtime& vm, Object*, Values args) {
        const auto& code = vm.NonNull(args[0].ref()).text;
        const auto language_tag = EncodeUtf8(vm.NonNull(args[1].ref()).text);
        const auto locale_id = HostIcuApi<int(*)(const char*, char*, int, int*, int*)>(vm, "uloc_forLanguageTag");
        std::vector<char> locale(language_tag.size() + 32);
        int error = 0;
        const auto length = locale_id(language_tag.c_str(), locale.data(), locale.size(), nullptr, &error);
        if (length >= static_cast<int>(locale.size())) {
          locale.resize(static_cast<size_t>(length) + 1);
          error = 0;
          locale_id(language_tag.c_str(), locale.data(), locale.size(), nullptr, &error);
        }
        if (error > 0) return args[0];
        const auto name = HostIcuApi<const char16_t*(*)(const char16_t*, const char*, int, int8_t*, int*, int*)>(
            vm, "ucurr_getName");
        int8_t is_choice = 0;
        int name_size = 0;
        const auto* value = name(code.c_str(), locale.data(), args[2].i() ? 0 : 1, &is_choice, &name_size, &error);
        if (!value || error > 0) return args[0];
        return Value::Ref(vm.NewString(std::u16string(value, name_size)));
      });
  cl.AddBootNative(type, "hostedCurrencyDigits", "(Ljava/lang/String;)I",
      [](Runtime& vm, Object*, Values args) {
        const auto digits = HostIcuApi<int(*)(const char16_t*, int*)>(vm, "ucurr_getDefaultFractionDigits");
        int error = 0;
        const auto result = digits(vm.NonNull(args[0].ref()).text.c_str(), &error);
        if (error > 0) vm.Fail("Ljava/lang/IllegalStateException;", "Cannot read currency fraction digits");
        return Value::Int(result);
      });
  cl.AddBootNative(type, "hostedCurrencyNumericCode", "(Ljava/lang/String;)I",
      [](Runtime& vm, Object*, Values args) {
        const auto code = HostIcuApi<int(*)(const char16_t*)>(vm, "ucurr_getNumericCode");
        return Value::Int(code(vm.NonNull(args[0].ref()).text.c_str()));
      });
}

void InstallSystem(Runtime& vm) {
  auto& cl = vm.linker;
  Class& sys = cl.Define("Ljava/lang/System;", kObject, art::kAccFinal);
  constexpr auto kPrintStream = "Ljava/io/PrintStream;";
  constexpr auto kProperties = "Ljava/util/Properties;";
  auto& out = cl.AddField(sys, "out", kPrintStream, true);
  auto& err = cl.AddField(sys, "err", kPrintStream, true);
  auto& properties = cl.AddField(sys, "props", kProperties, true);
  cl.AddMethod(sys, "<clinit>", "()V", art::kAccStatic,
      [&out, &err](Runtime& vm, Object*, Values) {
        constexpr auto kDescriptor = "Ljava/io/FileDescriptor;";
        if (!vm.linker.HasClass(kPrintStream) || !vm.linker.HasClass("Ljava/io/FileOutputStream;")) {
          return Value{};
        }
        auto& descriptor = vm.linker.Resolve(kDescriptor);
        vm.linker.Initialize(descriptor);
        auto& file = vm.linker.Resolve("Ljava/io/FileOutputStream;");
        auto& file_ctor = vm.linker.FindMethod(file, "<init>", "(Ljava/io/FileDescriptor;)V", false);
        auto& print = vm.linker.Resolve(kPrintStream);
        auto& print_ctor = vm.linker.FindMethod(print, "<init>", "(Ljava/io/OutputStream;Z)V", false);
        for (Field* field : {&out, &err}) {
          const auto fd = vm.linker.FindField(descriptor, field->name, kDescriptor, true).value;
          RootScope roots(vm);
          auto* stream = roots.Hold(vm.NewObject(file, file_ctor, {&fd, 1}));
          const Value args[] = {Value::Ref(stream), Value::Int(1)};
          field->value = Value::Ref(vm.NewObject(print, print_ctor, args));
        }
        return Value{};
      });
  const Builtin load_path = [](Runtime& vm, Object*, Values args) { return LoadNativePath(vm, args[0].ref()); };
  const Builtin load_name = [](Runtime& vm, Object*, Values args) { return LoadNativeName(vm, nullptr, args[0].ref()); };
  cl.AddMethod(sys, "load", "(Ljava/lang/String;)V", art::kAccStatic, load_path);
  cl.AddMethod(sys, "loadLibrary", "(Ljava/lang/String;)V", art::kAccStatic, load_name);
  cl.AddMethod(sys, "mapLibraryName", "(Ljava/lang/String;)Ljava/lang/String;", art::kAccStatic,
      [](Runtime& vm, Object*, Values args) {
        return Value::Ref(vm.NewString(u"lib" + vm.NonNull(args[0].ref()).text + u".so"));
      });
  cl.AddMethod(sys, "setOut", "(Ljava/io/PrintStream;)V", art::kAccStatic,
      [&out](Runtime&, Object*, Values a) { out.value = a[0]; return Value{}; });
  cl.AddMethod(sys, "setErr", "(Ljava/io/PrintStream;)V", art::kAccStatic,
      [&err](Runtime&, Object*, Values a) { err.value = a[0]; return Value{}; });
  cl.AddMethod(sys, "arraycopy", "(Ljava/lang/Object;ILjava/lang/Object;II)V", art::kAccStatic, ArrayCopy);
  cl.AddMethod(sys, "identityHashCode", "(Ljava/lang/Object;)I", art::kAccStatic,
      [](Runtime&, Object*, Values a) { return Value::Int(a[0].ref() ? IdentityHash(a[0].ref()) : 0); });
  // Android libcore's System does not install Java security managers.
  cl.AddMethod(sys, "getSecurityManager", "()Ljava/lang/SecurityManager;", art::kAccStatic,
      [](Runtime&, Object*, Values) { return Value{}; });
  cl.AddMethod(sys, "currentTimeMillis", "()J", art::kAccStatic, [](Runtime&, Object*, Values) {
    return Value::Long(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count());
  });
  cl.AddMethod(sys, "nanoTime", "()J", art::kAccStatic, [](Runtime&, Object*, Values) {
    return Value::Long(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
  });
  cl.AddMethod(sys, "gc", "()V", art::kAccStatic, [](Runtime& vm, Object*, Values) {
    if (!vm.gc_paused) vm.heap.Collect(vm);
    return Value{};
  });
  static constexpr std::pair<std::string_view, std::string_view> defaults[]{
    {"java.vm.version", "2.1.0"}, {"java.version", "0"},
    {"line.separator", "\n"}, {"file.separator", "/"}, {"path.separator", ":"},
  };
  const auto default_property = [](std::string_view key) -> std::optional<std::string_view> {
    for (const auto& [name, value] : defaults) {
      if (name == key) return value;
    }
    return std::nullopt;
  };
  cl.AddMethod(sys, "getProperties", "()Ljava/util/Properties;", art::kAccStatic,
      [&properties](Runtime& vm, Object*, Values) {
        if (properties.value.ref()) return properties.value;
        auto& type = vm.linker.Resolve(kProperties);
        auto& ctor = vm.linker.FindMethod(type, "<init>", "()V", false);
        RootScope roots(vm);
        auto* table = roots.Hold(vm.NewObject(type, ctor, {}));
        const auto set = [&](std::string_view key, std::string_view value) {
          RootScope pair(vm);
          const Value args[]{pair.Hold(StringValue(vm, key)), pair.Hold(StringValue(vm, value))};
          CallVirtual(vm, table, "setProperty", "(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/Object;", args);
        };
        for (const auto& [name, value] : defaults) set(name, value);
        set("java.io.tmpdir", "/tmp");
        const auto configured = vm.system_properties;
        for (const auto& [name, value] : configured) set(name, value);
        return properties.value = Value::Ref(table);
      });
  const auto property_key = [](Runtime& vm, Value key) {
    const auto name = EncodeUtf8(vm.NonNull(key.ref()).text, false);
    if (name.empty()) vm.Fail("Ljava/lang/IllegalArgumentException;", "Empty property name");
    return name;
  };
  const Builtin property = [&properties, default_property, property_key](Runtime& vm, Object*, Values a) {
    const auto key = property_key(vm, a[0]);
    if (properties.value.ref()) {
      const Value result = CallVirtual(vm, properties.value.ref(), "getProperty",
          "(Ljava/lang/String;)Ljava/lang/String;", a.first(1));
      return result.ref() || a.size() == 1 ? result : a[1];
    }
    const auto entry = vm.system_properties.find(key);
    if (entry != vm.system_properties.end()) return StringValue(vm, entry->second);
    if (const auto value = default_property(key)) return StringValue(vm, *value);
    if (key == "java.io.tmpdir") return StringValue(vm, "/tmp");
    return a.size() == 2 ? a[1] : Value{};
  };
  cl.AddMethod(sys, "getProperty", "(Ljava/lang/String;)Ljava/lang/String;", art::kAccStatic, property);
  cl.AddMethod(sys, "getProperty", "(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;",
               art::kAccStatic, property);
  cl.AddMethod(sys, "setProperty", "(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;", art::kAccStatic,
      [&properties, default_property, property_key](Runtime& vm, Object*, Values a) {
        const auto key = property_key(vm, a[0]);
        auto value = EncodeUtf8(vm.NonNull(a[1].ref()).text, false);
        if (default_property(key)) return Value{};
        auto [entry, inserted] = vm.system_properties.try_emplace(key, std::move(value));
        if (!inserted) std::swap(entry->second, value);
        if (properties.value.ref()) {
          return CallVirtual(vm, properties.value.ref(), "setProperty",
              "(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/Object;", a);
        }
        return inserted ? Value{} : StringValue(vm, value);
      });
  cl.AddMethod(sys, "getenv", "(Ljava/lang/String;)Ljava/lang/String;", art::kAccStatic,
      [](Runtime& vm, Object*, Values a) {
        const auto key = EncodeUtf8(vm.NonNull(a[0].ref()).text, false);
        const auto value = vm.GetEnvironment(key);
        return value ? StringValue(vm, *value) : Value{};
      });
  cl.AddMethod(sys, "lineSeparator", "()Ljava/lang/String;", art::kAccStatic,
      [](Runtime& vm, Object*, Values) {
        const auto entry = vm.system_properties.find("line.separator");
        return StringValue(vm, entry == vm.system_properties.end() ? "\n" : entry->second);
      });

  Class& runtime = cl.Define("Ljava/lang/Runtime;", kObject);
  auto& singleton = cl.AddField(runtime, "currentRuntime", runtime.descriptor, true);
  auto& shutting_down = cl.AddField(runtime, "shuttingDown", "Z", false);
  cl.AddMethod(sys, "exit", "(I)V", art::kAccStatic | art::kAccPublic,
      [&runtime, &singleton](Runtime& vm, Object*, Values args) {
    vm.linker.Initialize(runtime);
    return vm.Invoke(vm.linker.FindMethod(runtime, "exit", "(I)V", false), singleton.value.ref(), args);
  });
  cl.AddMethod(runtime, "exit", "(I)V", art::kAccPublic, [&runtime](Runtime& vm, Object* self, Values args) -> Value {
    vm.CheckProcessExit();
    std::string trace;
    if (vm.options.capture_exception_stack) {
      const auto* error = vm.uncaught_exception;
      if (!error && vm.active_worker) error = vm.active_worker->uncaught;
      if (error) {
        trace = "\nUncaught guest exception: " + Runtime::DescribeException(error);
        if (error->exception_stack) {
          for (const auto& [method, pc] : *error->exception_stack) {
            if (trace.size() >= 2048) break;
            trace += "\n" + method->QualifiedName() + " @ dex pc " + std::to_string(pc);
          }
        }
      }
      for (auto* frame = vm.active_trace; frame && trace.size() < 4096; frame = frame->caller) {
        trace += "\n" + frame->method->QualifiedName() + " @ dex pc " + std::to_string(*frame->dex_pc);
      }
    }
    vm.Invoke(vm.linker.FindMethod(runtime, "runShutdownHooks", "()V", false), self, {});
    vm.process_exit.emplace(args[0].i(), std::move(trace));
    throw *vm.process_exit;
  });
  cl.AddMethod(runtime, "<clinit>", "()V", art::kAccStatic, [&runtime, &singleton](Runtime& vm, Object*, Values) {
    singleton.value = Value::Ref(vm.heap.Allocate(vm, runtime));
    return Value{};
  });
  cl.AddMethod(runtime, "getRuntime", "()Ljava/lang/Runtime;", art::kAccStatic,
      [&singleton](Runtime&, Object*, Values) { return singleton.value; });
  cl.AddMethod(runtime, "exec", "(Ljava/lang/String;)Ljava/lang/Process;", 0,
      [](Runtime& vm, Object*, Values args) {
        auto& process = vm.linker.Resolve("Ljava/lang/EmbeddedProcess;");
        auto& start = vm.linker.FindMethod(process, "start", "(Ljava/lang/String;)Ljava/lang/Process;", true);
        return vm.Invoke(start, nullptr, args);
      });
  cl.AddBootNative("Ljava/lang/EmbeddedProcess;", "getProperty", "(Ljava/lang/String;)Ljava/lang/String;",
      [](Runtime& vm, Object*, Values args) {
        const auto key = EncodeUtf8(vm.NonNull(args[0].ref()).text, false);
        const auto found = vm.system_properties.find(key);
        return StringValue(vm, found == vm.system_properties.end() ? "" : found->second);
      });
  cl.AddMethod(runtime, "load", "(Ljava/lang/String;)V", 0, load_path);
  cl.AddMethod(runtime, "load", "(Ljava/lang/String;Ljava/lang/ClassLoader;)V", 0, load_path);
  cl.AddMethod(runtime, "load0", "(Ljava/lang/Class;Ljava/lang/String;)V", 0,
      [](Runtime& vm, Object*, Values args) { return LoadNativePath(vm, args[1].ref()); });
  cl.AddMethod(runtime, "loadLibrary", "(Ljava/lang/String;)V", 0, load_name);
  cl.AddMethod(runtime, "loadLibrary", "(Ljava/lang/String;Ljava/lang/ClassLoader;)V", 0,
      [](Runtime& vm, Object*, Values args) { return LoadNativeName(vm, args[1].ref(), args[0].ref()); });
  cl.AddMethod(runtime, "loadLibrary0", "(Ljava/lang/Class;Ljava/lang/String;)V", 0,
      [](Runtime& vm, Object*, Values args) { return LoadNativeForClass(vm, args[0].ref(), args[1].ref()); });
  cl.AddMethod(runtime, "loadLibrary0", "(Ljava/lang/ClassLoader;Ljava/lang/String;)V", 0,
      [](Runtime& vm, Object*, Values args) { return LoadNativeName(vm, args[0].ref(), args[1].ref()); });
  cl.AddMethod(runtime, "loadLibrary0", "(Ljava/lang/ClassLoader;Ljava/lang/Class;Ljava/lang/String;)V", 0,
      [](Runtime& vm, Object*, Values args) { return LoadNativeName(vm, args[0].ref(), args[2].ref()); });
  const Builtin native_load = [](Runtime& vm, Object*, Values args) {
    const auto error = NativePathError(vm, args[0].ref());
    return error.empty() ? Value{} : StringValue(vm, error);
  };
  cl.AddMethod(runtime, "nativeLoad", "(Ljava/lang/String;Ljava/lang/ClassLoader;Ljava/lang/Class;)Ljava/lang/String;",
      art::kAccStatic | art::kAccNative, native_load);
  cl.AddMethod(runtime, "nativeLoad", "(Ljava/lang/String;Ljava/lang/ClassLoader;)Ljava/lang/String;",
      art::kAccStatic, native_load);
  cl.AddBootNative("Ljava/nio/ByteBuffer;", "allocateDirect", "(I)Ljava/nio/ByteBuffer;",
      [](Runtime& vm, Object*, Values args) {
        try {
          return Value::Ref(vm.NewDirectBuffer(args[0].i()));
        } catch (const std::bad_alloc&) {
          vm.Fail("Ljava/lang/OutOfMemoryError;", "Direct buffer");
        }
      });
  cl.AddMethod(runtime, "availableProcessors", "()I", 0,
      [](Runtime& vm, Object*, Values) { return Value::Int(vm.ProcessorCount()); });
  cl.AddMethod(runtime, "totalMemory", "()J", 0, [](Runtime& vm, Object*, Values) {
    return Value::Long(vm.heap.ObjectCapacity() * sizeof(Object));
  });
  cl.AddMethod(runtime, "freeMemory", "()J", 0, [](Runtime& vm, Object*, Values) {
    return Value::Long((vm.heap.ObjectCapacity() - vm.heap.Stats().live) * sizeof(Object));
  });
  cl.AddMethod(runtime, "maxMemory", "()J", 0, [](Runtime&, Object*, Values) {
#ifdef __EMSCRIPTEN__
    return Value::Long(emscripten_get_heap_max());
#else
    return Value::Long(INT64_MAX);
#endif
  });
  const auto native_heap = [](const Runtime& vm) {
    return vm.guest_native ? vm.guest_native->HeapStats() : GuestNativeHeapStats{};
  };
  cl.AddBootNative("Landroid/os/Debug;", "getNativeHeapSize", "()J",
      [native_heap](Runtime& vm, Object*, Values) { return Value::Long(native_heap(vm).reserved); });
  cl.AddBootNative("Landroid/os/Debug;", "threadCpuTimeNanos", "()J", [](Runtime&, Object*, Values) {
    timespec time{};
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &time) != 0) return Value::Long(-1);
    return Value::Long(std::chrono::nanoseconds(std::chrono::seconds(time.tv_sec)).count() + time.tv_nsec);
  });
  cl.AddBootNative("Landroid/os/Debug;", "getNativeHeapAllocatedSize", "()J",
      [native_heap](Runtime& vm, Object*, Values) { return Value::Long(native_heap(vm).allocated); });
  cl.AddBootNative("Landroid/os/Debug;", "getNativeHeapFreeSize", "()J",
      [native_heap](Runtime& vm, Object*, Values) {
        const auto stats = native_heap(vm);
        return Value::Long(stats.reserved - stats.allocated);
      });
  cl.AddBootNative("Landroid/os/Debug;", "getRuntimeStat", "(Ljava/lang/String;)Ljava/lang/String;",
      [](Runtime& vm, Object*, Values args) {
        if (!args[0].ref()) return Value::Ref(nullptr);
        const auto name = EncodeUtf8(args[0].ref()->text, false);
        const auto stats = vm.heap.Stats();
        const auto gc_ms = static_cast<uint64_t>(stats.pause_p95_ms * static_cast<double>(stats.collections));
        if (name == "art.gc.gc-count" || name == "art.gc.blocking-gc-count") {
          return StringValue(vm, std::to_string(stats.collections));
        }
        if (name == "art.gc.gc-time" || name == "art.gc.blocking-gc-time") {
          return StringValue(vm, std::to_string(gc_ms));
        }
        if (name == "art.gc.bytes-allocated") {
          return StringValue(vm, std::to_string((stats.live + stats.reclaimed) * sizeof(Object)));
        }
        if (name == "art.gc.bytes-freed") {
          return StringValue(vm, std::to_string(stats.reclaimed * sizeof(Object)));
        }
        if (name == "art.gc.gc-count-rate-histogram" || name == "art.gc.blocking-gc-count-rate-histogram") {
          return StringValue(vm, "");
        }
        if (name == "art.gc.total-time-waiting-for-gc" || name == "art.gc.pre-oome-gc-count") {
          return StringValue(vm, "0");
        }
        return Value::Ref(nullptr);
      });
  const Builtin check_shutdown_hook = [&shutting_down](Runtime& vm, Object* self, Values a) {
    vm.NonNull(a[0].ref());
    if (self->fields[shutting_down.slot].i()) vm.Fail("Ljava/lang/IllegalStateException;", "VM already shutting down");
    return a[0];
  };
  cl.AddMethod(runtime, "addShutdownHook", "(Ljava/lang/Thread;)V", 0,
      [check_shutdown_hook](Runtime& vm, Object* self, Values a) {
        const auto hook = check_shutdown_hook(vm, self, a);
        auto& thread = vm.linker.Resolve("Ljava/lang/Thread;");
        const auto& started = vm.linker.FindField(thread, "started", "Z", false);
        if (hook.ref()->fields[started.slot].i() ||
            std::ranges::find(self->native_values, hook.ref(), &Value::ref) != self->native_values.end()) {
          vm.Fail("Ljava/lang/IllegalArgumentException;", "Hook is already registered or has started");
        }
        self->AppendNativeValue(hook);
        return Value{};
      });
  cl.AddMethod(runtime, "removeShutdownHook", "(Ljava/lang/Thread;)Z", 0,
      [check_shutdown_hook](Runtime& vm, Object* self, Values a) {
        const auto hook = check_shutdown_hook(vm, self, a);
        const auto index = std::ranges::find(self->native_values, hook.ref(), &Value::ref);
        if (index == self->native_values.end()) return Value::Int(0);
        self->native_values.erase(index);
        return Value::Int(1);
      });
  cl.AddMethod(runtime, "runShutdownHooks", "()V", art::kAccPrivate,
      [&shutting_down](Runtime& vm, Object* self, Values) {
        if (std::exchange(self->fields[shutting_down.slot], Value::Int(1)).i() ||
            self->native_values.empty()) return Value{};
        auto& thread = vm.linker.Resolve("Ljava/lang/Thread;");
        auto& current = vm.linker.FindField(thread, "currentThread", thread.descriptor, true);
        const auto& started = vm.linker.FindField(thread, "started", "Z", false);
        RootScope roots(vm, {}, current.value.ref());
        roots.Hold(vm.exception);
        auto* pending_exception = vm.exception;
        for (const auto hook : self->native_values) {
          if (std::exchange(hook.ref()->fields[started.slot], Value::Int(1)).i()) continue;
          const auto previous = std::exchange(current.value, hook);
          struct RestoreThread {
            Value& current;
            Value previous;
            ~RestoreThread() { current = previous; }
          } restore{current.value, previous};
          try {
            CallVirtual(vm, hook.ref(), "run", "()V");
          } catch (const ManagedException&) {
            std::fprintf(stderr, "Exception in guest shutdown hook: %s\n", vm.ExceptionSummary().c_str());
            vm.exception = pending_exception;
          }
        }
        self->native_values.clear();
        return Value{};
      });
  cl.AddMethod(runtime, "gc", "()V", 0, [](Runtime& vm, Object*, Values) {
    if (!vm.gc_paused) vm.heap.Collect(vm);
    return Value{};
  });
  const Builtin run_finalization = [](Runtime& vm, Object*, Values) {
    auto& vm_runtime = vm.linker.Resolve("Ldalvik/system/VMRuntime;");
    auto& method = vm.linker.FindMethod(vm_runtime, "runFinalization", "(J)V", true);
    return vm.Invoke(method, nullptr, std::array{Value::Long(0)});
  };
  cl.AddMethod(runtime, "runFinalization", "()V", art::kAccPublic, run_finalization);
  cl.AddMethod(sys, "runFinalization", "()V", art::kAccPublic | art::kAccStatic, run_finalization);
  InstallMath(cl, "Ljava/lang/Math;");
  InstallMath(cl, "Ljava/lang/StrictMath;");

  Class& charset = cl.Define("Ljava/nio/charset/Charset;", kObject, art::kAccAbstract);
  Class& standard = cl.Define("Ljava/nio/charset/StandardCharsets;", kObject, art::kAccFinal);
  static constexpr std::array fields{"UTF_8", "US_ASCII", "ISO_8859_1", "UTF_16", "UTF_16LE", "UTF_16BE",
                                     "utf32", "utf32Le", "utf32Be"};
  static constexpr std::array names{u"UTF-8", u"US-ASCII", u"ISO-8859-1", u"UTF-16", u"UTF-16LE", u"UTF-16BE",
                                    u"UTF-32", u"UTF-32LE", u"UTF-32BE"};
  for (size_t i = 0; i < fields.size(); ++i) {
    auto& field = cl.AddField(standard, fields[i], charset.descriptor, true);
    if (i >= static_cast<size_t>(Encoding::Utf32)) field.flags |= art::kAccPrivate;
  }
  cl.AddMethod(standard, "<clinit>", "()V", art::kAccStatic,
      [&charset, &standard](Runtime& vm, Object*, Values) {
        vm.linker.Resolve(charset.descriptor);
        for (size_t i = 0; i < fields.size(); ++i) {
          auto* encoding = vm.heap.Allocate(vm, charset);
          encoding->SetText(names[i]);
          standard.field_order[i]->value = Value::Ref(encoding);
        }
        return Value{};
      });
  const Builtin charset_name = [](Runtime& vm, Object* self, Values) { return StringValue(vm, self->text); };
  cl.AddMethod(charset, "name", "()Ljava/lang/String;", 0, charset_name);
  cl.AddMethod(charset, "toString", "()Ljava/lang/String;", 0, charset_name);
  cl.AddMethod(charset, "defaultCharset", "()Ljava/nio/charset/Charset;", art::kAccStatic,
      [&standard](Runtime& vm, Object*, Values) {
        vm.linker.Initialize(vm.linker.Resolve(standard.descriptor));
        return standard.field_order.front()->value;
      });
  cl.AddMethod(charset, "forName", "(Ljava/lang/String;)Ljava/nio/charset/Charset;", art::kAccStatic,
      [&standard](Runtime& vm, Object*, Values a) {
        const auto& name = vm.NonNull(a[0].ref()).text;
        const auto encoding = FindEncoding(name);
        if (!encoding) vm.Fail("Ljava/nio/charset/UnsupportedCharsetException;", EncodeUtf8(name));
        vm.linker.Initialize(vm.linker.Resolve(standard.descriptor));
        return standard.field_order[static_cast<size_t>(*encoding)]->value;
      });
  cl.AddMethod(charset, "isSupported", "(Ljava/lang/String;)Z", art::kAccStatic,
      [](Runtime& vm, Object*, Values a) {
        return Value::Int(FindEncoding(vm.NonNull(a[0].ref()).text).has_value());
      });
  cl.AddMethod(charset, "newEncoder", "()Ljava/nio/charset/CharsetEncoder;", art::kAccPublic,
      [](Runtime& vm, Object* self, Values) {
        auto& type = vm.linker.Resolve("Ljava/nio/charset/EmbeddedCharsetEncoder;");
        auto& constructor = vm.linker.FindMethod(type, "<init>", "(Ljava/nio/charset/Charset;)V", false);
        return Value::Ref(vm.NewObject(type, constructor, std::array{Value::Ref(self)}));
      });

  Class& reflect_array = cl.Define("Ljava/lang/reflect/Array;", kObject, art::kAccFinal);
  cl.AddMethod(reflect_array, "getLength", "(Ljava/lang/Object;)I", art::kAccStatic,
      [](Runtime& vm, Object*, Values a) {
        const auto& array = vm.NonNull(a[0].ref());
        if (!array.type->component) vm.Fail("Ljava/lang/IllegalArgumentException;");
        return Value::Int(static_cast<int32_t>(vm.ArrayLength(array)));
      });
  const Builtin array_instance = [](Runtime& vm, Object*, Values a) {
    const Class& component = *vm.NonNull(a[0].ref()).represented_class;
    if (component.descriptor == "V") vm.Fail("Ljava/lang/IllegalArgumentException;");
    return Value::Ref(vm.NewArray(vm.linker.Resolve("[" + component.descriptor), a[1].i()));
  };
  cl.AddMethod(reflect_array, "newInstance", "(Ljava/lang/Class;I)Ljava/lang/Object;", art::kAccStatic, array_instance);
  cl.AddMethod(reflect_array, "newInstance", "(Ljava/lang/Class;[I)Ljava/lang/Object;", art::kAccStatic,
      [](Runtime& vm, Object*, Values a) {
        const auto& dimensions = vm.NonNull(a[1].ref());
        const Class& component = *vm.NonNull(a[0].ref()).represented_class;
        const auto count = dimensions.ArrayLength();
        if (count == 0 || count > 255 || component.descriptor == "V") vm.Fail("Ljava/lang/IllegalArgumentException;");
        std::vector<int32_t> sizes(count);
        vm.ReadPrimitiveArray(dimensions, 0, {reinterpret_cast<uint8_t*>(sizes.data()), sizes.size() * sizeof(int32_t)});
        for (const auto size : sizes) {
          if (size < 0) vm.Fail("Ljava/lang/NegativeArraySizeException;");
        }
        const auto make = [&](auto&& self, size_t depth) -> Object* {
          RootScope roots(vm);
          Class& type = vm.linker.Resolve(std::string(sizes.size() - depth, '[') + component.descriptor);
          auto* array = roots.Hold(vm.NewArray(type, sizes[depth]));
          if (depth + 1 < sizes.size()) {
            for (size_t i = 0; i < array->ArrayLength(); ++i) {
              array->SetReferenceElement(i, self(self, depth + 1));
            }
          }
          return array;
        };
        return Value::Ref(make(make, 0));
      });
}

Object* ParkDependency(Runtime& vm, const Object* blocker, const Field& executor, const Field& task) {
  for (auto* type = blocker ? blocker->type : nullptr; type; type = type->super) {
    if (type->descriptor == "Ljava/util/concurrent/locks/AbstractOwnableSynchronizer;") {
      const auto& field = vm.linker.FindField(*type, "exclusiveOwnerThread", "Ljava/lang/Thread;", false);
      return blocker->fields[field.slot].ref();
    }
    if (type->descriptor != "Ljava/util/concurrent/FutureTask;") continue;
    const auto& runner_field = vm.linker.FindField(*type, "runner", "Ljava/lang/Thread;", false);
    if (auto* runner = blocker->fields[runner_field.slot].ref()) return runner;
    const auto entry = type->fields.find(MemberKey("embeddedExecutor", "Ljava/lang/ref/WeakReference;"));
    if (entry == type->fields.end()) return nullptr;
    const auto* reference = blocker->fields[entry->second.slot].ref();
    const auto* pool = reference ? reference->weak_referent : nullptr;
    const auto now = std::chrono::steady_clock::now();
    const Runtime::Worker* candidate = nullptr;
    for (const auto& worker : vm.workers) {
      if (!worker.RunnableAt(now)) continue;
      if (worker.thread->fields[task.slot].ref() == blocker) return worker.thread;
      if (pool && worker.thread->fields[executor.slot].ref() == pool &&
          (!candidate || worker.wake_order > candidate->wake_order)) candidate = &worker;
    }
    return candidate ? candidate->thread : nullptr;
  }
  return nullptr;
}

bool ReadyToAcquireLock(Runtime& vm, Object* blocker, Object* thread) {
  for (auto* type = blocker ? blocker->type : nullptr; type; type = type->super) {
    if (type->descriptor != "Ljava/util/concurrent/locks/ReentrantLock$Sync;") continue;
    if (CallVirtual(vm, blocker, "getState", "()J").j() != 0) return false;
    const auto first = CallVirtual(vm, blocker, "getFirstQueuedThread", "()Ljava/lang/Thread;").ref();
    return !first || first == thread;
  }
  return false;
}

const Field& InstallThread(Runtime& vm) {
  auto& cl = vm.linker;
  constexpr auto kThread = "Ljava/lang/Thread;";
  constexpr auto kGroup = "Ljava/lang/ThreadGroup;";
  constexpr auto kHandler = "Ljava/lang/Thread$UncaughtExceptionHandler;";
  constexpr auto kString = "Ljava/lang/String;";
  auto& handler = cl.Define(kHandler, kObject, art::kAccInterface | art::kAccAbstract);
  cl.AddMethod(handler, "uncaughtException", "(Ljava/lang/Thread;Ljava/lang/Throwable;)V", art::kAccAbstract);
  const auto report_uncaught = [](Runtime& vm, Object* error) -> Value {
    vm.exception = &vm.NonNull(error);
    throw ManagedException{};
  };
  auto& process_handler = cl.Define("Ljava/lang/Thread$EmbeddedUncaughtExceptionHandler;", kObject,
                                    art::kAccFinal, {kHandler});
  cl.AddMethod(process_handler, "uncaughtException", "(Ljava/lang/Thread;Ljava/lang/Throwable;)V", art::kAccPublic,
      [report_uncaught](Runtime& vm, Object*, Values args) { return report_uncaught(vm, args[1].ref()); });
  auto& thread = cl.Define(kThread, kObject, 0);
  // Standalone DEX programs can use Thread without loading the framework DEX.
  static constexpr std::string_view thread_interfaces[]{"Ljava/lang/Runnable;"};
  thread.optional_boot_interfaces = thread_interfaces;
  auto& main = cl.AddField(thread, "mainThread", kThread, true);
  auto& current = cl.AddField(thread, "currentThread", kThread, true);
  vm.current_thread_field = &current;
  auto& next_id = cl.AddField(thread, "nextThreadId", "J", true, Value::Long(2));
  auto& name = cl.AddField(thread, "name", kString, false);
  auto& id = cl.AddField(thread, "tid", "J", false);
  auto& native_peer = cl.AddField(thread, "nativePeer", "J", false);
  native_peer.flags = art::kAccPrivate | art::kAccVolatile;
  auto& priority = cl.AddField(thread, "priority", "I", false);
  cl.AddField(thread, "niceness", "I", false);
  auto& daemon = cl.AddField(thread, "daemon", "Z", false);
  auto& interrupted = cl.AddField(thread, "interrupted", "Z", false);
  auto& io_blocker = cl.AddField(thread, "ioBlocker", "Ljava/lang/Runnable;", false);
  auto& park_permit = cl.AddField(thread, "parkPermit", "Z", false);
  auto& park_blocker = cl.AddField(thread, "parkBlocker", kObject, false);
  auto& executor = cl.AddField(thread, "executor", kObject, false);
  auto& executor_task = cl.AddField(thread, "executorTask", "Ljava/lang/Runnable;", false);
  auto& target = cl.AddField(thread, "target", "Ljava/lang/Runnable;", false);
  auto& started = cl.AddField(thread, "started", "Z", false);
  auto& exception_handler = cl.AddField(thread, "uncaughtExceptionHandler", kHandler, false);
  auto& default_handler = cl.AddField(thread, "defaultUncaughtExceptionHandler", kHandler, true);
  auto& loader = cl.AddField(thread, "contextClassLoader", "Ljava/lang/ClassLoader;", false);
  auto& thread_locals = cl.AddField(thread, "threadLocals", "Ljava/lang/ThreadLocal$ThreadLocalMap;", false);
  auto& group = cl.AddField(thread, "group", kGroup, false);
  cl.AddMethod(thread, "<clinit>", "()V", art::kAccStatic,
      [&thread, &main, &current, &name, &id, &native_peer, &priority, &started, &default_handler,
       &process_handler](Runtime& vm, Object*, Values) {
    auto* object = vm.heap.Allocate(vm, thread);
    current.value = main.value = Value::Ref(object);
    object->SetField(name.slot, StringValue(vm, "main"));
    object->fields[id.slot] = Value::Long(1);
    object->fields[native_peer.slot] = object->fields[id.slot];
    object->fields[priority.slot] = Value::Int(5);
    object->fields[started.slot] = Value::Int(1);
    const auto android = vm.system_properties.find("org.wasmandroid.foreground");
    if (android != vm.system_properties.end() && android->second == "true") {
      // Android installs a process handler before application startup. Crash
      // reporters can retain it when installing their own default handler.
      default_handler.value = Value::Ref(vm.heap.Allocate(vm, vm.linker.Resolve(process_handler.descriptor)));
    }
    return Value{};
  });
  const auto ctor = [&name, &id, &target, &next_id, &priority, &daemon, &current, &group, &loader](
      Runtime& vm, Object* self, Values a) {
    const auto thread_id = next_id.value.j();
    if (thread_id == INT64_MAX) vm.Fail("Ljava/lang/OutOfMemoryError;", "Thread IDs exhausted");
    next_id.value = Value::Long(thread_id + 1);
    self->fields[id.slot] = Value::Long(thread_id);
    auto* parent = current.value.ref();
    self->fields[priority.slot] = parent->fields[priority.slot];
    self->fields[daemon.slot] = parent->fields[daemon.slot];
    self->SetField(group.slot, parent->fields[group.slot]);
    self->SetField(loader.slot, parent->fields[loader.slot]);
    if (!a.empty()) self->SetField(target.slot, a[0]);
    self->SetField(name.slot, a.size() == 2 ? Value::Ref(&vm.NonNull(a[1].ref()))
                                           : StringValue(vm, "Thread-" + std::to_string(thread_id - 2)));
    return Value{};
  };
  for (const auto sig : {"()V", "(Ljava/lang/Runnable;)V", "(Ljava/lang/Runnable;Ljava/lang/String;)V"}) {
    cl.AddMethod(thread, "<init>", sig, 0, ctor);
  }
  cl.AddMethod(thread, "<init>", "(Ljava/lang/String;)V", 0,
      [ctor](Runtime& vm, Object* self, Values a) { return ctor(vm, self, std::array{Value{}, a[0]}); });
  const Builtin group_ctor = [ctor, &group](Runtime& vm, Object* self, Values a) {
    ctor(vm, self, a.subspan(1, 2));
    if (a[0].ref()) self->SetField(group.slot, a[0]);
    return Value{};
  };
  cl.AddMethod(thread, "<init>", "(Ljava/lang/ThreadGroup;Ljava/lang/Runnable;Ljava/lang/String;J)V", 0, group_ctor);
  cl.AddMethod(thread, "<init>", "(Ljava/lang/ThreadGroup;Ljava/lang/Runnable;Ljava/lang/String;JZ)V", 0, group_ctor);
  cl.AddMethod(thread, "currentThread", "()Ljava/lang/Thread;", art::kAccStatic,
      [&current](Runtime&, Object*, Values) { return current.value; });
  cl.AddMethod(thread, "holdsLock", "(Ljava/lang/Object;)Z", art::kAccStatic | art::kAccPublic,
      [](Runtime& vm, Object*, Values args) { return Value::Int(vm.HoldsMonitor(vm.NonNull(args[0].ref()))); });
  auto& context = cl.Define("Lorg/wasmandroid/ui/ThreadContext;", kObject, art::kAccFinal);
  cl.AddMethod(context, "setIoBlocker", "(Ljava/lang/Runnable;)V", art::kAccStatic,
      [&thread, &current, &io_blocker](Runtime& vm, Object*, Values a) {
        vm.linker.Initialize(thread);
        current.value.ref()->SetField(io_blocker.slot, a[0]);
        return Value{};
      });
  cl.AddMethod(context, "swap", "(Ljava/lang/Thread;)Ljava/lang/Thread;", art::kAccStatic,
      [&thread, &current](Runtime& vm, Object*, Values a) {
        vm.linker.Initialize(thread);
        vm.NonNull(a[0].ref());
        return std::exchange(current.value, a[0]);
      });
  auto& scheduler = cl.AddField(context, "scheduler", "Landroid/os/Handler;", true);
  cl.AddMethod(context, "uptimeMillis", "()J", art::kAccStatic, [](Runtime& vm, Object*, Values) {
    auto& clock = vm.linker.Resolve("Landroid/os/SystemClock;");
    return vm.Invoke(vm.linker.FindMethod(clock, "uptimeMillis", "()J", true), nullptr, {});
  });
  cl.AddMethod(context, "dispatchMainMessage", "(Ljava/lang/Object;J)Z", art::kAccStatic,
      [](Runtime& vm, Object*, Values args) {
        return vm.DispatchMainMessage(vm.NonNull(args[0].ref()), args[1]);
      });
  cl.AddMethod(context, "suspendMainLooper", "()V", art::kAccStatic,
      [](Runtime& vm, Object*, Values) { vm.SuspendMainLooper(); return Value{}; });
  cl.AddMethod(context, "canSuspendWorker", "()Z", art::kAccStatic, [](Runtime& vm, Object*, Values) {
    return Value::Int(vm.CanSuspendWorker() &&
        vm.CaptureSuspendedFrames(*vm.worker_dispatch, true, 1, /*budget_preemption=*/false,
                                  /*validate_only=*/true).has_value());
  });
  cl.AddMethod(context, "runReadyThreads", "()V", art::kAccStatic,
      [](Runtime& vm, Object*, Values) {
#ifdef __EMSCRIPTEN__
        // A queued worker may need the producer that is still on the stack.
        if (vm.options.browser_worker_scheduling && (vm.active_worker || vm.attached_native_callbacks))
          return Value{};
#endif
        if (!vm.foreground_message_deadline) vm.RunReadyThreads();
        return Value{};
      });
  cl.AddMethod(context, "yieldWorker", "()V", art::kAccStatic,
      [](Runtime& vm, Object*, Values) -> Value {
        if (!vm.TrySuspendWorker(0, false, nullptr))
          vm.Fail("Ljava/lang/IllegalStateException;", "Cannot suspend across a native or locked frame");
        return {};
      });
  cl.AddMethod(context, "postAtTime", "(Ljava/lang/Runnable;J)Z", art::kAccStatic,
      [&scheduler](Runtime& vm, Object*, Values args) {
        if (!scheduler.value.ref()) {
          auto& looper = vm.linker.Resolve("Landroid/os/Looper;");
          const auto main = vm.Invoke(vm.linker.FindMethod(looper, "getMainLooper", "()Landroid/os/Looper;", true),
                                      nullptr, {});
          if (!main.ref()) return Value::Int(0);
          auto& handler = vm.linker.Resolve(scheduler.type);
          auto& ctor = vm.linker.FindMethod(handler, "<init>", "(Landroid/os/Looper;)V", false);
          scheduler.value = Value::Ref(vm.NewObject(handler, ctor, {&main, 1}));
        }
        return CallVirtual(vm, scheduler.value.ref(), "postAtTime", "(Ljava/lang/Runnable;J)Z", args);
      });
  cl.AddMethod(context, "removeCallbacks", "(Ljava/lang/Runnable;)V", art::kAccStatic,
      [&scheduler](Runtime& vm, Object*, Values args) {
        if (scheduler.value.ref()) {
          CallVirtual(vm, scheduler.value.ref(), "removeCallbacks", "(Ljava/lang/Runnable;)V", args);
        }
        return Value{};
      });
  cl.AddMethod(context, "clearThreadLocals", "(Ljava/lang/Thread;)V", art::kAccStatic,
      [&thread_locals](Runtime& vm, Object*, Values args) {
        vm.NonNull(args[0].ref()).fields[thread_locals.slot] = {};
        return Value{};
      });
  cl.AddMethod(context, "setParkBlocker", "(Ljava/lang/Thread;Ljava/lang/Object;)V", art::kAccStatic,
      [&park_blocker](Runtime& vm, Object*, Values args) {
        vm.NonNull(args[0].ref()).SetField(park_blocker.slot, args[1]);
        return Value{};
      });
  cl.AddMethod(context, "getParkBlocker", "(Ljava/lang/Thread;)Ljava/lang/Object;", art::kAccStatic,
      [&park_blocker](Runtime& vm, Object*, Values args) {
        return vm.NonNull(args[0].ref()).fields[park_blocker.slot];
      });
  cl.AddMethod(context, "setExecutor", "(Ljava/lang/Thread;Ljava/lang/Object;Ljava/lang/Runnable;)V", art::kAccStatic,
      [&executor, &executor_task](Runtime& vm, Object*, Values args) {
        auto& worker = vm.NonNull(args[0].ref());
        worker.SetField(executor.slot, args[1]);
        worker.SetField(executor_task.slot, args[2]);
        return Value{};
      });
  cl.AddMethod(context, "unpark", "(Ljava/lang/Thread;)V", art::kAccStatic,
      [&park_permit](Runtime& vm, Object*, Values args) {
        if (auto* target = args[0].ref()) {
          auto& permit = target->fields[park_permit.slot];
          permit = Value::Int(!vm.WakeThread(target, false));
          // A synchronous park can run the worker that releases its lock.
          // Return to the caller at the handoff before running the next task.
          if (permit.i() && vm.worker_park_permit == &permit) {
            vm.TrySuspendWorker(0, false, nullptr);
          }
        }
        return Value{};
      });
  cl.AddMethod(context, "park", "(ZJ)V", art::kAccStatic,
      [&current, &park_blocker, &park_permit, &interrupted, &executor, &executor_task]
      (Runtime& vm, Object*, Values args) {
        vm.linker.Initialize(*current.owner);
        auto& active = *current.value.ref();
        if (std::exchange(active.fields[park_permit.slot], {}).i() || active.fields[interrupted.slot].i()) {
          return Value{};
        }
        const auto time = args[1].j();
        std::optional<int64_t> delay_ns;
        if (args[0].i()) {
          const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
              std::chrono::system_clock::now().time_since_epoch()).count();
          if (time <= now) return Value{};
          delay_ns = std::min<int64_t>(time - now, INT64_MAX / 1'000'000) * 1'000'000;
        } else if (time > 0) {
          delay_ns = time;
        } else if (time < 0) {
          return Value{};
        }
        auto* blocker = active.fields[park_blocker.slot].ref();
        const bool attached = vm.active_worker && vm.active_worker->native_wakeup;
        if (attached && ReadyToAcquireLock(vm, blocker, &active)) return Value{};
        if (vm.TrySuspendWorker(delay_ns, false, nullptr, nullptr, 1, true)) return Value{};
        // A synchronous wait can run a known dependency directly, even when
        // the Java stack crosses a class initializer or native call.
        if (!attached && ReadyToAcquireLock(vm, blocker, &active)) return Value{};
        auto* owner = ParkDependency(vm, blocker, executor, executor_task);
        // Keep a native or locked caller on the stack and let other guest
        // workers run, as when the foreground thread waits for a guest task.
        using Clock = std::chrono::steady_clock;
        const auto now = Clock::now();
        const auto max_delay = Clock::time_point::max() - now;
        const auto delay = delay_ns
            ? std::min(max_delay, std::chrono::duration_cast<Clock::duration>(
                                      std::chrono::nanoseconds(*delay_ns)))
            : max_delay;
        const auto deadline = now + delay;
#ifdef __EMSCRIPTEN__
        if (vm.options.browser_worker_scheduling && vm.TrySuspendMainDispatch(nullptr, deadline, true, 1, owner))
          return Value{};
#endif
        if (owner) {
          const auto dependency = std::ranges::find(vm.workers, owner, &Runtime::Worker::thread);
          if (dependency != vm.workers.end() && dependency->RunnableAt(now)) {
            vm.RunReadyThreads(&active.fields[park_permit.slot], &active.fields[interrupted.slot], nullptr,
                               std::min(deadline, now + Runtime::kManagedWaitSlice), owner);
            active.fields[park_permit.slot] = {};
            return Value{};
          }
        }
        // A native callback may supply the runnable this Java thread is waiting for.
        const auto network_signal = vm.ObserveBrowserNetwork();
        const auto native_wakeup = vm.RunReadyNativeThreads(NativeWorkerMode::ManagedWait);
        if (std::exchange(active.fields[park_permit.slot], {}).i() || active.fields[interrupted.slot].i()) {
          return Value{};
        }
        if (ReadyToAcquireLock(vm, blocker, &active)) return Value{};
        const auto wakeup = vm.NextThreadWakeup();
        if (!wakeup && !native_wakeup && !delay_ns) {
          vm.Fail("Ljava/lang/IllegalStateException;", "The cooperative guest cannot park indefinitely");
        }
        const auto until = std::min({wakeup.value_or(deadline), native_wakeup.value_or(deadline), deadline});
        vm.WaitUntil(until, network_signal);
#ifdef __EMSCRIPTEN__
        const auto managed_deadline = vm.options.browser_worker_scheduling
            ? std::min(deadline, Clock::now() + Runtime::kManagedWaitSlice) : Clock::time_point::max();
#else
        const auto managed_deadline = Clock::time_point::max();
#endif
        if (wakeup && *wakeup <= until && Clock::now() < managed_deadline) {
          vm.RunReadyThreads(&active.fields[park_permit.slot], &active.fields[interrupted.slot], nullptr,
                             managed_deadline, owner);
          active.fields[park_permit.slot] = {};
        }
        return Value{};
      });
  cl.AddMethod(thread, "getName", "()Ljava/lang/String;", 0,
      [&name](Runtime&, Object* self, Values) { return self->fields[name.slot]; });
  cl.AddMethod(thread, "setName", "(Ljava/lang/String;)V", 0, [&name](Runtime& vm, Object* self, Values a) {
    self->SetField(name.slot, Value::Ref(&vm.NonNull(a[0].ref())));
    return Value{};
  });
  cl.AddMethod(thread, "getId", "()J", 0, [&id](Runtime&, Object* self, Values) { return self->fields[id.slot]; });
  cl.AddMethod(thread, "setDaemon", "(Z)V", 0, [&daemon](Runtime&, Object* self, Values a) {
    self->fields[daemon.slot] = a[0];
    return Value{};
  });
  cl.AddMethod(thread, "isDaemon", "()Z", 0,
      [&daemon](Runtime&, Object* self, Values) { return self->fields[daemon.slot]; });
  cl.AddMethod(thread, "setPriority", "(I)V", 0, [&priority](Runtime& vm, Object* self, Values a) {
    if (a[0].i() < 1 || a[0].i() > 10) vm.Fail("Ljava/lang/IllegalArgumentException;", "Thread priority");
    self->fields[priority.slot] = a[0];
    return Value{};
  });
  cl.AddMethod(thread, "getPriority", "()I", 0,
      [&priority](Runtime&, Object* self, Values) { return self->fields[priority.slot]; });
  cl.AddMethod(thread, "isInterrupted", "()Z", 0,
      [&interrupted](Runtime&, Object* self, Values) { return self->fields[interrupted.slot]; });
  cl.AddMethod(thread, "interrupt", "()V", 0, [&main, &current, &interrupted, &io_blocker](Runtime& vm, Object* self, Values) {
    if (self == main.value.ref() || self == current.value.ref() || vm.HasThread(self)) {
      self->fields[interrupted.slot] = Value::Int(1);
      vm.WakeThread(self, true);
      if (auto* blocker = self->fields[io_blocker.slot].ref()) CallVirtual(vm, blocker, "run", "()V");
    }
    return Value{};
  });
  const auto clear_interrupt = [&current, &interrupted](Runtime&, Object*, Values) {
    return std::exchange(current.value.ref()->fields[interrupted.slot], Value{});
  };
  cl.AddMethod(thread, "interrupted", "()Z", art::kAccStatic, clear_interrupt);
  cl.AddMethod(thread, "yield", "()V", art::kAccStatic, [](Runtime&, Object*, Values) {
    std::this_thread::yield();
    return Value{};
  });
  cl.AddMethod(thread, "onSpinWait", "()V", art::kAccStatic, [](Runtime&, Object*, Values) {
    std::this_thread::yield();
    return Value{};
  });
  cl.AddMethod(thread, "sleep", "(J)V", art::kAccStatic,
      [clear_interrupt](Runtime& vm, Object*, Values a) {
        const auto millis = a[0].j();
        if (millis < 0) vm.Fail("Ljava/lang/IllegalArgumentException;", "Negative sleep time");
        if (clear_interrupt(vm, nullptr, {}).i()) vm.Fail("Ljava/lang/InterruptedException;");
        if (millis == 0) {
          std::this_thread::yield();
          return Value{};
        }
        const auto nanos = std::min<int64_t>(millis, INT64_MAX / 1'000'000) * 1'000'000;
        if (vm.TrySuspendWorker(nanos, true, nullptr)) return Value{};
        // Retain the caller's monitors and native frames while other workers run.
        using Clock = std::chrono::steady_clock;
        const auto start = Clock::now();
        const auto delay = std::chrono::duration_cast<Clock::duration>(std::chrono::nanoseconds(nanos));
        const auto deadline = start + std::min(delay, Clock::time_point::max() - start);
        while (Clock::now() < deadline) {
          const auto network_signal = vm.ObserveBrowserNetwork();
          const auto native = vm.RunReadyNativeThreads(NativeWorkerMode::ManagedWait);
          if (clear_interrupt(vm, nullptr, {}).i()) vm.Fail("Ljava/lang/InterruptedException;");
          const auto managed = vm.NextThreadWakeup();
          const auto until = std::min({deadline, native.value_or(deadline), managed.value_or(deadline)});
          vm.WaitUntil(until, network_signal);
          if (managed && *managed <= until && Clock::now() < deadline) vm.RunReadyThreads();
          if (clear_interrupt(vm, nullptr, {}).i()) vm.Fail("Ljava/lang/InterruptedException;");
        }
        return Value{};
      });
  cl.AddMethod(thread, "start", "()V", art::kAccPublic | art::kAccSynchronized,
      [&started, &id, &native_peer](Runtime& vm, Object* self, Values) {
        if (self->fields[started.slot].i()) vm.Fail("Ljava/lang/IllegalThreadStateException;");
        vm.StartThread(self);
        self->fields[started.slot] = Value::Int(1);
        // The cooperative thread ID is the opaque peer token for a live worker.
        self->fields[native_peer.slot] = self->fields[id.slot];
        return Value{};
      });
  cl.AddMethod(thread, "isAlive", "()Z", art::kAccPublic | art::kAccFinal,
      [&current, &native_peer](Runtime&, Object* self, Values) {
        return Value::Int(self == current.value.ref() || self->fields[native_peer.slot].j() != 0);
      });
  cl.AddMethod(thread, "getStackTrace", "()[Ljava/lang/StackTraceElement;", art::kAccPublic,
      [&main, &current](Runtime& vm, Object* self, Values) {
        std::vector<Object::TraceFrame> frames;
        if (self == current.value.ref() || self == main.value.ref()) {
          const auto* boundary = vm.worker_dispatch ? vm.worker_dispatch->boundary : nullptr;
          const bool active = self == current.value.ref();
          const auto* end = active ? boundary : nullptr;
          for (auto* frame = active ? vm.active_trace : boundary; frame && frame != end; frame = frame->caller) {
            frames.push_back({frame->method, *frame->dex_pc});
          }
        } else if (const auto worker = std::ranges::find(vm.workers, self, &Runtime::Worker::thread);
                   worker != vm.workers.end()) {
          for (auto frame = worker->frames.rbegin(); frame != worker->frames.rend(); ++frame) {
            frames.push_back({frame->method, frame->dex_pc});
          }
        }
        return StackTraceArray(vm, frames);
      });
  cl.AddMethod(thread, "run", "()V", 0, [&target](Runtime& vm, Object* self, Values) {
    auto* runnable = self->fields[target.slot].ref();
    if (!runnable) return Value{};
    auto& type = *runnable->type;
    auto& run = vm.linker.VirtualMethod(type, vm.linker.FindMethod(type, "run", "()V", false));
    // A DEX runnable can resume directly under the caller of this forwarding method.
    const bool forwards_to_dex = run.code && !run.compiled;
    struct RestoreDepth {
      size_t& depth;
      bool forwarded;
      ~RestoreDepth() { depth += forwarded; }
    } restore{vm.call_depth, forwards_to_dex};
    vm.call_depth -= forwards_to_dex;
    vm.Invoke(run, runnable, {});
    return Value{};
  });
  cl.AddMethod(thread, "getContextClassLoader", "()Ljava/lang/ClassLoader;", 0,
      [&loader](Runtime&, Object* self, Values) { return self->fields[loader.slot]; });
  cl.AddMethod(thread, "setContextClassLoader", "(Ljava/lang/ClassLoader;)V", 0,
      [&loader](Runtime&, Object* self, Values a) {
        self->SetField(loader.slot, a[0]);
        return Value{};
      });
  const Builtin get_group = [&group](Runtime& vm, Object* self, Values) {
    if (const auto declared = self->fields[group.slot]; declared.ref()) return declared;
    if (!vm.linker.HasClass(kGroup)) return Value{};
    auto& type = vm.linker.Resolve(kGroup);
    vm.linker.Initialize(type);
    return vm.linker.FindField(type, "mainThreadGroup", kGroup, true).value;
  };
  cl.AddMethod(thread, "getThreadGroup", "()Ljava/lang/ThreadGroup;", 0, get_group);
  cl.AddBootNative(kGroup, "reportEmbeddedUncaughtException", "(Ljava/lang/Throwable;)V",
      [report_uncaught](Runtime& vm, Object*, Values args) { return report_uncaught(vm, args[0].ref()); });
  cl.AddBootNative(kGroup, "dispatchEmbeddedUncaughtException",
      "(Ljava/lang/Thread$UncaughtExceptionHandler;Ljava/lang/Thread;Ljava/lang/Throwable;)V",
      [](Runtime& vm, Object*, Values args) {
        struct Restore {
          Object*& slot;
          Object* previous;
          ~Restore() { slot = previous; }
        } restore{vm.uncaught_exception, std::exchange(vm.uncaught_exception, args[2].ref())};
        return CallVirtual(vm, args[0].ref(), "uncaughtException",
            "(Ljava/lang/Thread;Ljava/lang/Throwable;)V", args.subspan(1));
      });
  cl.AddMethod(thread, "getUncaughtExceptionHandler", "()Ljava/lang/Thread$UncaughtExceptionHandler;", 0,
      [&exception_handler, &default_handler, get_group](Runtime& vm, Object* self, Values) {
        const auto handler = self->fields[exception_handler.slot];
        if (handler.ref()) return handler;
        const auto fallback = get_group(vm, self, {});
        return fallback.ref() ? fallback : default_handler.value;
      });
  cl.AddMethod(thread, "setUncaughtExceptionHandler", "(Ljava/lang/Thread$UncaughtExceptionHandler;)V", 0,
      [&exception_handler](Runtime&, Object* self, Values a) {
        self->SetField(exception_handler.slot, a[0]);
        return Value{};
      });
  cl.AddMethod(thread, "getDefaultUncaughtExceptionHandler", "()Ljava/lang/Thread$UncaughtExceptionHandler;",
               art::kAccStatic, [&default_handler](Runtime&, Object*, Values) { return default_handler.value; });
  cl.AddMethod(thread, "setDefaultUncaughtExceptionHandler", "(Ljava/lang/Thread$UncaughtExceptionHandler;)V",
               art::kAccStatic, [&default_handler](Runtime&, Object*, Values a) {
                 default_handler.value = a[0];
                 return Value{};
               });
  return current;
}

void InstallRandom(ClassLinker& cl) {
  constexpr uint64_t multiplier = 0x5deece66dULL;
  constexpr uint64_t mask = (1ULL << 48) - 1;
  auto& random = cl.Define("Ljava/util/Random;", kObject, 0, {"Ljava/io/Serializable;"});
  const auto& seed = cl.AddField(random, "seed", "J", false);
  const Builtin set_seed = [&seed](Runtime&, Object* self, Values a) {
    self->fields[seed.slot] = Value::Long((static_cast<uint64_t>(a[0].j()) ^ multiplier) & mask);
    return Value{};
  };
  cl.AddMethod(random, "setSeed", "(J)V", 0, set_seed);
  cl.AddMethod(random, "<init>", "(J)V", 0, set_seed);
  cl.AddMethod(random, "<init>", "()V", 0, [set_seed](Runtime& vm, Object* self, Values) {
    const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    return set_seed(vm, self, std::array{Value::Long(now)});
  });
  cl.AddMethod(random, "next", "(I)I", art::kAccProtected, [&seed](Runtime& vm, Object* self, Values a) {
    const int32_t bits = a[0].i();
    if (bits < 1 || bits > 32) vm.Fail("Ljava/lang/IllegalArgumentException;", "Invalid bit count");
    const uint64_t next = (static_cast<uint64_t>(self->fields[seed.slot].j()) * multiplier + 11) & mask;
    self->fields[seed.slot] = Value::Long(next);
    return Value::Int(static_cast<int32_t>(next >> (48 - bits)));
  });
  const auto bits = [](Runtime& vm, Object* self, int count) {
    return CallVirtual(vm, self, "next", "(I)I", std::array{Value::Int(count)}).i();
  };
  cl.AddMethod(random, "nextInt", "()I", 0,
      [bits](Runtime& vm, Object* self, Values) { return Value::Int(bits(vm, self, 32)); });
  cl.AddMethod(random, "nextBytes", "([B)V", 0, [](Runtime& vm, Object* self, Values a) {
    auto& array = vm.NonNull(a[0].ref());
    size_t offset = 0;
    while (offset < array.ArrayLength()) {
      const auto sample = static_cast<uint32_t>(CallVirtual(vm, self, "nextInt", "()I").i());
      const auto count = std::min(array.ArrayLength() - offset, sizeof(sample));
      vm.WritePrimitiveArray(array, offset, {reinterpret_cast<const uint8_t*>(&sample), count});
      offset += count;
    }
    return Value{};
  });
  cl.AddMethod(random, "nextInt", "(I)I", 0, [bits](Runtime& vm, Object* self, Values a) {
    const int32_t bound = a[0].i();
    if (bound <= 0) vm.Fail("Ljava/lang/IllegalArgumentException;", "Bound must be positive");
    int32_t sample = bits(vm, self, 31);
    if ((bound & (bound - 1)) == 0) {
      return Value::Int(static_cast<int32_t>((static_cast<int64_t>(bound) * sample) >> 31));
    }
    int32_t result = sample % bound;
    while (static_cast<int64_t>(sample - result) + bound - 1 > INT32_MAX) {
      sample = bits(vm, self, 31);
      result = sample % bound;
    }
    return Value::Int(result);
  });
  cl.AddMethod(random, "nextInt", "(II)I", 0, [](Runtime& vm, Object* self, Values a) {
    const auto origin = a[0].i();
    const auto bound = a[1].i();
    if (origin >= bound) vm.Fail("Ljava/lang/IllegalArgumentException;", "Bound must exceed origin");
    const auto next = [&] { return CallVirtual(vm, self, "nextInt", "()I").i(); };
    const auto width = static_cast<uint32_t>(bound) - static_cast<uint32_t>(origin);
    auto sample = next();
    if ((width & (width - 1)) == 0)
      return Value::Int(origin + static_cast<int32_t>(static_cast<uint32_t>(sample) & (width - 1)));
    if (width <= INT32_MAX) {
      for (;;) {
        const auto positive = static_cast<uint32_t>(sample) >> 1;
        const auto result = positive % width;
        if (uint64_t(positive - result) + width - 1 <= INT32_MAX)
          return Value::Int(origin + static_cast<int32_t>(result));
        sample = next();
      }
    }
    while (sample < origin || sample >= bound) sample = next();
    return Value::Int(sample);
  });
  cl.AddMethod(random, "nextFloat", "()F", 0,
      [bits](Runtime& vm, Object* self, Values) { return Value::Float(bits(vm, self, 24) / 16777216.f); });
  cl.AddMethod(random, "nextDouble", "()D", 0, [bits](Runtime& vm, Object* self, Values) {
    const auto high = static_cast<uint64_t>(bits(vm, self, 26));
    const auto low = static_cast<uint64_t>(bits(vm, self, 27));
    return Value::Double(((high << 27) | low) * 0x1p-53);
  });
  cl.AddMethod(random, "nextLong", "()J", 0, [bits](Runtime& vm, Object* self, Values) {
    const uint64_t high = static_cast<uint32_t>(bits(vm, self, 32));
    const int64_t low = bits(vm, self, 32);
    return Value::Long(static_cast<int64_t>((high << 32) + low));
  });
  const auto bounded_long = [](Runtime& vm, Object* self, int64_t origin, int64_t bound) {
    if (origin >= bound) vm.Fail("Ljava/lang/IllegalArgumentException;", "Bound must exceed origin");
    const auto next = [&] { return CallVirtual(vm, self, "nextLong", "()J").j(); };
    const auto width = static_cast<uint64_t>(bound) - static_cast<uint64_t>(origin);
    auto sample = next();
    if ((width & (width - 1)) == 0)
      return Value::Long(origin + static_cast<int64_t>(static_cast<uint64_t>(sample) & (width - 1)));
    if (width <= INT64_MAX) {
      for (;;) {
        const auto positive = static_cast<uint64_t>(sample) >> 1;
        const auto result = positive % width;
        if (positive - result <= INT64_MAX - (width - 1))
          return Value::Long(origin + static_cast<int64_t>(result));
        sample = next();
      }
    }
    while (sample < origin || sample >= bound) sample = next();
    return Value::Long(sample);
  };
  cl.AddMethod(random, "nextLong", "(J)J", 0,
      [bounded_long](Runtime& vm, Object* self, Values args) { return bounded_long(vm, self, 0, args[0].j()); });
  cl.AddMethod(random, "nextLong", "(JJ)J", 0,
      [bounded_long](Runtime& vm, Object* self, Values args) { return bounded_long(vm, self, args[0].j(), args[1].j()); });
  auto& secure = cl.Define("Ljava/security/SecureRandom;", random.descriptor);
  cl.AddMethod(secure, "<init>", "()V", 0, [](Runtime&, Object*, Values) { return Value{}; });
  const auto fill_entropy = [](Runtime& vm, void* data, size_t size) {
    // WASI supplies the same entropy API through the host's cryptographic RNG.
    while (::getentropy(data, size) != 0) {
      if (errno != EINTR) vm.Fail("Ljava/security/ProviderException;", "Host entropy unavailable");
    }
  };
  cl.AddMethod(secure, "next", "(I)I", art::kAccProtected | art::kAccFinal,
      [fill_entropy](Runtime& vm, Object*, Values a) {
        const auto count = a[0].i();
        if (count < 1 || count > 32) vm.Fail("Ljava/lang/IllegalArgumentException;", "Invalid bit count");
        uint32_t random_bits;
        fill_entropy(vm, &random_bits, sizeof(random_bits));
        return Value::Int(static_cast<int32_t>(random_bits >> (32 - count)));
      });
  cl.AddMethod(secure, "nextBytes", "([B)V", 0, [fill_entropy](Runtime& vm, Object*, Values a) {
    auto& array = vm.NonNull(a[0].ref());
    uint8_t buffer[256];
    for (size_t start = 0; start < array.ArrayLength();) {
      const auto count = std::min(sizeof(buffer), array.ArrayLength() - start);
      if (auto* bytes = array.ByteArrayData()) {
        fill_entropy(vm, bytes + start, count);
      } else {
        fill_entropy(vm, buffer, count);
        vm.WritePrimitiveArray(array, start, {buffer, count});
      }
      start += count;
    }
    return Value{};
  });
}

void InstallThreadLocal(ClassLinker& cl, const Field& current) {
  constexpr auto kLocal = "Ljava/lang/ThreadLocal;";
  constexpr auto kMap = "Ljava/lang/ThreadLocal$ThreadLocalMap;";
  constexpr auto kSupplied = "Ljava/lang/ThreadLocal$SuppliedThreadLocal;";
  auto& local = cl.Define(kLocal, kObject);
  local.builtin_generic_signature = "<T:Ljava/lang/Object;>Ljava/lang/Object;";
  auto& map = cl.Define(kMap, kObject, art::kAccFinal);
  const auto& locals = cl.FindField(*current.owner, "threadLocals", kMap, false);
  auto& entry = cl.Define("Ljava/lang/ThreadLocal$ThreadLocalMap$Entry;", "Ljava/lang/ref/WeakReference;", art::kAccFinal);
  entry.builtin_generic_signature = "Ljava/lang/ref/WeakReference<Ljava/lang/ThreadLocal<*>;>;";
  auto& supplied = cl.Define(kSupplied, kLocal, art::kAccFinal);
  supplied.builtin_generic_signature = "<T:Ljava/lang/Object;>Ljava/lang/ThreadLocal<TT;>;";
  auto& supplier = cl.AddField(supplied, "supplier", "Ljava/util/function/Supplier;", false);
  const Builtin nothing = [](Runtime&, Object*, Values) { return Value{}; };
  cl.AddMethod(local, "<init>", "()V", 0, nothing);
  cl.AddMethod(local, "initialValue", "()Ljava/lang/Object;", art::kAccProtected, nothing);
  cl.AddMethod(supplied, "initialValue", "()Ljava/lang/Object;", art::kAccProtected,
      [&supplier](Runtime& vm, Object* self, Values) {
        return CallVirtual(vm, self->fields[supplier.slot].ref(), "get", "()Ljava/lang/Object;");
      });
  cl.AddMethod(local, "withInitial", "(Ljava/util/function/Supplier;)Ljava/lang/ThreadLocal;", art::kAccStatic,
      [&supplier](Runtime& vm, Object*, Values a) {
        vm.NonNull(a[0].ref());
        auto* wrapper = vm.heap.Allocate(vm, vm.linker.Resolve(kSupplied));
        wrapper->SetField(supplier.slot, a[0]);
        return Value::Ref(wrapper);
      });
  const auto slots = [&current, &map, &locals](Runtime& vm, bool create) -> Object* {
    vm.linker.Initialize(*current.owner);
    auto* thread = current.value.ref();
    auto* entries = thread->fields[locals.slot].ref();
    if (!entries) {
      if (!create) return nullptr;
      entries = vm.heap.Allocate(vm, map);
      thread->SetField(locals.slot, Value::Ref(entries));
    }
    std::erase_if(entries->native_values, [](Value slot) { return slot.ref()->weak_referent == nullptr; });
    return entries;
  };
  const auto match = [](const Object* key) { return [key](Value slot) { return slot.ref()->weak_referent == key; }; };
  const auto assign = [&entry, slots, match](Runtime& vm, Object* key, Value value) {
    RootScope roots(vm);
    roots.Hold(value);
    auto* entries = slots(vm, true);
    auto found = std::ranges::find_if(entries->native_values, match(key));
    if (found == entries->native_values.end()) {
      auto* item = vm.heap.Allocate(vm, vm.linker.Resolve(entry.descriptor));
      item->SetWeakReferent(key);
      item->payload = value;
      entries->AppendNativeValue(Value::Ref(item));
    } else {
      found->ref()->payload = value;
    }
    return value;
  };
  cl.AddMethod(local, "get", "()Ljava/lang/Object;", 0, [slots, match, assign](Runtime& vm, Object* self, Values) {
    if (const auto* entries = slots(vm, false)) {
      const auto found = std::ranges::find_if(entries->native_values, match(self));
      if (found != entries->native_values.end()) return found->ref()->payload.Get();
    }
    return assign(vm, self, CallVirtual(vm, self, "initialValue", "()Ljava/lang/Object;"));
  });
  cl.AddMethod(local, "set", "(Ljava/lang/Object;)V", 0, [assign](Runtime& vm, Object* self, Values a) {
    assign(vm, self, a[0]);
    return Value{};
  });
  cl.AddMethod(local, "remove", "()V", 0, [slots, match](Runtime& vm, Object* self, Values) {
    if (auto* entries = slots(vm, false)) std::erase_if(entries->native_values, match(self));
    return Value{};
  });
}

Class& AtomicReceiver(Runtime& vm, Field& field) {
  Class* caller = nullptr;
  for (const RootScope* scope = vm.roots; scope && !caller; scope = scope->previous) caller = scope->declaring_class;
  const auto package = [](std::string_view descriptor) {
    const auto slash = descriptor.rfind('/');
    return slash == std::string_view::npos ? std::string_view{} : descriptor.substr(0, slash);
  };
  auto& owner = *field.owner;
  const bool same_package = caller && package(caller->descriptor) == package(owner.descriptor);
  const bool protected_subclass = caller && (field.flags & art::kAccProtected) &&
      vm.linker.IsAssignable(owner, *caller);
  const bool accessible = (same_package || (owner.flags & art::kAccPublic)) &&
      ((field.flags & art::kAccPublic) || caller == &owner ||
       (same_package && !(field.flags & art::kAccPrivate)) || protected_subclass);
  if (!accessible) {
    vm.Fail("Ljava/lang/RuntimeException;", {},
            vm.MakeException("Ljava/lang/IllegalAccessException;", owner.descriptor + "->" + field.name));
  }
  return protected_subclass && !same_package ? *caller : owner;
}

Value& AtomicFieldValue(Runtime& vm, Object* updater, Object* target) {
  auto& field = *updater->reflected_field;
  const auto& receiver = *updater->payload.ref()->represented_class;
  if (!target || !vm.linker.IsAssignable(receiver, *target->type)) {
    if (&receiver == field.owner) vm.Fail("Ljava/lang/ClassCastException;");
    vm.Fail("Ljava/lang/RuntimeException;", {}, vm.MakeException("Ljava/lang/IllegalAccessException;", field.name));
  }
  return target->fields[field.slot];
}

void CheckAtomicValue(Runtime& vm, const Object& updater, Value value) {
  const auto& field = *updater.reflected_field;
  if (IsReference(field.value_type) && value.ref() &&
      !vm.linker.IsAssignable(vm.linker.Resolve(field.type), *value.ref()->type)) {
    vm.Fail("Ljava/lang/ClassCastException;", field.type);
  }
}

constexpr int64_t kUnsafeFieldStride = 8;

int32_t UnsafeArrayScale(const Class& component) {
  return PrimitiveWidth(component.kind);
}

struct ManagedSlot {
  Runtime& vm;
  Object& object;
  const Field* field;
  int32_t index;

  Value Read() const {
    return field ? object.fields[field->slot] : vm.ArrayElement(object, index);
  }

  void Write(Value value) const {
    if (!field) {
      vm.StoreArrayElement(object, index, value);
      return;
    }
    if (value.ref() && !vm.linker.IsAssignable(vm.linker.Resolve(field->type), *value.ref()->type)) {
      vm.Fail("Ljava/lang/IllegalArgumentException;", "Incompatible managed field value");
    }
    object.SetField(field->slot, Normalize(value, field->value_type));
  }
};

ManagedSlot ResolveUnsafeSlot(Runtime& vm, Values args, char kind) {
  auto& object = vm.NonNull(args[0].ref());
  const auto offset = args[1].j();
  const auto fits = [kind](char type) { return kind == 'L' ? IsReference(type) : kind == type; };
  if (offset >= 0 && object.type->IsArray()) {
    const auto& component = *object.type->component;
    const auto scale = UnsafeArrayScale(component);
    if (offset % scale == 0 && static_cast<uint64_t>(offset / scale) < vm.ArrayLength(object) &&
        fits(component.descriptor.front())) {
      return {vm, object, nullptr, static_cast<int32_t>(offset / scale)};
    }
  } else if (offset >= 0 && offset % kUnsafeFieldStride == 0) {
    const auto slot = static_cast<uint64_t>(offset / kUnsafeFieldStride);
    for (auto* owner = object.type; owner && slot < object.fields.size(); owner = owner->super) {
      for (const auto* field : owner->field_order) {
        if (!field->is_static && field->slot == slot && fits(field->value_type)) return {vm, object, field, 0};
      }
    }
  }
  vm.Fail("Ljava/lang/IllegalArgumentException;", "Invalid managed field or array offset");
}

void InstallManagedUnsafe(ClassLinker& cl) {
  constexpr auto owner = "Lsun/misc/Unsafe;";
  const auto bind = [&](std::string_view name, std::string_view sig, Builtin fn) {
    cl.AddBootNative(owner, name, sig, std::move(fn));
  };
  bind("getUnsafe", "()Lsun/misc/Unsafe;", [](Runtime& vm, Object*, Values) {
    for (auto* scope = vm.roots; scope; scope = scope->previous) {
      if (!scope->declaring_class) continue;
      const auto location = vm.linker.DexLocation(scope->declaring_class->descriptor);
      const auto source = std::string_view(location).substr(0, location.rfind('!'));
      std::lock_guard lock(vm.guest_files_mutex);
      if (vm.read_only_paths.contains(source)) {
        vm.Fail("Ljava/lang/SecurityException;", "Unsafe access denied");
      }
      break;
    }
    auto& type = vm.linker.Resolve(owner);
    return vm.linker.FindField(type, "THE_ONE", owner, true).value;
  });
  bind("allocateInstance", "(Ljava/lang/Class;)Ljava/lang/Object;", [](Runtime& vm, Object*, Values args) {
    auto& type = *vm.NonNull(args[0].ref()).represented_class;
    return Value::Ref(vm.AllocateUninitialized(type));
  });
  bind("objectFieldOffset", "(Ljava/lang/reflect/Field;)J", [](Runtime& vm, Object*, Values args) {
    const auto* field = vm.NonNull(args[0].ref()).reflected_field;
    if (!field || field->is_static) vm.Fail("Ljava/lang/IllegalArgumentException;", "Expected an instance field");
    return Value::Long(field->slot * kUnsafeFieldStride);
  });
  for (const bool scale : {false, true}) {
    bind(scale ? "arrayIndexScale" : "arrayBaseOffset", "(Ljava/lang/Class;)I",
        [scale](Runtime& vm, Object*, Values args) {
          const auto* component = vm.NonNull(args[0].ref()).represented_class->component;
          if (!component) vm.Fail("Ljava/lang/IllegalArgumentException;", "Expected an array class");
          return Value::Int(scale ? UnsafeArrayScale(*component) : 0);
        });
  }
  for (const auto [name, signature] : {std::pair{"Int", "I"}, {"Long", "J"}, {"Object", "Ljava/lang/Object;"}}) {
    const std::string prefix = "(Ljava/lang/Object;J";
    const char kind = signature[0];
    const Builtin read = [kind](Runtime& vm, Object*, Values args) {
      return ResolveUnsafeSlot(vm, args, kind).Read();
    };
    const Builtin write = [kind](Runtime& vm, Object*, Values args) {
      ResolveUnsafeSlot(vm, args, kind).Write(args[2]);
      return Value{};
    };
    bind(std::string("get") + name, prefix + ")" + signature, read);
    bind(std::string("get") + name + "Volatile", prefix + ")" + signature, read);
    bind(std::string("put") + name, prefix + signature + ")V", write);
    bind(std::string("put") + name + "Volatile", prefix + signature + ")V", write);
    bind(std::string("putOrdered") + name, prefix + signature + ")V", write);
    bind(std::string("compareAndSwap") + name, prefix + signature + signature + ")Z",
        [kind](Runtime& vm, Object*, Values args) {
          const auto slot = ResolveUnsafeSlot(vm, args, kind);
          const auto value = slot.Read();
          const bool match = kind == 'L' ? value.ref() == args[2].ref() : value.bits() == args[2].bits();
          if (match) slot.Write(args[3]);
          return Value::Int(match);
        });
  }
  // This VM runs one guest Java thread at a time, including between safepoints.
  bind("storeFence", "()V", [](Runtime&, Object*, Values) { return Value{}; });
}

void InstallAtomicUpdaters(ClassLinker& cl) {
  for (auto [type, kind] : {std::pair{"Reference", 'L'}, {"Integer", 'I'}, {"Long", 'J'}}) {
    const auto name = std::string("Ljava/util/concurrent/atomic/Atomic") + type + "FieldUpdater;";
    auto& api = cl.Define(name, kObject, art::kAccAbstract);
    const auto impl_name = name.substr(0, name.size() - 1) + "$Impl;";
    cl.Define(impl_name, name, art::kAccFinal);
    const bool reference = kind == 'L';
    const std::string value_type = reference ? std::string(kObject) : std::string(1, kind);
    const std::string new_args = reference ? "(Ljava/lang/Class;Ljava/lang/Class;Ljava/lang/String;)"
                                           : "(Ljava/lang/Class;Ljava/lang/String;)";
    cl.AddMethod(api, "newUpdater", new_args + name, art::kAccStatic,
        [impl_name, kind, reference](Runtime& vm, Object*, Values a) {
          auto& owner = *vm.NonNull(a[0].ref()).represented_class;
          const auto name = EncodeUtf8(vm.NonNull(a.back().ref()).text);
          const auto field = std::ranges::find_if(owner.field_order, [&](const Field* member) {
            return member->name == name;
          });
          if (field == owner.field_order.end()) {
            vm.Fail("Ljava/lang/RuntimeException;", {},
                    vm.MakeException("Ljava/lang/NoSuchFieldException;", owner.descriptor + "->" + name));
          }
          auto& receiver = AtomicReceiver(vm, **field);
          if (reference) {
            const auto& value_class = *vm.NonNull(a[1].ref()).represented_class;
            if (value_class.descriptor != (*field)->type) vm.Fail("Ljava/lang/ClassCastException;");
            if (value_class.IsPrimitive()) vm.Fail("Ljava/lang/IllegalArgumentException;", "Expected a reference field");
          } else if ((*field)->value_type != kind) {
            vm.Fail("Ljava/lang/IllegalArgumentException;", "Incorrect field type");
          }
          if ((*field)->is_static || !((*field)->flags & art::kAccVolatile)) {
            vm.Fail("Ljava/lang/IllegalArgumentException;", "Expected a volatile instance field");
          }
          auto* updater = vm.heap.Allocate(vm, vm.linker.Resolve(impl_name));
          updater->reflected_field = *field;
          RootScope roots(vm, {}, updater);
          updater->payload = Value::Ref(vm.ClassObject(receiver));
          return Value::Ref(updater);
        });
    const std::string receiver = "(Ljava/lang/Object;";
    cl.AddMethod(api, "get", receiver + ")" + value_type, 0,
        [](Runtime& vm, Object* self, Values a) { return AtomicFieldValue(vm, self, a[0].ref()); });
    for (auto method : {"set", "lazySet"}) {
      cl.AddMethod(api, method, receiver + value_type + ")V", 0, [](Runtime& vm, Object* self, Values a) {
        auto& slot = AtomicFieldValue(vm, self, a[0].ref());
        CheckAtomicValue(vm, *self, a[1]);
        if (auto* value = a[1].ref()) vm.heap.WriteBarrier(a[0].ref(), value);
        slot = a[1];
        return Value{};
      });
    }
    cl.AddMethod(api, "getAndSet", receiver + value_type + ")" + value_type, 0,
        [](Runtime& vm, Object* self, Values a) {
          auto& slot = AtomicFieldValue(vm, self, a[0].ref());
          CheckAtomicValue(vm, *self, a[1]);
          if (auto* value = a[1].ref()) vm.heap.WriteBarrier(a[0].ref(), value);
          return std::exchange(slot, a[1]);
        });
    for (auto method : {"compareAndSet", "weakCompareAndSet"}) {
      cl.AddMethod(api, method, receiver + value_type + value_type + ")Z", 0,
          [reference](Runtime& vm, Object* self, Values a) {
            auto& slot = AtomicFieldValue(vm, self, a[0].ref());
            CheckAtomicValue(vm, *self, a[2]);
            const bool equal = reference ? slot.ref() == a[1].ref() : slot.bits() == a[1].bits();
            if (equal) {
              if (auto* value = a[2].ref()) vm.heap.WriteBarrier(a[0].ref(), value);
              slot = a[2];
            }
            return Value::Int(equal);
          });
    }
    if (reference) continue;
    for (auto [method, delta, return_old] : {std::tuple{"getAndAdd", 0, true}, {"addAndGet", 0, false},
          {"getAndIncrement", 1, true}, {"incrementAndGet", 1, false},
          {"getAndDecrement", -1, true}, {"decrementAndGet", -1, false}}) {
      cl.AddMethod(api, method, receiver + (delta == 0 ? value_type : "") + ")" + value_type, 0,
          [delta, return_old, kind](Runtime& vm, Object* self, Values a) {
            auto& slot = AtomicFieldValue(vm, self, a[0].ref());
            const auto old = slot;
            const auto addend = delta == 0 ? a[1].bits() : static_cast<uint64_t>(delta);
            slot = Normalize(Value::Bits(old.bits() + addend), kind);
            return return_old ? old : slot;
          });
    }
  }
}

std::u16string AndroidStackTrace(Runtime& vm, Object* error) {
  std::u16string result;
  std::unordered_set<Object*> seen;
  for (; error && seen.insert(error).second; error = error->payload.ref()) {
    if (error->type->descriptor == "Ljava/net/UnknownHostException;") return {};
    if (!result.empty()) result += u"Caused by: ";
    result += JavaText(vm, error);
    result += u'\n';
    if (!error->exception_stack) continue;
    for (const auto& [method, pc] : *error->exception_stack) {
      result += DecodeUtf8("\tat " + method->QualifiedName() + " (dex pc " + std::to_string(pc) + ")\n");
    }
  }
  return result;
}

void InstallAndroid(Runtime& vm) {
  auto& cl = vm.linker;
  auto& instrumentation = cl.Define("Landroid/app/Instrumentation;", kObject);
  cl.AddMethod(instrumentation, "<init>", "()V", art::kAccPublic,
      [](Runtime&, Object*, Values) { return Value{}; });
  cl.AddMethod(instrumentation, "onException", "(Ljava/lang/Object;Ljava/lang/Throwable;)Z", art::kAccPublic,
      [](Runtime&, Object*, Values) { return Value::Int(false); });
  cl.AddMethod(instrumentation, "callApplicationOnCreate", "(Landroid/app/Application;)V", art::kAccPublic,
      [](Runtime& vm, Object*, Values args) { return CallVirtual(vm, args[0].ref(), "onCreate", "()V"); });
  cl.AddBootNative("Landroid/app/ActivityManager;", "readEmbeddedMemoryInfo",
      "(Landroid/app/ActivityManager$MemoryInfo;)V", [](Runtime& vm, Object*, Values args) {
        auto& info = vm.NonNull(args[0].ref());
        auto& type = vm.linker.Resolve("Landroid/app/ActivityManager$MemoryInfo;");
        const auto memory = GetPlatformMemoryStats();
        // The embedded runtime reserves headroom for allocations while the app is active.
        const auto threshold = std::min<int64_t>(64 * 1024 * 1024, memory.total / 16);
        const auto set = [&](std::string_view field, int64_t value) {
          info.fields[vm.linker.FindField(type, field, "J", false).slot] = Value::Long(value);
        };
        set("advertisedMem", memory.total);
        set("totalMem", memory.total);
        set("availMem", memory.available);
        set("freeMem", memory.free);
        set("threshold", threshold);
        for (const auto field : {"hiddenAppThreshold", "secondaryServerThreshold",
                                 "visibleAppThreshold", "foregroundAppThreshold"}) set(field, 0);
        info.fields[vm.linker.FindField(type, "lowMemory", "Z", false).slot] =
            Value::Int(memory.available < threshold);
        return Value{};
      });
  const auto print = [](Runtime& vm, Values a, int priority) {
    const auto tag = EncodeUtf8(JavaText(vm, a[0].ref()), false);
    const auto msg = EncodeUtf8(JavaText(vm, a[1].ref()), false);
    const auto detail = a.size() == 3 ? EncodeUtf8(AndroidStackTrace(vm, a[2].ref()), false) : std::string{};
#ifdef __EMSCRIPTEN__
    // Keep the Android logcat priority visible alongside browser diagnostics.
    constexpr std::string_view levels = "VDIWEA";
    const char level = levels[std::clamp(priority, 2, 7) - 2];
    const int flags = EM_LOG_CONSOLE | (priority >= 7 ? EM_LOG_ERROR :
        priority >= 5 ? EM_LOG_WARN : EM_LOG_INFO);
    emscripten_log(flags, "[Android/%c] %s: %s%s%s", level, tag.c_str(), msg.c_str(),
                   detail.empty() ? "" : "\n", detail.c_str());
#else
    auto* stream = priority >= 6 ? stderr : stdout;
    std::fprintf(stream, "%s: %s\n", tag.c_str(), msg.c_str());
    if (!detail.empty()) std::fputs(detail.c_str(), stream);
#endif
    return Value::Int(msg.size());
  };
  for (const auto name : {"Landroid/util/Log;", "Landroid/util/Slog;"}) {
    auto& log = cl.Define(name, kObject, art::kAccFinal);
    cl.AddMethod(log, "getStackTraceString", "(Ljava/lang/Throwable;)Ljava/lang/String;", art::kAccStatic,
        [](Runtime& vm, Object*, Values a) { return StringValue(vm, AndroidStackTrace(vm, a[0].ref())); });
    cl.AddMethod(log, "isLoggable", "(Ljava/lang/String;I)Z", art::kAccStatic,
        [](Runtime& vm, Object*, Values a) {
          const auto tag = EncodeUtf8(vm.NonNull(a[0].ref()).text, false);
          const auto& properties = vm.system_properties;
          auto entry = properties.find("log.tag." + tag);
          if (entry == properties.end()) entry = properties.find("log.tag");
          constexpr std::string_view levels = "VDIWEAS";
          const auto level = entry != properties.end() && !entry->second.empty()
              ? levels.find(entry->second[0]) : levels.npos;
          const auto threshold = level == levels.npos ? 4 : static_cast<int>(level) + 2;
          return Value::Int(threshold < 8 && a[1].i() >= threshold);
        });
    cl.AddMethod(log, "println", "(ILjava/lang/String;Ljava/lang/String;)I", art::kAccStatic,
        [print](Runtime& vm, Object*, Values a) { return print(vm, a.subspan(1), a.front().i()); });
    constexpr std::array levels{"v", "d", "i", "w", "e", "wtf"};
    for (size_t i = 0; i < levels.size(); ++i) {
      const Builtin writer = [print, priority = static_cast<int>(i) + 2](Runtime& vm, Object*, Values a) {
        return print(vm, a, priority);
      };
      cl.AddMethod(log, levels[i], "(Ljava/lang/String;Ljava/lang/String;)I", art::kAccStatic, writer);
      cl.AddMethod(log, levels[i], "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/Throwable;)I", art::kAccStatic, writer);
    }
  }
  auto& props = cl.Define("Landroid/os/SystemProperties;", kObject, art::kAccFinal);
  const auto read_property = [](Runtime& vm, Value key) {
    const auto name = EncodeUtf8(vm.NonNull(key.ref()).text, false);
    if (const auto found = vm.system_properties.find(name); found != vm.system_properties.end())
      return found->second;
    return android::base::GetProperty(name, "");
  };
  const Builtin property = [read_property](Runtime& vm, Object*, Values a) {
    const auto value = read_property(vm, a[0]);
    const auto fallback = a.size() == 2 && a[1].ref() ? EncodeUtf8(a[1].ref()->text, false) : std::string{};
    return StringValue(vm, value.empty() ? fallback : value);
  };
  cl.AddMethod(props, "get", "(Ljava/lang/String;)Ljava/lang/String;", art::kAccStatic, property);
  cl.AddMethod(props, "get", "(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;", art::kAccStatic, property);
  cl.AddMethod(props, "getInt", "(Ljava/lang/String;I)I", art::kAccStatic,
      [read_property](Runtime& vm, Object*, Values args) {
        int32_t value;
        return android::base::ParseInt(read_property(vm, args[0]), &value) ? Value::Int(value) : args[1];
      });
  cl.AddMethod(props, "getLong", "(Ljava/lang/String;J)J", art::kAccStatic,
      [read_property](Runtime& vm, Object*, Values args) {
        int64_t value;
        return android::base::ParseInt(read_property(vm, args[0]), &value) ? Value::Long(value) : args[1];
      });
  cl.AddMethod(props, "getBoolean", "(Ljava/lang/String;Z)Z", art::kAccStatic,
      [read_property](Runtime& vm, Object*, Values args) {
        using android::base::ParseBoolResult;
        const auto value = android::base::ParseBool(read_property(vm, args[0]));
        return value == ParseBoolResult::kError ? args[1] : Value::Int(value == ParseBoolResult::kTrue);
      });
}

}  // namespace

void InstallPlatform(Runtime& vm) {
  vm.linker.AddBootNative("Landroid/graphics/SurfaceTexture;", "nativeNotifyWindowSize", "(II)V",
      [](Runtime& runtime, Object* texture, Values args) {
        if (runtime.guest_native) runtime.guest_native->UpdateNativeWindowSize(texture, args[0].i(), args[1].i());
        return Value{};
      });
  vm.linker.AddBootNative("Landroid/os/Looper;", "checkEmbeddedMainDispatch", "()V",
      [](Runtime& runtime, Object*, Values) -> Value {
        if (runtime.foreground_message_deadline && runtime.suspended_main_dispatch && !runtime.active_worker)
          runtime.dex_exit = Runtime::DexExit::ForegroundPaused;
        return {};
      });
#if defined(__APPLE__) || defined(__linux__)
  vm.linker.AddBootNative("Landroid/net/ConnectivityManager;", "populateHostedLinkProperties",
      "(Landroid/net/LinkProperties;)V", PopulateHostedLinkProperties);
#else
  // The browser proxy exposes name lookup and sockets without guest interface addresses.
  vm.linker.AddBootNative("Landroid/net/ConnectivityManager;", "populateHostedLinkProperties",
      "(Landroid/net/LinkProperties;)V", [](Runtime&, Object*, Values) { return Value{}; });
#endif
  InstallSystem(vm);
  InstallInetAddresses(vm.linker);
  InstallBreakIterator(vm.linker);
  InstallIdn(vm.linker);
  InstallCurrency(vm.linker);
  InstallVmRuntime(vm);
  const auto& current = InstallThread(vm);
  InstallRandom(vm.linker);
  InstallThreadLocal(vm.linker, current);
  InstallAtomicUpdaters(vm.linker);
  InstallManagedUnsafe(vm.linker);
  InstallFiles(vm);
  InstallStreamSockets(vm);
  InstallCertificates(vm);
  InstallZlibStreams(vm);
  software_raster::Install(vm.linker);
  InstallAndroid(vm);
}

}  // namespace wa::interp
