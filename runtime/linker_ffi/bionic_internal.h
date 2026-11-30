#pragma once

#include "dbt_internal.h"
#include "guest_abi.h"

#include <chrono>
#include <cstdio>
#include <dirent.h>
#include <functional>
#include <optional>
#include <poll.h>
#include <set>
#include <tuple>

struct addrinfo;
struct sockaddr;

namespace wa::softmmu {
class CpuAccess;
struct Iotlb;
}

namespace wa::dbt {

bool HostedNetworkAvailable();
int OpenHostedStreamSocket(const sockaddr* address, size_t size);
int FinishHostedStreamSocket(int fd);
int SetHostedStreamSocketOption(int fd, int level, int option, int value);
int ShutdownHostedStreamSocket(int fd, int how);
int ResolveHostedAddress(const char* name, const char* service, const addrinfo* hints, addrinfo** result);

using Clock = std::chrono::steady_clock;
using Deadline = Clock::time_point;
inline constexpr auto kNoDeadline = Deadline::max();

#ifdef __EMSCRIPTEN__
bool BrowserSocketsEnabled();
int32_t BrowserNetworkSignal();
void WaitForBrowserNetwork(int32_t observed, Deadline until);
void YieldToBrowserIfNeeded();
class BrowserEventLoopTurn {
  public:
    BrowserEventLoopTurn();
    ~BrowserEventLoopTurn();
    BrowserEventLoopTurn(const BrowserEventLoopTurn&) = delete;
    BrowserEventLoopTurn& operator=(const BrowserEventLoopTurn&) = delete;

  private:
    Deadline previous_;
};
bool BrowserDnsReady(uint32_t request);
void CancelBrowserDns(uint32_t request);
bool RetryBrowserSocketIo(wa_dbt& dbt, int fd, int64_t result, bool sending, unsigned flags = 0);
void NoteBrowserSocketRead(wa_dbt& dbt);
#else
inline bool RetryBrowserSocketIo(wa_dbt&, int, int64_t, bool, unsigned = 0) { return false; }
#endif

inline constexpr int32_t kThreadParked = 1, kThreadYielded = 2, kThreadExited = 3,
                         kThreadJumped = 4;
inline constexpr uint64_t kTlsCapacity = 256 * 1024;

// A blocked trap keeps its PC and registers in GuestCpu. After wakeup the
// dispatcher calls the same shim, which can recheck its condition.
enum class WaitKind {
    None,
    Join,
    Mutex,
    Cond,
    Rwlock,
    Once,
    Guard,
    Sem,
    Sleep,
    Barrier,
    File,
    Futex,
    Signal,
    Connect,
    Dns,
    Io,
    Epoll,
    EventRead,
    EventWrite,
    MediaCodecInput,
    MediaCodecOutput
};
struct GuestWait {
    WaitKind kind = WaitKind::None;
    uint64_t address = 0;
    Deadline deadline = kNoDeadline;
    bool ready = false;
    int error = 0;
#ifdef __EMSCRIPTEN__
    uint64_t wake_dependency = 0;
    bool short_condition = false;
    bool reactor_condition = false;
    bool resume_after_call = false;
#endif
};
struct CondWait {
    uint64_t condition = 0, mutex = 0;
    int result = 0;
    bool reacquiring = false;
};

struct GuestCpu;
struct NativeLooper;
struct GuestSignalStack {
    uint64_t address = 0, size = 0;
    uint32_t flags = 2; // Linux SS_DISABLE.
};

struct GuestThread {
    uint64_t id = 1;
    uint64_t stack_base = 0, stack_size = 1 << 20, active_sp = 0, steps_left = 0;
    bool owns_stack = true;
    uint64_t errno_address = 0, thread_pointer = 0, result = 0, joiner = 0;
    uint64_t host_entry = 0, host_errno_address = 0;
    NativeLooper* native_looper = nullptr;
    uint64_t locale = 0, signal_mask = 0, pending_signals = 0;
    GuestSignalStack signal_stack;
    int policy = 0, priority = 0, nice = 0, egl_error = 0x3000, gl_error = 0;
    bool dumpable = true;
    std::string name = "guest";
    uint32_t mbstate = 0;
    unsigned depth = 0;
    int32_t status = WA_OK;
    bool detached = false, exited = false, running = false, resumable = false;
    bool callback_deferred = false;
    unsigned owned_mutexes = 0;
    unsigned io_burst_slices = 0;
    bool io_burst = false;
    Deadline io_deadline{};
    std::vector<pollfd> poll_wait;
#ifdef __EMSCRIPTEN__
    uint32_t dns_request = 0;
    Deadline last_epoll_activity{};
    Deadline last_socket_read{};
    bool socket_read_since_condition = false;
    uint64_t epoll_wait_set = 0;
    bool epoll_notified = false;
    struct Notification {
        uint64_t worker = 0;
        Deadline time{};
    };
    std::array<Notification, 4> worker_notifications{};
    Deadline notification_deadline = kNoDeadline;
    uint64_t network_wait_producer = 0, network_condition = 0;
    bool audio_queue_worker = false;
#else
    bool needs_first_turn = false;
#endif
    GuestWait wait;
    CondWait cond_wait;
    std::map<uint32_t, uint64_t> tls_keys;
    std::map<uint64_t, uint64_t> emutls;
    std::set<uint64_t> initialized_tls;
    std::vector<ExitHandler> thread_exit_handlers;
    std::vector<std::pair<uint64_t, ExitHandler>> cleanup_handlers;
    uint64_t jump_buffer = 0;
    uint32_t jump_value = 0;
    bool jump_save_mask = false;
    std::shared_ptr<GuestCpu> cpu;
};

struct GuestMutex {
    uint64_t owner = 0;
    unsigned depth = 0;
#ifdef __EMSCRIPTEN__
    uint64_t handoff = 0;
    uint64_t SchedulingOwner() const { return owner ? owner : handoff; }
#endif
};
struct GuestRwlock {
    uint64_t writer = 0;
    std::map<uint64_t, unsigned> readers;
};
struct GuestSemaphore {
    unsigned count = 0;
};
struct GuestBarrier {
    uint32_t count;
    uint32_t arrived = 0;
};
struct GuestEvent {
    int notification = -1;
    uint64_t id = 0, count = 0;
    bool semaphore = false, nonblocking = false;
    int timer_clock = -1;
    std::chrono::nanoseconds timer_due{}, timer_interval{};
    ~GuestEvent();
};
struct GuestEpoll {
    struct Interest {
        uint32_t events;
        uint64_t data;
        uint64_t revision;
        bool enabled = true;
#ifdef __EMSCRIPTEN__
        bool local_notification = false;
#endif
    };
    std::map<int, Interest> interests;
    uint64_t id = 0;
    uint64_t revision = 0;
    int last_ready = -1;
};
struct GuestDescriptor {
    int host;
    bool owned;
    std::shared_ptr<GuestEvent> event;
    std::shared_ptr<GuestEpoll> epoll{};
#ifdef __EMSCRIPTEN__
    uint64_t pipe_id = 0;
    bool second_endpoint = false;
#endif
};
struct GuestFile {
    FILE* host;
    bool owned;
    int descriptor;
    uint64_t owner = 0;
    unsigned lock_count = 0;
};
struct GuestDirectory {
    DIR* host;
    int descriptor;
    uint64_t entry = 0;
};
struct GuestMountedFile {
    uint64_t size = 0;
    bool directory = false;
    std::function<int64_t(void*, size_t, uint64_t)> read;
};

struct GuestProperty {
    std::string name;
    std::string value;
    uint32_t serial = 0;
};

inline constexpr std::pair<std::string_view, std::string_view> kAndroidEnvironment[] = {
    {"ANDROID_ROOT", "/system"},
    {"ANDROID_DATA", "/data"},
    {"PATH", "/system/bin:/system/xbin"},
    {"TMPDIR", "/tmp"},
};

std::optional<std::string> GetGuestEnvironment(wa_dbt& dbt, std::string_view name);
void SetGuestEnvironment(wa_dbt& dbt, std::string_view name,
                         std::optional<std::string_view> value, bool overwrite);

struct SharedFilePage;
struct GuestFileTree;
struct PosixRegex;
struct GuestMappingPage {
    uint8_t prot;
    bool can_write = true;
    std::shared_ptr<SharedFilePage> shared;
};

struct BionicState {
    Deadline started = Clock::now();
#ifdef __EMSCRIPTEN__
    bool browser_network = false;
    Deadline next_poll_probe{};
    int32_t poll_signal = 0;
    uint64_t condition_wakes = 0;
    std::function<void()> pump_wait_media;
    uint64_t last_playback_worker = 1;
    uint64_t last_deadline_relay = 1;
    unsigned playback_slices = 0;
    Deadline next_reactor_playback{};
    bool media_playing = false;
#else
    Deadline next_poll_probe{};
#endif
    GuestThread main;
    std::map<uint64_t, GuestThread> threads;
    uint64_t next_thread = 2, last_scheduled = 1, next_event = 1;
    uint64_t last_signaled = 1;
    unsigned expedited_slices = 0;
    bool signaled_pending = false;
    std::map<uint32_t, uint64_t> keys;
    std::map<uint64_t, GuestMutex> mutexes;
    std::map<uint64_t, GuestRwlock> rwlocks;
    std::map<uint64_t, GuestSemaphore> semaphores;
    std::map<uint64_t, GuestBarrier> barriers;
    std::map<uint64_t, uint64_t> once_owners;
    std::map<int, GuestDescriptor> descriptors{
        {0, {0, false, {}}}, {1, {1, false, {}}}, {2, {2, false, {}}}};
    std::map<uint64_t, GuestFile> files;
    std::map<uint64_t, uint64_t> map_allocations;
    std::map<uint64_t, GuestMappingPage> map_pages;
    std::map<std::tuple<uint64_t, uint64_t, uint64_t>, std::weak_ptr<SharedFilePage>> map_file_pages;
    std::map<uint64_t, GuestDirectory> directories;
    std::map<uint64_t, std::shared_ptr<GuestFileTree>> file_trees;
    std::map<uint64_t, std::shared_ptr<NativeLooper>> loopers;
    std::map<uint64_t, std::shared_ptr<PosixRegex>> regexes;
    std::map<std::string, uint64_t, std::less<>> strings;
    std::map<std::string, uint64_t, std::less<>> environment;
    std::function<std::optional<GuestMountedFile>(std::string_view)> find_guest_file;
#ifndef __EMSCRIPTEN__
    std::function<std::string(std::string_view)> map_app_data_path;
    std::function<std::string(std::string_view)> unmap_app_data_path;
#endif
    std::function<std::optional<std::string_view>(std::string_view)> read_system_property;
    std::function<std::vector<std::string>()> list_system_properties;
    std::map<uint64_t, GuestProperty> property_handles;
    std::optional<std::array<uint64_t, 2>> core_limits;
    std::map<int, std::array<uint64_t, 3>> signals;
    std::set<uint64_t> locales;
    uint64_t stdio = 0, environ = 0, environ_array = 0, localeconv = 0, setlocale = 0;
    uint64_t timezone = 0, daylight = 0, tzname = 0;
    uint64_t strtok_save = 0, tm = 0, ctime = 0, passwd = 0, servent = 0, tmpnam = 0;
    std::string abort_message;
    std::string log_tag;
    std::string cwd;
    bool finalizing_process = false;
    int log_mask = 0xff;
    uint32_t random = 1;
    ~BionicState();
    void FlushSharedMappings(bool preferences_only = false) noexcept;
    int FlushSharedFile(int fd) noexcept;
};

struct GuestBuffer {
    wa_dbt& dbt;
    uint64_t address;
    explicit GuestBuffer(wa_dbt& dbt, size_t size) : dbt(dbt), address(AllocateGuest(dbt, size)) {
        if (!address)
            throw GuestFault{WA_ERR_NOMEM};
    }
    ~GuestBuffer() { FreeGuest(dbt, address); }
    GuestBuffer(const GuestBuffer&) = delete;
    GuestBuffer& operator=(const GuestBuffer&) = delete;
};

struct Builtin {
    const char* name;
    wa_host_symbol_fn function;
};

#ifdef __EMSCRIPTEN__
// A declined fast call must leave guest state unchanged. It can then run as a
// normal host thunk, outside the MMU lock, with the full host call context.
struct FastHostCall {
    wa_dbt& dbt;
    softmmu::CpuAccess& memory;
    softmmu::Iotlb& tlb;
    const uint64_t* args; // Core register arguments, four on ARM32 and eight on ARM64.
    void* user = nullptr;
    uint64_t result = 0;
    const uint8_t* fp_arg = nullptr;
    const uint8_t* fp_arg2 = nullptr;
    std::optional<uint32_t> fp_result;

    const uint8_t* ResidentRead(uint64_t address, uint64_t size) const noexcept;
    uint8_t* ResidentWrite(uint64_t address, uint64_t size) const noexcept;
    bool ReadU32(uint64_t address, uint32_t& word) const noexcept;

  private:
    uint8_t* Resident(uint64_t address, uint64_t size, bool write) const noexcept;
};

void RegisterFastHost(wa_dbt& dbt, std::string_view name, FastHostFn function,
                      std::string_view soname = "libc.so");
void RegisterFastHost(wa_dbt& dbt, uint64_t stub, FastHostFn function);
#endif

template <void (*Function)(wa_host_call_ctx_t&)> int32_t Dispatch(wa_host_call_ctx_t* ctx, void*) {
    try {
        Function(*ctx);
        return WA_OK;
    } catch (const GuestFault& fault) {
        return fault.status;
    }
}

void Register(wa_dbt& dbt, std::string_view library, std::span<const Builtin> bindings);
void RegisterPthread(wa_dbt& dbt);
void RegisterStdio(wa_dbt& dbt);
void RegisterLocale(wa_dbt& dbt);
void RegisterPosix(wa_dbt& dbt);
void RegisterFiles(wa_dbt& dbt);
void RegisterMappings(wa_dbt& dbt);
void RegisterNetwork(wa_dbt& dbt);
void RegisterStrings(wa_dbt& dbt);
void RegisterHeap(wa_dbt& dbt);
void RegisterLegacyCppHeap(wa_dbt& dbt);
void RegisterMath(wa_dbt& dbt);
void RegisterDynamicLinker(wa_dbt& dbt);
void RegisterGraphics(wa_dbt& dbt);
void RegisterNativeLooper(wa_dbt& dbt);
void DropThreadLooper(wa_dbt& dbt);
void DropDescriptorFromLoopers(wa_dbt& dbt, int descriptor);
void RefreshTimers(wa_dbt& dbt);
bool HandleTimerFdSyscall(wa_host_call_ctx_t& ctx, uint64_t number);
void RegisterGuestJumps(wa_dbt& dbt);

int GuestErrno(int host_error);
int HostErrno(int guest_error);
uint64_t ErrnoAddress(wa_dbt& dbt);
void SetErrno(wa_dbt& dbt, int guest_error);
void PosixResult(wa_host_call_ctx_t& ctx, int64_t result);
int HostFd(const wa_dbt& dbt, uint64_t descriptor);
std::optional<GuestMountedFile> FindMountedFile(const wa_dbt& dbt, std::string_view path);
int OpenMountedFile(const GuestMountedFile& file, int flags);
int AdoptFd(wa_dbt& dbt, int host, bool owned = true, int minimum = 0);
int CloseFd(wa_dbt& dbt, int descriptor);
void StorePipe(wa_host_call_ctx_t& ctx, int read_end, int write_end, uint64_t destination);
#ifdef __EMSCRIPTEN__
void WakeLocalReaders(wa_dbt& dbt, int descriptor);
#else
inline void WakeLocalReaders(wa_dbt&, int) {}
#endif
std::shared_ptr<GuestEvent> EventFor(const wa_dbt& dbt, int descriptor);
std::shared_ptr<GuestEpoll> EpollFor(const wa_dbt& dbt, int descriptor);
void RemoveEpollInterests(wa_dbt& dbt, int descriptor);
void Fail(wa_host_call_ctx_t& ctx, int host_error);
std::string GuestPath(const wa_host_call_ctx_t& ctx, uint64_t address);
uint64_t CopyString(wa_dbt& dbt, std::string_view text);
uint64_t InternString(wa_dbt& dbt, std::string_view text);

GuestThread* FindThread(wa_dbt& dbt, uint64_t id);
int32_t StartThread(wa_dbt& dbt, GuestThread& thread, uint64_t routine, uint64_t argument);
void ReleaseThread(wa_dbt& dbt, GuestThread& thread);
enum class WorkerSelection { Any, Expedited, Io, Deadline };
bool RunReadyWorker(wa_dbt& dbt, WorkerSelection selection = WorkerSelection::Any,
                    bool allow_callbacks = true, Deadline deadline = kNoDeadline);
Deadline NextWorkerWakeup(const wa_dbt& dbt, bool allow_callbacks = true);
uint64_t Wake(wa_dbt& dbt, WaitKind kind, uint64_t address, bool all = true);
#ifdef __EMSCRIPTEN__
void NoteWorkerWake(wa_dbt& dbt, GuestThread& thread);
bool PumpBrowserCriticalWorkers(wa_dbt& dbt, bool allow_callbacks, Deadline limit);
bool HasReactorDeadline(const wa_dbt& dbt, Deadline now);
bool HasDeadlineHandoff(const wa_dbt& dbt, Deadline now);
#endif
int Park(wa_dbt& dbt, WaitKind kind, uint64_t address, Deadline deadline = kNoDeadline);
Deadline GuestDeadline(const GuestMemory& mem, uint64_t address, bool monotonic);
void Yield(wa_dbt& dbt);
uint64_t ThreadPointer(wa_dbt& dbt);
uint64_t ThreadTls(wa_dbt& dbt, const LoadedImage& image);
void InitializeThreadTls(wa_dbt& dbt, GuestThread& thread, const LoadedImage& image);
const LoadedImage* ImageContaining(const wa_dbt& dbt, uint64_t address);
void WriteGuestTm(wa_dbt& dbt, uint64_t address, const struct tm& value);
struct tm ReadGuestTm(const GuestMemory& memory, uint64_t address);

// Use the guest's word size when decoding C long/time_t on ARMv7.
inline int64_t SignedWord(const GuestMemory& mem, uint64_t value) {
    return mem.width() == 4 ? static_cast<int32_t>(value) : static_cast<int64_t>(value);
}

} // namespace wa::dbt
