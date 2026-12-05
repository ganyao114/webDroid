#include "hybrid_native_runtime.h"
#include "../softmmu_opfs/boot_profile.h"

#include "apk_entry_reader.h"
#include "bionic_internal.h"
#include "dbt_internal.h"
#include "native_workers.h"
#include "elf_image.h"
#include "guest_media.h"
#include "guest_zlib.h"
#include "hybrid_jni_bridge.h"
#include "gles_host_bridge.h"
#include "android-base/unique_fd.h"
#include "ziparchive/zip_archive.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <iomanip>
#include <limits>
#include <sstream>
#include <shared_mutex>
#include <stdexcept>
#include <sys/stat.h>
#include <unistd.h>

#ifdef __EMSCRIPTEN__
#include <zlib.h>
#endif

namespace wa::system {
namespace {

using dbt::CheckGuest;
using dbt::GuestFault;
using dbt::GuestMemory;

constexpr std::array kArchitectures{WA_ARCH_ARM64, WA_ARCH_ARM32};
constexpr std::string_view kPlatformLibraries[]{
    "libc.so", "libdl.so", "libm.so", "liblog.so", "libz.so", "libandroid.so",
    "libjnigraphics.so", "libEGL.so", "libGLESv2.so", "libGLESv3.so", "libOpenSLES.so", "libmediandk.so",
    "libOpenMAXAL.so",
};
constexpr uint64_t kFirstImage = 0x10000000;
constexpr uint64_t kProcessHandle = 1;
constexpr size_t kDlErrorCapacity = 4096;

std::string_view Abi(wa_guest_arch_t arch) {
    return arch == WA_ARCH_ARM64 ? "arm64-v8a" : "armeabi-v7a";
}

std::string_view ExtractedAbi(wa_guest_arch_t arch) {
    return arch == WA_ARCH_ARM64 ? "arm64" : "arm";
}

std::string_view SystemLibraryDirectory(wa_guest_arch_t arch) {
    return arch == WA_ARCH_ARM64 ? "/system/lib64" : "/system/lib";
}

std::string EntryName(wa_guest_arch_t arch, std::string_view name) {
    return "lib/" + std::string(Abi(arch)) + "/" + std::string(name);
}

bool LibraryName(std::string_view name) {
    return name.starts_with("lib") && name.ends_with(".so") &&
        name.find_first_of("/\\") == name.npos && name.find('\0') == name.npos;
}

std::string Error(std::string_view stage, int32_t status) {
    return std::string(stage) + " (" + std::to_string(status) + ")";
}

int64_t ReadPrivateFile(int fd, void* output, size_t count, uint64_t offset) {
    auto* bytes = static_cast<uint8_t*>(output);
    size_t read = 0;
    while (read < count) {
        const auto result = pread(fd, bytes + read, count - read, static_cast<off_t>(offset + read));
        if (result < 0 && errno == EINTR) continue;
        if (result < 0) return WA_ERR_INTERNAL;
        if (result == 0) break;
        read += result;
    }
    return read;
}

#ifdef __EMSCRIPTEN__
// A native pthread can fault an ELF page while holding the SoftMMU lock.
// Snapshot private files on the MEMFS owner so those reads can run without
// a synchronous proxy. Compress each block independently to leave room in
// the fixed linear heap for the resident pages and the rest of the guest.
class PrivateElfBacking {
  public:
    PrivateElfBacking(int fd, uint64_t size) : size_(size) {
        blocks_.reserve((size + kBlockBytes - 1) / kBlockBytes);
        std::vector<uint8_t> input(kBlockBytes);
        std::vector<uint8_t> compressed(compressBound(input.size()));
        for (uint64_t offset = 0; offset < size; offset += kBlockBytes) {
            const auto length = std::min<uint64_t>(input.size(), size - offset);
            if (ReadPrivateFile(fd, input.data(), length, offset) != static_cast<int64_t>(length))
                throw std::runtime_error("Cannot read private ELF backing");
            uLongf compressed_length = compressed.size();
            const int status = compress2(compressed.data(), &compressed_length, input.data(), length, Z_BEST_SPEED);
            if (status == Z_MEM_ERROR) throw std::bad_alloc();
            if (status != Z_OK) throw std::runtime_error("Cannot compress private ELF backing");
            if (compressed_length < length) {
                blocks_.emplace_back(compressed.begin(), compressed.begin() + compressed_length);
            } else {
                blocks_.emplace_back(input.begin(), input.begin() + length);
            }
        }
    }

    int64_t Read(void* output, size_t count, uint64_t offset) const {
        std::array<uint8_t, kBlockBytes> scratch;
        auto* destination = static_cast<uint8_t*>(output);
        for (size_t read = 0; read < count;) {
            const size_t index = offset / kBlockBytes;
            const size_t start = offset % kBlockBytes;
            const size_t length = std::min<uint64_t>(kBlockBytes, size_ - index * uint64_t{kBlockBytes});
            const size_t copy = std::min(count - read, length - start);
            const auto& block = blocks_[index];
            if (block.size() == length) {
                std::memcpy(destination + read, block.data() + start, copy);
            } else {
                auto* decoded = copy == length ? destination + read : scratch.data();
                uLongf decoded_length = length;
                if (uncompress(decoded, &decoded_length, block.data(), block.size()) != Z_OK || decoded_length != length)
                    return WA_ERR_INTERNAL;
                if (decoded == scratch.data()) std::memcpy(destination + read, decoded + start, copy);
            }
            read += copy;
            offset += copy;
        }
        return count;
    }

  private:
    static constexpr size_t kBlockBytes = 64 * 1024;
    uint64_t size_;
    std::vector<std::vector<uint8_t>> blocks_;
};
#endif

class ApkArchive {
  public:
    explicit ApkArchive(std::string path) : path(std::move(path)) {
        ZipArchiveHandle handle = nullptr;
        const auto status = OpenArchive(this->path.c_str(), &handle);
        zip.reset(handle);
        if (status != 0) throw std::runtime_error(Error("Open APK for native libraries", status));
    }

    std::optional<ZipEntry64> Entry(wa_guest_arch_t arch, std::string_view name) const {
        ZipEntry64 entry{};
        if (FindEntry(zip.get(), EntryName(arch, name), &entry) != 0) return std::nullopt;
        return entry;
    }

    ApkEntryReader& File(wa_guest_arch_t arch, std::string_view name) const {
        const auto key = EntryName(arch, name);
        if (const auto found = files.find(key); found != files.end()) return *found->second;
        const auto entry = Entry(arch, name);
        if (!entry || !entry->uncompressed_length ||
                entry->uncompressed_length >= dbt::kHeapBase - kFirstImage)
            throw std::runtime_error("Missing or invalid ELF entry " + key);
        const ApkZipEntry contents{entry->offset, entry->compressed_length,
                                   entry->uncompressed_length, entry->crc32,
                                   static_cast<uint16_t>(entry->method)};
        return *files.emplace(key, std::make_unique<ApkEntryReader>(GetFileDescriptor(zip.get()), contents,
            std::span<const uint8_t>{}, &cache, key)).first->second;
    }

    std::vector<std::string> Libraries(wa_guest_arch_t arch) const {
        auto prefix = EntryName(arch, "");
        void* cookie = nullptr;
        if (StartIteration(zip.get(), &cookie, prefix, ".so") != 0)
            throw std::runtime_error("Cannot enumerate APK native libraries");
        const std::unique_ptr<void, decltype(&EndIteration)> iteration(cookie, EndIteration);
        std::vector<std::string> names;
        ZipEntry64 entry{};
        std::string_view path;
        while (Next(cookie, &entry, &path) == 0) {
            const auto name = path.substr(prefix.size());
            if (LibraryName(name)) names.emplace_back(name);
        }
        std::ranges::sort(names);
        return names;
    }

    const std::string path;
    std::unique_ptr<ZipArchive, decltype(&CloseArchive)> zip{nullptr, CloseArchive};
    mutable ApkEntryCache cache;
    mutable std::map<std::string, std::unique_ptr<ApkEntryReader>, std::less<>> files;
};

struct LibraryRequest {
    std::string_view name;
    std::optional<wa_guest_arch_t> abi;
};

std::optional<LibraryRequest> ParseLibraryPath(const ApkArchive& apk, std::string_view path) {
    if (!path.starts_with('/') || path.find('\0') != path.npos ||
        path.find("/../") != path.npos || path.find("/./") != path.npos) return std::nullopt;
    const auto slash = path.rfind('/');
    const auto name = path.substr(slash + 1);
    if (!LibraryName(name)) return std::nullopt;
    const auto parent = path.substr(0, slash);
    const auto lib_dir = parent.rfind("/lib/");
    if (lib_dir == parent.npos) return std::nullopt;
    const auto root = parent.substr(0, lib_dir);
    const auto directory = parent.substr(lib_dir + 5);
    if (!root.starts_with("/data/app/") && root != apk.path && root != apk.path + "!")
        return std::nullopt;
    for (auto arch : kArchitectures)
        if (directory == Abi(arch) || directory == ExtractedAbi(arch)) return LibraryRequest{name, arch};
    return std::nullopt;
}

class HybridNativeRuntime {
  public:
    HybridNativeRuntime(const ApkArchive& apk, wa_guest_arch_t arch, interp::JniBridge* jni)
        : apk_(apk), arch_(arch), mmu_(wa_softmmu_create(ReadElf, this), wa_softmmu_destroy),
          dbt_(wa_dbt_create(arch, mmu_.get()), wa_dbt_destroy), memory_(mmu_.get(), arch) {
        if (!dbt_) throw std::bad_alloc();
        CheckGuest(wa_hal_register_graphics_symbols(dbt_.get()));
        zlib_.Register(dbt_.get());
        media_.Register(dbt_.get());
        CheckGuest(wa_dbt_register_symbol(dbt_.get(), "libdl.so", "dlopen", DlDispatch<&HybridNativeRuntime::DlOpen>, this));
        CheckGuest(wa_dbt_register_symbol(dbt_.get(), "libdl.so", "dlsym", DlDispatch<&HybridNativeRuntime::DlSym>, this));
        CheckGuest(wa_dbt_register_symbol(dbt_.get(), "libdl.so", "dlclose", DlDispatch<&HybridNativeRuntime::DlClose>, this));
        CheckGuest(wa_dbt_register_symbol(dbt_.get(), "libdl.so", "dlerror", DlDispatch<&HybridNativeRuntime::DlError>, this));
        if (jni) {
            managed_ = &jni->Vm();
            dbt_->bionic->processor_count = managed_->ProcessorCount();
            dbt_->bionic->fds = managed_->fds;
            dbt_->bionic->map_app_data_path = [vm = managed_](auto path) { return vm->AppDataBackingPath(path); };
            dbt_->bionic->unmap_app_data_path = [vm = managed_](auto path) { return vm->AppDataGuestPath(path); };
#ifdef __EMSCRIPTEN__
            if (dbt_->bionic->browser_network) {
                dbt_->bionic->pump_wait_media = [env = jni->Env(), dbt = dbt_.get()] {
                    auto* media = MediaCodecs::Find(env);
                    if (media) {
                        media->Pump();
                        media->WakeNativeWaiters(*dbt);
                    }
                    dbt->bionic->media_playing = media && media->HasVideoStreams();
                };
            }
#endif
            for (const auto& [name, value] : jni->Vm().environment) {
                if (GetEnvironment(name) != value) SetEnvironment(name, value, true);
            }
            dbt_->bionic->find_guest_file = [&vm = jni->Vm()](std::string_view path)
                -> std::optional<dbt::GuestMountedFile> {
                auto entry = vm.FindGuestFile(path);
                if (!entry) return std::nullopt;
                return dbt::GuestMountedFile{.size = entry->size, .directory = entry->directory,
                                             .read = std::move(entry->read)};
            };
            dbt_->bionic->read_system_property = [&vm = jni->Vm()](std::string_view key)
                -> std::optional<std::string_view> {
                const auto found = vm.system_properties.find(std::string(key));
                return found == vm.system_properties.end() ? std::nullopt
                                                           : std::optional<std::string_view>(found->second);
            };
            dbt_->bionic->list_system_properties = [&vm = jni->Vm()] {
                std::vector<std::string> names;
                names.reserve(vm.system_properties.size());
                for (const auto& [name, value] : vm.system_properties) names.push_back(name);
                return names;
            };
            jni_ = std::make_unique<HybridJniBridge>(*jni, *dbt_, mmu_.get(), arch);
            media_.BindWindows(*jni_);
        }
    }

    ~HybridNativeRuntime() {
#ifdef __EMSCRIPTEN__
        dbt::StopNativeWorkers(*dbt_);
#endif
    }

    wa_guest_arch_t Arch() const { return arch_; }
    HybridJniBridge& Jni() { return *jni_; }

    void SyncFiles(bool preferences_only) noexcept {
        std::lock_guard lock(dbt_->mutex);
        dbt_->bionic->FlushSharedMappings(preferences_only);
    }

    std::optional<std::string> GetEnvironment(std::string_view name) const {
        return dbt::GetGuestEnvironment(*dbt_, name);
    }

    void SetEnvironment(std::string_view name, std::string_view value, bool overwrite) {
        try {
            dbt::SetGuestEnvironment(*dbt_, name, value, overwrite);
        } catch (const GuestFault& fault) {
            if (fault.status == WA_ERR_NOMEM) throw std::bad_alloc();
            throw std::runtime_error(Error("Update guest environment", fault.status));
        }
    }

    interp::GuestNativeStats Stats() const {
        std::lock_guard lock(dbt_->mutex);
        const auto counters =
#ifdef __EMSCRIPTEN__
            dbt_->native_workers ? dbt_->native_workers->ReadCounters() :
#endif
            dbt_->foreground;
        const auto& stats = counters.stats;
        wa_softmmu_stats_t pages{};
        wa_softmmu_get_stats(mmu_.get(), &pages);
        return {Abi(arch_), load_order_.size(), stats.host_calls, stats.reverse_callbacks, pages.demand_file_faults,
                counters.jit_tier0_exits, counters.tier0_dispatches, stats.tier0_insns,
                counters.jit_units_installed,
#ifdef __EMSCRIPTEN__
                dbt::NativeWorkerTelemetry(*dbt_)
#else
                {}
#endif
        };
    }

    interp::GuestNativeHeapStats HeapStats() const {
        const auto stats = dbt_->heap.GetPageStats();
        return {stats.heap_reserved, stats.heap_allocated};
    }

#ifdef __EMSCRIPTEN__
    bool ForegroundThreadAvailable() const { return !dbt_->bionic->main.running; }

    void PollCodecWaiters() {
        if (!dbt_->bionic->pump_wait_media) return;
        auto* media = MediaCodecs::Find(managed_->jni->Env());
        // Managed checkpoints can occur inside a long-running guest call.
        // Drain WebCodecs events and wake native decoders without entering Java.
        if (media) media->PumpNativeWaiters(*dbt_);
        dbt_->bionic->media_playing = media && media->HasVideoStreams();
    }
#endif

    std::optional<dbt::Deadline> RunReadyThreads(std::chrono::milliseconds budget, bool allow_callbacks,
                                                 interp::NativeWorkerMode mode) {
        std::lock_guard lock(dbt_->mutex);
        const bool deadline_only = mode == interp::NativeWorkerMode::Deadline ||
                                   mode == interp::NativeWorkerMode::ForegroundDeadline;
#ifdef __EMSCRIPTEN__
        if (dbt_->native_workers) {
            // The pool runs native deadline work, but a producer may still
            // need a managed or browser call before it can wake the waiter.
            using namespace std::chrono_literals;
            dbt::YieldToBrowserIfNeeded();
            const bool checkpoint = mode == interp::NativeWorkerMode::Checkpoint;
            // Give startup I/O the caller's full turn. During playback, leave
            // time for the next media and managed-thread pumps.
            auto turn_budget = budget;
            if (checkpoint) turn_budget = std::min(budget, 1ms);
            else if (dbt_->bionic->media_playing) turn_budget = std::min(budget, deadline_only ? 3ms : 5ms);
            const auto end = dbt::Clock::now() + turn_budget;
            if (checkpoint || deadline_only)
                PollCodecWaiters();
            else if (dbt_->bionic->pump_wait_media)
                dbt_->bionic->pump_wait_media();
            auto selection = deadline_only ? dbt::WorkerSelection::Deadline :
                             checkpoint ? dbt::WorkerSelection::Io : dbt::WorkerSelection::Any;
            const bool nested_managed_wait = managed_ && (managed_->attached_native_callbacks || managed_->active_worker ||
                managed_->monitor_wait || managed_->foreground_message_deadline);
            const bool foreground_pump = !nested_managed_wait && (mode == interp::NativeWorkerMode::All ||
                mode == interp::NativeWorkerMode::ForegroundDeadline);
            const auto managed_wakes = managed_ ? managed_->worker_wake_order : 0;
            bool ran_handoff = false;
            // A verifier can be waiting while a Java dispatch still owns the
            // foreground. At a managed checkpoint, give its reactor one turn
            // with a resumable JNI callback budget.
            if (checkpoint && allow_callbacks && !dbt::CurrentThread(*dbt_)->running &&
                dbt::RunReadyWorker(*dbt_, dbt::WorkerSelection::Reactor, true, end) &&
                managed_ && managed_->worker_wake_order != managed_wakes) return dbt::Clock::now();
            bool run_callbacks = allow_callbacks && !checkpoint;
            while (dbt::Clock::now() < end &&
                   dbt::RunReadyWorker(*dbt_, selection, run_callbacks, end)) {
                ran_handoff = true;
                if (managed_ && managed_->worker_wake_order != managed_wakes) {
                    if (!foreground_pump) return dbt::Clock::now();
                    // A callback woke Java. Use the rest of this turn for
                    // ready I/O without entering another managed callback.
                    selection = dbt::WorkerSelection::Deadline;
                    run_callbacks = false;
                }
            }
            if (managed_ && managed_->worker_wake_order != managed_wakes) return dbt::Clock::now();
            if (deadline_only) return ran_handoff ? std::optional(dbt::Clock::now()) : std::nullopt;
            // A synchronous Java waiter can depend on a native producer that
            // has not needed to hand off to the foreground yet.
            const auto next = dbt_->native_workers->NextForegroundWake(
                allow_callbacks && !dbt_->defer_callbacks, mode == interp::NativeWorkerMode::ManagedWait);
            return next == dbt::kNoDeadline ? std::nullopt : std::optional(next);
        }
        const bool browser_network = dbt_->bionic->browser_network;
        const auto worker_time = dbt::Clock::now;
#else
        // The host scheduler runs guest pthreads cooperatively on one thread.
        // Charge CPU time to its quantum so host preemption cannot consume an
        // entire turn. Guest sleeps and I/O deadlines use their own wall clock.
        const auto worker_time = [] {
            struct timespec cpu{};
            if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &cpu)) return dbt::Clock::now();
            const auto used = std::chrono::seconds(cpu.tv_sec) + std::chrono::nanoseconds(cpu.tv_nsec);
            return dbt::Deadline(std::chrono::duration_cast<dbt::Clock::duration>(used));
        };
#endif
        // Leave time for layout and composition at 60 Hz while giving native
        // network, decoder, and audio workers time to meet their deadlines.
        const auto start = worker_time();
#ifdef __EMSCRIPTEN__
        if (mode == interp::NativeWorkerMode::Checkpoint) {
            PollCodecWaiters();
            if (browser_network && dbt::PumpBrowserCriticalWorkers(*dbt_, false, start + budget))
                return dbt::Clock::now();
            return std::nullopt;
        }
        const bool reactor_deadline = browser_network && dbt::HasReactorDeadline(*dbt_, start);
        const bool deadline_handoff = reactor_deadline || (browser_network && dbt::HasDeadlineHandoff(*dbt_, start));
        const bool foreground_deadline = mode == interp::NativeWorkerMode::ForegroundDeadline;
        if (deadline_only && !(foreground_deadline ? reactor_deadline : deadline_handoff)) return std::nullopt;
        if (browser_network) dbt::YieldToBrowserIfNeeded();
        const auto* managed = browser_network ? managed_ : nullptr;
        const bool nested_managed_wait = managed && (managed->attached_native_callbacks || managed->active_worker ||
            managed->monitor_wait || managed->foreground_message_deadline);
        // Give a pending reactor more of the foreground worker turn while
        // still returning to Java and the frame pump once per turn.
        if (reactor_deadline && !foreground_deadline && !nested_managed_wait && allow_callbacks)
            budget = std::max(budget, std::chrono::milliseconds(12));
        const auto burst = browser_network ? budget : std::chrono::milliseconds(20);
        if (dbt_->bionic->pump_wait_media) dbt_->bionic->pump_wait_media();
        const auto condition_wakes = dbt_->bionic->condition_wakes;
        constexpr unsigned slice_limit = 256;
#else
        if (mode == interp::NativeWorkerMode::Checkpoint) return std::nullopt;
        constexpr bool browser_network = false;
        constexpr auto burst = std::chrono::milliseconds(10);
        constexpr unsigned slice_limit = 64;
#endif
        const auto deadline = start + budget;
        if (deadline_only && !browser_network) return std::nullopt;
        const auto burst_deadline = allow_callbacks && !deadline_only ? start + std::max(budget, burst) : deadline;
#ifdef __EMSCRIPTEN__
        bool ran_worker = false;
        auto next_socket_turn = start;
#endif
        // A JNI callback can wait in Java for a different pthread. The DBT
        // scheduler skips threads whose suspended native calls are on the stack.
        for (unsigned slice = 0; slice < slice_limit; ++slice) {
#ifdef __EMSCRIPTEN__
            // Let the browser present the last committed frame during the
            // native turn. The foreground worker serializes new guest frames.
            if (browser_network) dbt::YieldToBrowserIfNeeded();
#endif
            const auto now = worker_time();
            auto limit = burst_deadline;
            auto selection = deadline_only ? dbt::WorkerSelection::Deadline : dbt::WorkerSelection::Any;
#ifdef __EMSCRIPTEN__
            const bool reactor_pending = foreground_deadline && dbt::HasReactorDeadline(*dbt_, now);
            // During a foreground reactor turn, the scheduler tries deadline
            // dependencies first and polls again after each bounded fallback.
            if (reactor_pending) selection = dbt::WorkerSelection::Any;
            if (managed && managed->NextThreadWakeup().value_or(dbt::kNoDeadline) <= now) {
                // A timed native producer can unblock a synchronous Java wait.
                // Give it the regular budget while that Java stack is blocked.
                limit = deadline;
                if (nested_managed_wait && !deadline_handoff) {
                    // Pending socket I/O can keep a managed wait from finishing.
                    // Limit ordinary work and reserve the rest of the turn for I/O.
                    const auto managed_limit = start + interp::Runtime::kManagedWaitSlice / 2;
                    if (now < managed_limit) limit = std::min(limit, managed_limit);
                    else selection = dbt::WorkerSelection::Io;
                }
            }
            const auto managed_wakes = managed ? managed->worker_wake_order : 0;
#endif
            if (now >= limit) break;
            if (now >= deadline)
                selection = browser_network ? dbt::WorkerSelection::Io : dbt::WorkerSelection::Expedited;
            bool ran_slice = false;
#ifdef __EMSCRIPTEN__
            if (reactor_pending && now >= next_socket_turn) {
                next_socket_turn = now + std::chrono::milliseconds(8);
                ran_slice = dbt::RunReadyWorker(*dbt_, dbt::WorkerSelection::Io, allow_callbacks,
                                               std::min(limit, now + std::chrono::milliseconds(2)));
            }
#endif
            if (!ran_slice) ran_slice = dbt::RunReadyWorker(*dbt_, selection, allow_callbacks, limit);
#ifdef __EMSCRIPTEN__
            if (!ran_slice && reactor_pending && ran_worker) {
                // A reactor that just parked can be waiting on the independent
                // network bridge. Give its signal a chance before yielding to layout.
                const auto signal = dbt::BrowserNetworkSignal();
                dbt::WaitForBrowserNetwork(*dbt_, signal, std::min(limit, now + std::chrono::milliseconds(1)));
                continue;
            }
#endif
            if (!ran_slice) break;
#ifdef __EMSCRIPTEN__
            ran_worker = true;
            // An attached pthread can post a Java task while draining native I/O.
            if ((!deadline_only || foreground_deadline) && managed && managed->worker_wake_order != managed_wakes) break;
            if (deadline_only && nested_managed_wait && condition_wakes != dbt_->bionic->condition_wakes) break;
#endif
        }
        if (deadline_only) {
#ifdef __EMSCRIPTEN__
            if (ran_worker) return dbt::Clock::now();
#endif
            return std::nullopt;
        }
        const auto wakeup = dbt::NextWorkerWakeup(*dbt_, allow_callbacks);
        return wakeup == dbt::kNoDeadline ? std::nullopt : std::optional{wakeup};
    }

#ifdef __EMSCRIPTEN__
    std::optional<int32_t> ObserveBrowserNetwork() const {
        if (!dbt_->bionic->browser_network) return std::nullopt;
        return dbt::BrowserNetworkSignal();
    }

    void WaitForBrowserNetwork(int32_t observed, dbt::Deadline until) {
        dbt::WaitForBrowserNetwork(*dbt_, observed, until);
    }
#endif

    std::vector<interp::GuestNativeImage> Images() const {
        std::vector<interp::GuestNativeImage> images;
        for (const auto& [name, library] : libraries_) {
            using State = Library::JavaState;
            std::string_view jni = "not_requested";
            switch (library.java_state) {
            case State::Uninitialized: break;
            case State::Initializing: jni = "running"; break;
            case State::Ready: jni = library.has_on_load ? "returned" : "absent"; break;
            case State::Failed: jni = "failed"; break;
            }
            images.push_back({name, library.base, jni, library.host_calls, library.callbacks,
                              library.error.empty() ? library.java_error : library.error});
        }
        return images;
    }

    std::string ProcessMaps() const {
        std::ostringstream text;
        text << std::hex << std::setfill('0');
        const auto range = [&](uint64_t address, size_t length, uint64_t offset, uint32_t prot,
                               std::string_view path) {
            text << std::setw(8) << address << '-' << std::setw(8) << address + length << ' '
                 << ((prot & WA_PROT_READ) ? 'r' : '-') << ((prot & WA_PROT_WRITE) ? 'w' : '-')
                 << ((prot & WA_PROT_EXEC) ? 'x' : '-') << "p " << std::setw(8) << offset
                 << " 00:00 0";
            if (!path.empty()) text << ' ' << path;
            text << '\n';
        };
        for (const auto& image : dbt_->images) {
            const auto path = image.filename.starts_with('/') ? image.filename
                : apk_.path + "!/" + EntryName(arch_, image.filename);
            for (const auto& mapping : image.mappings) {
                const auto rounded = dbt::AlignUp(mapping.valid, WA_PAGE_SIZE);
                if (rounded) range(mapping.address, rounded, mapping.offset, mapping.prot, path);
                if (mapping.length > rounded)
                    range(mapping.address + rounded, mapping.length - rounded, 0, mapping.prot, {});
            }
        }
        const auto& main = dbt_->bionic->main;
        if (main.stack_base)
            range(main.stack_base + WA_PAGE_SIZE, main.stack_size, 0, WA_PROT_READ | WA_PROT_WRITE, "[stack]");
        return text.str();
    }

    std::string LoadForJava(std::string_view name) {
        auto& library = LoadImage(name);
        if (!library.error.empty()) return library.error;
        if (library.java_state != Library::JavaState::Uninitialized) return library.java_error;
        jni_->AddImage(library.base);
        library.java_state = Library::JavaState::Initializing;
        const LoadCounters counters(dbt_.get(), library);
        try {
            if (const auto on_load = dbt::FindElfSymbolInScope(*dbt_, library.base, "JNI_OnLoad")) {
                library.has_on_load = true;
                const BootProfile::LibraryCall profile(name, &BootProfile::Library::jni_on_load,
                                                       dbt::Counters(*dbt_).stats.insns_executed);
                library.java_error = jni_->OnLoad(on_load);
            }
        } catch (const GuestFault& fault) {
            library.java_error = Error("Initialize guest JNI", fault.status);
        } catch (...) {
            jni_->RemoveImage(library.base);
            library.java_state = Library::JavaState::Uninitialized;
            throw;
        }
        if (!library.java_error.empty()) {
            jni_->RemoveImage(library.base);
            library.java_state = Library::JavaState::Failed;
            return library.java_error;
        }
        library.java_state = Library::JavaState::Ready;
        return {};
    }

    bool HasPlatformLibrary(std::string_view name) const { return Virtual(name); }

    void Shutdown() noexcept {
        // OnUnload may run JNI, so keep the bridge, mappings, and APK alive.
        if (jni_) {
            const auto count = load_order_.size();
            for (size_t i = count; i-- > 0;) {
                const auto& library = *load_order_[i];
                if (library.java_state != Library::JavaState::Ready) continue;
                try {
                    if (const auto on_unload = dbt::FindElfSymbolInScope(*dbt_, library.base, "JNI_OnUnload"))
                        jni_->OnUnload(on_unload);
                } catch (...) {
                    // A failure in one finalizer cannot prevent teardown.
                }
            }
        }
        dbt::RunExitHandlers(*dbt_);
    }

    std::vector<NativeLibraryProbe> Probe(std::span<const NativeProbeRequest> requests) {
        std::vector<NativeLibraryProbe> report;
        std::map<std::string, dbt::ElfInfo, std::less<>> images;
        for (const auto& name : apk_.Libraries(arch_)) {
            auto& entry = report.emplace_back();
            entry.name = name;
            auto& image = images[name];
            entry.elf_status = dbt::InspectElf(arch_, apk_.File(arch_, name).Elf(), image, true);
            entry.needed = image.needed;
            if (entry.elf_status != WA_OK) entry.load_error = Error("Inspect ELF", entry.elf_status);
        }

        for (auto& entry : report) {
            if (entry.elf_status != WA_OK) continue;
            const auto& image = images.at(entry.name);
            std::vector<std::string> scope = image.needed;
            for (size_t i = 0; i < scope.size(); ++i) {
                const auto match = images.find(scope[i]);
                if (match == images.end()) continue;
                for (const auto& dependency : match->second.needed)
                    if (std::ranges::find(scope, dependency) == scope.end()) scope.push_back(dependency);
            }
            for (const auto& needed : image.needed) {
                if (!images.contains(needed) && !Virtual(needed)) entry.missing_libraries.push_back(needed);
            }
            for (const auto& symbol : image.imports) {
                const auto available = std::ranges::any_of(scope, [&](const auto& dep) {
                    const auto match = images.find(dep);
                    return (match != images.end() && std::ranges::binary_search(match->second.exports, symbol.name)) ||
                        dbt::FindVirtualSymbol(*dbt_, dep, symbol.name);
                });
                if (available) entry.resolved.push_back(symbol.name);
                else if (symbol.weak) entry.weak_undefined.push_back(symbol.name);
                else entry.missing.push_back(symbol.name);
            }
            auto& loaded = LoadImage(entry.name);
            entry.mapped_base = loaded.base;
            entry.load_error = loaded.error;
        }
        for (const auto& request : requests) {
            auto entry = std::ranges::find(report, request.library, &NativeLibraryProbe::name);
            if (entry == report.end()) continue;
            auto& probe = entry->entrypoints.emplace_back();
            probe.name = request.symbol;
            if (!entry->mapped_base) {
                probe.diagnostic = entry->load_error;
                continue;
            }
            probe.address = request.action == NativeProbeAction::CallJniOnLoad
                ? dbt::FindElfSymbolInScope(*dbt_, entry->mapped_base, request.symbol)
                : dbt::FindElfSymbol(*dbt_, entry->mapped_base, request.symbol);
            if (!probe.address) {
                probe.diagnostic = "Guest export is missing";
            } else if (request.action == NativeProbeAction::CallString) {
                uint64_t value = 0;
                const auto status = wa_dbt_call(dbt_.get(), probe.address, nullptr, 0, &value);
                if (status != WA_OK)
                    probe.diagnostic = Error("Guest call at PC " + std::to_string(dbt::Counters(*dbt_).last_pc), status);
                else if (!value)
                    probe.diagnostic = "Guest function returned NULL";
                else {
                    try {
                        probe.value = memory_.String(value, 4096);
                    } catch (const GuestFault& fault) {
                        probe.diagnostic = Error("Read guest result string", fault.status);
                    }
                }
            } else if (request.action == NativeProbeAction::CallJniOnLoad) {
                if (request.symbol != "JNI_OnLoad") probe.diagnostic = "Expected JNI_OnLoad";
                else if (!jni_) probe.diagnostic = "JNI_OnLoad requires a guest JavaVM";
                else probe.diagnostic = LoadForJava(entry->name);
            }
        }
        return report;
    }

  private:
    struct Library {
        enum class JavaState { Uninitialized, Initializing, Ready, Failed };
        dbt::ElfInfo info;
        ApkEntryReader* file = nullptr;
        uint64_t private_size = 0;
#ifdef __EMSCRIPTEN__
        std::optional<PrivateElfBacking> private_backing;
#else
        android::base::unique_fd private_file;
#endif
        uint64_t base = 0;
        uint32_t file_id = 0;
        std::string error, java_error;
        JavaState java_state = JavaState::Uninitialized;
        uint64_t host_calls = 0, callbacks = 0;
        bool has_on_load = false;
    };

    struct LoadCounters {
        wa_dbt_t* dbt;
        Library& library;
        wa_dbt_stats_t before{};

        LoadCounters(wa_dbt_t* dbt, Library& library) : dbt(dbt), library(library) {
            wa_dbt_get_stats(dbt, &before);
        }
        ~LoadCounters() {
            wa_dbt_stats_t after{};
            wa_dbt_get_stats(dbt, &after);
            library.host_calls += after.host_calls - before.host_calls;
            library.callbacks += after.reverse_callbacks - before.reverse_callbacks;
        }
    };

    static int64_t ReadElf(void* self, uint32_t id, void* output, size_t count, uint64_t offset) {
        const auto& runtime = *static_cast<const HybridNativeRuntime*>(self);
        std::shared_lock lock(runtime.files_mutex_);
        const auto found = runtime.files_.find(id);
        if (found == runtime.files_.end()) return WA_ERR_NOENT;
        const auto& library = *found->second;
        return library.file ? library.file->Read(output, count, offset)
                            : ReadPrivateElf(found->second, 0, output, count, offset);
    }

    static int64_t ReadPrivateElf(void* user, uint32_t, void* output, size_t count, uint64_t offset) {
        const auto& library = *static_cast<Library*>(user);
        if (offset >= library.private_size) return 0;
        count = std::min<uint64_t>(count, library.private_size - offset);
#ifdef __EMSCRIPTEN__
        return library.private_backing->Read(output, count, offset);
#else
        return ReadPrivateFile(library.private_file.get(), output, count, offset);
#endif
    }

    Library& LoadImage(std::string_view name, android::base::unique_fd private_file = {}, uint64_t size = 0) {
        const auto [it, inserted] = libraries_.try_emplace(std::string(name));
        auto& library = it->second;
        if (!inserted) return library;

        // A pending entry distinguishes dependency cycles from a completed load.
        library.error = std::string(name) + ": cyclic ELF dependency";
        try {
            if (private_file.ok()) {
                library.private_size = size;
#ifdef __EMSCRIPTEN__
                library.private_backing.emplace(private_file.get(), size);
#else
                library.private_file = std::move(private_file);
#endif
            } else {
                library.file = &apk_.File(arch_, name);
            }
            LoadNewImage(name, library);
        } catch (const std::exception& exception) {
            library.error = std::string(name) + ": " + exception.what();
        }
        return library;
    }

    void LoadNewImage(std::string_view name, Library& library) {
        if (depth_ >= 64) throw std::runtime_error("Too many nested ELF dependencies");
        struct Depth {
            unsigned& depth;
            explicit Depth(unsigned& depth) : depth(depth) { ++depth; }
            ~Depth() { --depth; }
        } depth(depth_);
        constexpr bool read_ahead =
#ifdef __EMSCRIPTEN__
            true;
#else
            false;
#endif
        const auto image = library.file ? library.file->Elf() :
            dbt::ElfFile(library.private_size, ReadPrivateElf, &library, 0, read_ahead);
        auto status = dbt::InspectElf(arch_, image, library.info);
        if (status != WA_OK) throw std::runtime_error(Error("Inspect ELF", status));

        for (const auto& needed : library.info.needed) {
            if (needed == name) continue;
            if (LibraryName(needed) && apk_.Entry(arch_, needed)) {
                const auto& dependency = LoadImage(needed);
                if (!dependency.error.empty())
                    throw std::runtime_error("DT_NEEDED " + dependency.error);
            } else if (!Virtual(needed)) {
                throw std::runtime_error("DT_NEEDED library unavailable: " + needed);
            }
        }

        const uint64_t bias = dbt::AlignUp(next_bias_, library.info.alignment);
        if (bias >= dbt::kHeapBase || library.info.end > dbt::kHeapBase - bias)
            throw std::runtime_error("ELF address space exhausted");
        next_bias_ = bias + library.info.end;
        library.file_id = next_file_id_++;
        {
            std::lock_guard lock(files_mutex_);
            files_.emplace(library.file_id, &library);
        }
        const auto remove_file = [&] {
            std::lock_guard lock(files_mutex_);
            files_.erase(library.file_id);
        };
        std::string detail;
        try {
            const LoadCounters counters(dbt_.get(), library);
            status = dbt::LoadElf(*dbt_, library.file_id, image, bias, name, library.base, &detail);
            if (managed_) managed_->CheckProcessExit();
        } catch (...) {
            remove_file();
            throw;
        }
        if (status != WA_OK) {
            remove_file();
            throw std::runtime_error(Error(detail.empty() ? "Map or relocate ELF" : detail, status));
        }
        load_order_.push_back(&library);
        library.error.clear();
    }

    bool Virtual(std::string_view name) const {
        return dbt::IsVirtualLibrary(*dbt_, name);
    }

    template<uint64_t (HybridNativeRuntime::*Op)(const wa_host_call_ctx_t&)>
    static int32_t DlDispatch(wa_host_call_ctx_t* ctx, void* self) {
        try {
            ctx->ret0 = (static_cast<HybridNativeRuntime*>(self)->*Op)(*ctx);
            return WA_OK;
        } catch (const GuestFault& fault) {
            return fault.status;
        } catch (const std::bad_alloc&) {
            return WA_ERR_NOMEM;
        }
    }

    uint64_t DlFailure(std::string text, uint64_t result = 0) {
        dl_error_ = std::move(text);
        return result;
    }

    struct DlHandle {
        uint64_t base = 0;
        std::string name;
        size_t references = 0;
    };

    uint64_t OpenHandle(uint64_t base, std::string_view name) {
        const auto id = base ? base : name.empty() ? kProcessHandle : virtual_handles_.size() + 2;
        const auto handle = !base && !name.empty()
            ? virtual_handles_.try_emplace(std::string(name), id).first->second
            : id;
        auto& entry = dl_handles_.try_emplace(handle, DlHandle{base, std::string(name)}).first->second;
        ++entry.references;
        return handle;
    }

    uint64_t OpenPrivateLibrary(const std::string& path) {
        // Resolve links before opening, keeping native library loads inside this app's data directory.
        const auto backing = managed_->AppDataBackingPath(path);
        const auto backing_root = managed_->AppDataBackingPath(managed_->app_data_directory);
        std::unique_ptr<char, decltype(&std::free)> root(
            realpath(backing_root.c_str(), nullptr), std::free);
        std::unique_ptr<char, decltype(&std::free)> resolved(realpath(backing.c_str(), nullptr), std::free);
        if (!root || !resolved) return DlFailure("dlopen: library unavailable: " + path);
        const std::string_view canonical(resolved.get());
        const std::string_view directory(root.get());
        if (!canonical.starts_with(directory) || canonical.size() <= directory.size() ||
            canonical[directory.size()] != '/') return DlFailure("dlopen: unsupported library path " + path);
        const auto name = managed_->AppDataGuestPath(canonical);
        if (auto entry = libraries_.find(name); entry != libraries_.end()) {
            const auto& library = entry->second;
            return library.error.empty() ? OpenHandle(library.base, name) : DlFailure(library.error);
        }
        android::base::unique_fd fd(open(resolved.get(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
        struct stat status{};
        if (!fd.ok() || fstat(fd.get(), &status) || !S_ISREG(status.st_mode) || status.st_size <= 0 ||
            static_cast<uint64_t>(status.st_size) >= dbt::kHeapBase - kFirstImage)
            return DlFailure("dlopen: invalid library file " + path);
        const auto& library = LoadImage(name, std::move(fd), status.st_size);
        return library.error.empty() ? OpenHandle(library.base, name) : DlFailure(library.error);
    }

    uint64_t DlOpen(const wa_host_call_ctx_t& ctx) {
        if (!ctx.args[0]) return OpenHandle(0, {});
        const auto path = memory_.String(ctx.args[0]);
        std::string_view name = path;
        const auto explicit_path = path.starts_with('/');
        if (explicit_path) {
            if (auto request = ParseLibraryPath(apk_, path); request && request->abi == arch_) {
                name = request->name;
            } else if (managed_ && managed_->IsAppDataPath(path)) {
                return OpenPrivateLibrary(path);
            } else if (path.starts_with("/system/lib/") || path.starts_with("/system/lib64/")) {
                name = std::string_view(path).substr(path.rfind('/') + 1);
                if (Virtual(name)) return OpenHandle(0, name);
                return DlFailure("dlopen: unknown system library " + path);
            } else {
                return DlFailure("dlopen: unsupported library path " + path);
            }
        }
        if (LibraryName(name) && apk_.Entry(arch_, name)) {
            const auto& library = LoadImage(name);
            return library.error.empty() ? OpenHandle(library.base, name) : DlFailure(library.error);
        }
        return Virtual(name) ? OpenHandle(0, name) : DlFailure("dlopen: library unavailable: " + path);
    }

    uint64_t DlSym(const wa_host_call_ctx_t& ctx) {
        const auto name = memory_.String(ctx.args[1]);
        const auto handle = ctx.args[0];
        const auto entry = dl_handles_.find(handle);
        const bool open = entry != dl_handles_.end() && entry->second.references;
        const auto default_handle = arch_ == WA_ARCH_ARM64 ? uint64_t{0} : uint64_t{UINT32_MAX};
        uint64_t address = 0;
        if (handle == default_handle || (handle == kProcessHandle && open)) {
            address = dbt::FindElfSymbol(*dbt_, 0, name);
            if (!address) address = dbt::FindVirtualSymbol(*dbt_, {}, name);
        } else if (open) {
            address = entry->second.base ? dbt::FindElfSymbolInScope(*dbt_, entry->second.base, name)
                                         : dbt::FindVirtualSymbol(*dbt_, entry->second.name, name);
        } else {
            return DlFailure("dlsym: invalid library handle");
        }
        return address ? address : DlFailure("dlsym: symbol unavailable: " + name);
    }

    uint64_t DlClose(const wa_host_call_ctx_t& ctx) {
        const auto entry = dl_handles_.find(ctx.args[0]);
        if (entry == dl_handles_.end() || !entry->second.references)
            return DlFailure("dlclose: invalid library handle", UINT32_MAX);
        // The Java process retains loaded images until shutdown.
        --entry->second.references;
        return 0;
    }

    uint64_t DlError(const wa_host_call_ctx_t&) {
        if (dl_error_.empty()) return 0;
        if (!dl_error_address_) dl_error_address_ = dbt::AllocateGuest(*dbt_, kDlErrorCapacity);
        if (!dl_error_address_) throw GuestFault{WA_ERR_NOMEM};
        auto error = std::exchange(dl_error_, {});
        if (error.size() >= kDlErrorCapacity) error.resize(kDlErrorCapacity - 1);
        memory_.Write(dl_error_address_, error.c_str(), error.size() + 1);
        return dl_error_address_;
    }

    const ApkArchive& apk_;
    interp::Runtime* managed_ = nullptr;
    const wa_guest_arch_t arch_;
    std::map<std::string, Library, std::less<>> libraries_;
    mutable wa::SharedMutex files_mutex_;
    std::map<uint32_t, Library*> files_;
    std::vector<Library*> load_order_;
    std::map<std::string, uint64_t, std::less<>> virtual_handles_;
    std::map<uint64_t, DlHandle> dl_handles_;
    uint64_t next_bias_ = kFirstImage, dl_error_address_ = 0;
    uint32_t next_file_id_ = 1;
    unsigned depth_ = 0;
    std::string dl_error_;
    std::unique_ptr<wa_softmmu_t, decltype(&wa_softmmu_destroy)> mmu_;
    std::unique_ptr<wa_dbt_t, decltype(&wa_dbt_destroy)> dbt_;
    GuestMemory memory_;
    GuestZlib zlib_;
    GuestMedia media_;
    std::unique_ptr<HybridJniBridge> jni_;
};

class ApkNativeLibraries final : public interp::GuestNativeLibraries {
  public:
    ApkNativeLibraries(JNIEnv* env, std::shared_ptr<const ApkArchive> apk)
        : jni_(interp::JniBridge::From(env)), apk_(std::move(apk)) {
        for (const auto& [name, value] : dbt::kAndroidEnvironment)
            jni_.Vm().environment.try_emplace(std::string(name), value);
    }

    std::string FindLibrary(std::string_view name) override {
        if (name.empty() || name.find_first_of("/\\") != name.npos || name.find('\0') != name.npos)
            return {};
        const auto filename = "lib" + std::string(name) + ".so";
        if (const auto arch = Select(filename, {})) return apk_->path + "!/" + EntryName(*arch, filename);
        if (std::ranges::find(kPlatformLibraries, filename) != std::end(kPlatformLibraries)) {
            return std::string(SystemLibraryDirectory(PreferredArch())) + '/' + filename;
        }
        return {};
    }

    std::string Load(std::string_view path) override {
        const auto system = SystemLibraryDirectory(PreferredArch());
        if (path.starts_with(system) && path.substr(system.size()).starts_with('/')) {
            const auto name = path.substr(system.size() + 1);
            if (std::ranges::find(kPlatformLibraries, name) != std::end(kPlatformLibraries)) {
                try {
                    if (!runtime_) runtime_ = std::make_unique<HybridNativeRuntime>(*apk_, PreferredArch(), &jni_);
                    if (runtime_->HasPlatformLibrary(name)) return {};
                } catch (const GuestFault& fault) {
                    return Error("Initialize platform native runtime", fault.status);
                }
            }
            return "Unavailable platform library: " + std::string(path);
        }
        const auto request = ParseLibraryPath(*apk_, path);
        if (!request) return "Unsupported APK library path: " + std::string(path);
        const auto arch = Select(request->name, request->abi);
        if (!arch) return "No compatible APK entry for " + std::string(path);
        try {
            if (!runtime_) runtime_ = std::make_unique<HybridNativeRuntime>(*apk_, *arch, &jni_);
            return runtime_->LoadForJava(request->name);
        } catch (const GuestFault& fault) {
            return Error("Initialize APK native runtime", fault.status);
        } catch (const std::exception& exception) {
            return exception.what();
        }
    }

    std::optional<interp::Value> Invoke(interp::Method& method, interp::Object* receiver,
                                        std::span<const interp::Value> args) override {
        return runtime_ ? runtime_->Jni().Invoke(method, receiver, args) : std::nullopt;
    }

    std::unique_ptr<interp::DirectBufferMemory> AllocateMemory(size_t size) override {
        try {
            if (!runtime_) {
                runtime_ = std::make_unique<HybridNativeRuntime>(*apk_, PreferredArch(), &jni_);
            }
            return runtime_->Jni().AllocateMemory(size);
        } catch (const GuestFault&) {
            return {};
        }
    }

    bool HasProcessEnvironment() const override { return runtime_ != nullptr; }

    std::optional<std::string> GetEnvironment(std::string_view name) const override {
        return runtime_->GetEnvironment(name);
    }

    void SetEnvironment(std::string_view name, std::string_view value, bool overwrite) override {
        runtime_->SetEnvironment(name, value, overwrite);
    }

    interp::GuestNativeStats Stats() const override {
        return runtime_ ? runtime_->Stats() : interp::GuestNativeStats{};
    }

    interp::GuestNativeHeapStats HeapStats() const override {
        return runtime_ ? runtime_->HeapStats() : interp::GuestNativeHeapStats{};
    }

    std::vector<interp::GuestNativeImage> Images() const override {
        return runtime_ ? runtime_->Images() : std::vector<interp::GuestNativeImage>{};
    }

    std::string ProcessMaps() const override {
        return runtime_ ? runtime_->ProcessMaps() : std::string{};
    }

    void UpdateNativeWindowSize(interp::Object* texture, int32_t width, int32_t height) override {
        if (runtime_) runtime_->Jni().UpdateNativeWindowSize(texture, width, height);
    }

    std::optional<dbt::Deadline> RunReadyThreads(std::chrono::milliseconds budget,
                                                 bool allow_callbacks, interp::NativeWorkerMode mode) override {
        return runtime_ ? runtime_->RunReadyThreads(budget, allow_callbacks, mode) : std::nullopt;
    }

#ifdef __EMSCRIPTEN__
    std::optional<int32_t> ObserveBrowserNetwork() const override {
        return runtime_ ? runtime_->ObserveBrowserNetwork() : std::nullopt;
    }

    bool ForegroundThreadAvailable() const override {
        return runtime_ && runtime_->ForegroundThreadAvailable();
    }

    void WaitForBrowserNetwork(int32_t observed, dbt::Deadline until) override {
        if (runtime_) runtime_->WaitForBrowserNetwork(observed, until);
    }

#endif

    void SyncFiles(bool preferences_only) noexcept override {
        if (runtime_) runtime_->SyncFiles(preferences_only);
    }

    void Shutdown() noexcept override {
        if (runtime_) runtime_->Shutdown();
    }

  private:
    wa_guest_arch_t PreferredArch() const {
        if (runtime_) return runtime_->Arch();
        return !apk_->Libraries(WA_ARCH_ARM64).empty() ? WA_ARCH_ARM64 : WA_ARCH_ARM32;
    }

    std::optional<wa_guest_arch_t> Select(std::string_view name, std::optional<wa_guest_arch_t> requested) const {
        for (auto arch : kArchitectures) {
            if ((!requested || arch == *requested) && (!runtime_ || arch == runtime_->Arch()) &&
                apk_->Entry(arch, name)) return arch;
        }
        return std::nullopt;
    }

    interp::JniBridge& jni_;
    std::shared_ptr<const ApkArchive> apk_;
    std::unique_ptr<HybridNativeRuntime> runtime_;
};

} // namespace

std::string MountGuestApkLibraries(interp::Vm& vm, const std::string& apk_path,
                                  std::string_view package, std::function<void()>* release_inflaters) {
    if (dbt::HostedNetworkAvailable()) {
        vm.SetSystemProperty("org.wasmandroid.hostNetwork", "true");
        vm.SetHostAddressLookup(dbt::ResolveHostedAddress);
        vm.SetHostStreamSockets({dbt::OpenHostedStreamSocket, dbt::FinishHostedStreamSocket,
                                 dbt::SetHostedStreamSocketOption, dbt::ShutdownHostedStreamSocket, dbt::AdoptHostedFd});
    }
    auto archive = std::make_shared<ApkArchive>(apk_path);
    vm.SetSystemProperty("java.class.path", apk_path);
    for (const auto arch : kArchitectures) {
        const auto libraries = archive->Libraries(arch);
        if (libraries.empty()) continue;
        const auto dir = "/data/app/" + std::string(package) + "/lib/" + std::string(ExtractedAbi(arch));
        for (const auto& name : libraries) {
            auto& file = archive->File(arch, name);
            vm.MountReadOnlyFile(dir + '/' + name, file.Size(),
                [archive, &file](void* output, size_t count, uint64_t offset) {
                    return file.Read(output, count, offset);
                });
        }
        const std::string system(SystemLibraryDirectory(arch));
        // Publish ELF dependency metadata for the same platform libraries the guest linker serves.
        for (const auto name : kPlatformLibraries) {
            vm.MountReadOnlyFile(system + '/' + std::string(name), dbt::VirtualLibraryElf(arch, name));
        }
        vm.SetSystemProperty("java.library.path", system);
        if (release_inflaters) *release_inflaters = [archive] { archive->cache.TrimInflaters(); };
        vm.SetGuestNativeSource([](JNIEnv* env, const std::shared_ptr<const void>& source)
            -> std::unique_ptr<interp::GuestNativeLibraries> {
            return std::make_unique<ApkNativeLibraries>(env, std::static_pointer_cast<const ApkArchive>(source));
        }, std::move(archive));
        vm.SetSystemProperty("os.arch", arch == WA_ARCH_ARM64 ? "aarch64" : "arm");
        vm.SetSystemProperty("org.wasmandroid.nativeLibraryDir", dir);
        return dir;
    }
    return {};
}

std::vector<NativeLibraryProbe> ProbeApkNativeLibraries(const std::string& path, wa_guest_arch_t arch,
    std::span<const NativeProbeRequest> requests, JNIEnv* environment) {
    const ApkArchive apk(path);
    HybridNativeRuntime runtime(apk, arch, environment ? &interp::JniBridge::From(environment) : nullptr);
    auto report = runtime.Probe(requests);
    runtime.Shutdown();
    return report;
}

} // namespace wa::system
