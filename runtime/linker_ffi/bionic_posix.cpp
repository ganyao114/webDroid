#include "bionic_internal.h"
#include "bionic_math.h"
#include "guest_format.h"

#include <bit>
#include <cerrno>
#include <climits>
#include <ctime>
#include <pwd.h>
#include <random>
#include <regex.h>
#include <sys/resource.h>
#include <sys/time.h>
#include <sys/times.h>
#include <unistd.h>
#include <utility>

namespace wa::dbt {

struct PosixRegex {
    regex_t regex{};
    bool compiled = false;
    bool no_subexpressions = false;
    ~PosixRegex() {
        if (compiled) regfree(&regex);
    }
};

namespace {

using namespace std::chrono;

void Errno(wa_host_call_ctx_t& ctx) {
    ctx.ret0 = ErrnoAddress(*ctx.dbt);
}

#ifdef __EMSCRIPTEN__
bool FastErrno(FastHostCall& call) {
    call.result = CurrentThread(call.dbt)->errno_address;
    return call.result != 0;
}
#endif

enum class ErrorText { Static, Posix, Gnu };
template <ErrorText mode> void ErrorString(wa_host_call_ctx_t& ctx) {
    const auto code = static_cast<int32_t>(ctx.args[0]);
    const auto mapped = HostErrno(code);
    const auto text = GuestErrno(mapped) == code ? std::string(std::strerror(mapped))
                                                 : "Unknown error " + std::to_string(code);
    if constexpr (mode == ErrorText::Posix) {
        const auto capacity = ctx.args[2];
        if (capacity) {
            const auto count = std::min<uint64_t>(capacity - 1, text.size());
            const GuestMemory mem(ctx);
            mem.Write(ctx.args[1], text.data(), count);
            mem.Write<uint8_t>(ctx.args[1] + count, 0);
        }
        if (capacity <= text.size())
            ctx.ret0 = GuestErrno(ERANGE);
    } else if constexpr (mode == ErrorText::Gnu) {
        if (ctx.args[2] > text.size() && ctx.args[1]) {
            GuestMemory(ctx).Write(ctx.args[1], text.c_str(), text.size() + 1);
            ctx.ret0 = ctx.args[1];
        } else {
            ctx.ret0 = InternString(*ctx.dbt, text);
        }
    } else {
        ctx.ret0 = InternString(*ctx.dbt, text);
    }
}

void PublishEnvironment(wa_dbt& dbt, const std::map<std::string, uint64_t, std::less<>>& entries) {
    auto& state = *dbt.bionic;
    const GuestMemory mem(dbt.mmu, dbt.arch);
    GuestBuffer array(dbt, (entries.size() + 1) * mem.width());
    auto slot = array.address;
    for (const auto& [key, address] : entries) {
        mem.WriteWord(slot, address);
        slot += mem.width();
    }
    mem.WriteWord(slot, 0);
    mem.WriteWord(state.environ, array.address);
    FreeGuest(dbt, state.environ_array);
    state.environ_array = std::exchange(array.address, 0);
}

uint64_t EnvironmentValueAddress(const wa_dbt& dbt, std::string_view key) {
    const auto& entries = dbt.bionic->environment;
    const auto found = entries.find(key);
    return found == entries.end() ? 0 : found->second + key.size() + 1;
}

enum class Environment { Get, Set, Unset };
template <Environment op> void Env(wa_host_call_ctx_t& ctx) {
    auto& dbt = *ctx.dbt;
    const GuestMemory mem(ctx);
    const auto key = mem.String(ctx.args[0]);
    if (key.empty() || key.find('=') != key.npos) {
        if constexpr (op != Environment::Get)
            Fail(ctx, EINVAL);
        return;
    }
    if constexpr (op == Environment::Get) {
        std::lock_guard lock(dbt.runtime_meta_mutex);
        ctx.ret0 = EnvironmentValueAddress(dbt, key);
    } else if constexpr (op == Environment::Set) {
        const auto value = mem.String(ctx.args[1]);
        SetGuestEnvironment(dbt, key, value, ctx.args[2] != 0);
    } else {
        SetGuestEnvironment(dbt, key, std::nullopt, false);
    }
}

void Sysconf(wa_host_call_ctx_t& ctx) {
    const auto name = static_cast<int32_t>(ctx.args[0]);
    // AArch64 Bionic derives L1 line sizes from CTR_EL0 and leaves the other
    // cache selectors unspecified. The DBT reports 64-byte guest cache lines.
    if (ctx.arch == WA_ARCH_ARM64 && name >= 0x008f && name <= 0x009d) {
        ctx.ret0 = name == 0x0091 || name == 0x0094 ? 64 : 0;
        return;
    }
    switch (name) {
    case 0x0006:
        ctx.ret0 = 100;
        break; // _SC_CLK_TCK
    case 0x000b:
        PosixResult(ctx, sysconf(_SC_OPEN_MAX));
        break;
    case 0x0019:
        ctx.ret0 = 200809;
        break; // _SC_VERSION
    case 0x0026:
        ctx.ret0 = 1024;
        break; // _SC_IOV_MAX
    case 0x0027:
    case 0x0028:
        ctx.ret0 = WA_PAGE_SIZE;
        break;
    case 0x0047:
    case 0x0048:
        ctx.ret0 = 1024;
        break; // _SC_GET{GR,PW}_R_SIZE_MAX
    case 0x004b:
        ctx.ret0 = 128;
        break; // _SC_THREAD_KEYS_MAX
    case 0x004c:
        ctx.ret0 = ctx.arch == WA_ARCH_ARM64 ? 16384 : 8192;
        break;
    case 0x0060:
    case 0x0061:
        ctx.ret0 = ctx.dbt->bionic->processor_count;
        break; // guest scheduler CPUs
    case 0x0062:
    case 0x0063:
        ctx.ret0 = 65536;
        break;
    default:
        Fail(ctx, EINVAL);
        break;
    }
}

void PageSize(wa_host_call_ctx_t& ctx) {
    ctx.ret0 = WA_PAGE_SIZE;
}

template <bool Posix> void AlignedAllocate(wa_host_call_ctx_t& ctx) {
    const auto alignment = ctx.args[Posix ? 1 : 0], size = ctx.args[Posix ? 2 : 1];
    const GuestMemory mem(ctx);
    const auto error = [&](int value) {
        if constexpr (Posix)
            ctx.ret0 = GuestErrno(value);
        else
            SetErrno(*ctx.dbt, GuestErrno(value));
    };
    if (!std::has_single_bit(alignment) || (Posix && alignment < mem.width()))
        return error(EINVAL);
    const auto address = AllocateGuestHeap(*ctx.dbt, size, alignment);
    if (!address)
        return error(ENOMEM);
    if constexpr (Posix) {
        try {
            mem.WriteWord(ctx.args[0], address);
        } catch (...) {
            FreeGuest(*ctx.dbt, address);
            throw;
        }
    } else
        ctx.ret0 = address;
}

#ifdef __EMSCRIPTEN__
template <bool Posix> bool FastAlignedAllocate(FastHostCall& call) {
    const auto alignment = call.args[Posix ? 1 : 0], size = call.args[Posix ? 2 : 1];
    if (alignment > 16 || !std::has_single_bit(alignment)) return false;
    if constexpr (!Posix) {
        return call.dbt.heap.FastAllocate(call, size, false);
    } else {
        const auto width = call.dbt.arch == WA_ARCH_ARM64 ? 8u : 4u;
        if (alignment < width) return false;
        auto* out = call.ResidentWrite(call.args[0], width);
        if (!out || !call.dbt.heap.FastAllocate(call, size, false)) return false;
        std::memcpy(out, &call.result, width);
        call.result = 0;
        return true;
    }
}
#endif

void GetTime(wa_host_call_ctx_t& ctx) {
    const GuestMemory mem(ctx);
    const auto now = std::time(nullptr);
    if (ctx.args[0])
        mem.WriteWord(ctx.args[0], now);
    ctx.ret0 = now;
}

void TimeOfDay(wa_host_call_ctx_t& ctx) {
    const GuestMemory mem(ctx);
    const auto epoch = system_clock::now().time_since_epoch();
    const auto sec = duration_cast<seconds>(epoch);
    if (ctx.args[0]) {
        mem.WriteWord(ctx.args[0], sec.count());
        mem.WriteWord(ctx.args[0] + mem.width(), duration_cast<microseconds>(epoch - sec).count());
    }
    if (ctx.args[1])
        mem.Write<uint64_t>(ctx.args[1], 0);
}

void ClockTime(wa_host_call_ctx_t& ctx) {
    const GuestMemory mem(ctx);
    nanoseconds time;
    switch (ctx.args[0]) {
    case 0:
    case 5:
        time = duration_cast<nanoseconds>(system_clock::now().time_since_epoch());
        break;
    case 1:
    case 4:
    case 6:
    case 7:
        time = duration_cast<nanoseconds>(Clock::now().time_since_epoch());
        break;
    case 2:
    case 3: {
        timespec instant{};
        const auto id = ctx.args[0] == 2 ? CLOCK_PROCESS_CPUTIME_ID : CLOCK_THREAD_CPUTIME_ID;
        if (clock_gettime(id, &instant))
            return PosixResult(ctx, -1);
        time = seconds(instant.tv_sec) + nanoseconds(instant.tv_nsec);
        break;
    }
    default:
        return Fail(ctx, EINVAL);
    }
    const auto sec = duration_cast<seconds>(time);
    mem.WriteWord(ctx.args[1], sec.count());
    mem.WriteWord(ctx.args[1] + mem.width(), (time - sec).count());
}

void ClockResolution(wa_host_call_ctx_t& ctx) {
    clockid_t clock;
    switch (ctx.args[0]) {
    case 0: case 5: clock = CLOCK_REALTIME; break;
    case 1: case 4: case 6: case 7: clock = CLOCK_MONOTONIC; break;
    case 2: clock = CLOCK_PROCESS_CPUTIME_ID; break;
    case 3: clock = CLOCK_THREAD_CPUTIME_ID; break;
    default: return Fail(ctx, EINVAL);
    }
    struct timespec resolution{};
    if (clock_getres(clock, &resolution) < 0) return PosixResult(ctx, -1);
    if (ctx.args[1]) {
        const GuestMemory mem(ctx);
        mem.WriteWord(ctx.args[1], resolution.tv_sec);
        mem.WriteWord(ctx.args[1] + mem.width(), resolution.tv_nsec);
    }
}

void ClockTicks(wa_host_call_ctx_t& ctx) {
    const auto value = std::clock();
    ctx.ret0 = value < 0 ? UINT64_MAX : static_cast<uint64_t>(value) * 1000000 / CLOCKS_PER_SEC;
}

void ProcessTimes(wa_host_call_ctx_t& ctx) {
    tms usage{};
    const auto elapsed = times(&usage);
    if (elapsed == clock_t(-1)) return PosixResult(ctx, -1);
    const auto host_ticks = sysconf(_SC_CLK_TCK);
    if (host_ticks <= 0) return Fail(ctx, EINVAL);
    const auto guest_ticks = [host_ticks](clock_t value) {
        // Match the guest _SC_CLK_TCK value.
        return (value / host_ticks) * 100 + (value % host_ticks) * 100 / host_ticks;
    };
    if (ctx.args[0]) {
        const GuestMemory memory(ctx);
        const clock_t fields[]{usage.tms_utime, usage.tms_stime, usage.tms_cutime, usage.tms_cstime};
        for (size_t i = 0; i < std::size(fields); ++i) {
            memory.WriteWord(ctx.args[0] + i * memory.width(), guest_ticks(fields[i]));
        }
    }
    ctx.ret0 = guest_ticks(elapsed);
}

template <bool Local, bool Reentrant> void CalendarTime(wa_host_call_ctx_t& ctx) {
    auto& dbt = *ctx.dbt;
    const GuestMemory mem(ctx);
    const auto timestamp = static_cast<time_t>(SignedWord(mem, mem.ReadWord(ctx.args[0])));
    struct tm tm{};
    const auto* success = Local ? localtime_r(&timestamp, &tm) : gmtime_r(&timestamp, &tm);
    if (!success) {
        SetErrno(dbt, GuestErrno(errno));
        return;
    }
    auto address = ctx.args[1];
    if constexpr (!Reentrant) {
        std::lock_guard lock(dbt.runtime_meta_mutex);
        auto& slot = dbt.bionic->tm;
        if (!slot)
            slot = AllocateGuest(dbt, 56);
        if (!slot)
            throw GuestFault{WA_ERR_NOMEM};
        address = slot;
    }
    WriteGuestTm(dbt, address, tm);
    ctx.ret0 = address;
}

template <bool Local> void MakeTime(wa_host_call_ctx_t& ctx) {
    auto tm = ReadGuestTm(GuestMemory(ctx), ctx.args[0]);
    errno = 0;
    const auto result = Local ? std::mktime(&tm) : timegm(&tm);
    if (result == -1 && errno)
        return PosixResult(ctx, -1);
    if (ctx.arch == WA_ARCH_ARM32 && (result > INT32_MAX || result < INT32_MIN))
        return Fail(ctx, EOVERFLOW);
    WriteGuestTm(*ctx.dbt, ctx.args[0], tm);
    ctx.ret0 = result;
}

template <bool Calendar> void CalendarText(wa_host_call_ctx_t& ctx) {
    auto& dbt = *ctx.dbt;
    const GuestMemory mem(ctx);
    std::array<char, 32> text;
    const char* converted;
    if constexpr (Calendar) {
        const auto tm = ReadGuestTm(mem, ctx.args[0]);
        if (tm.tm_year < -1900 || tm.tm_year > 8099 || tm.tm_mday < 1 || tm.tm_mday > 31 ||
            tm.tm_hour < 0 || tm.tm_hour > 23 || tm.tm_min < 0 || tm.tm_min > 59 ||
            tm.tm_sec < 0 || tm.tm_sec > 60) {
            SetErrno(dbt, GuestErrno(EOVERFLOW));
            return;
        }
        converted = asctime_r(&tm, text.data());
    } else {
        const auto time = static_cast<time_t>(SignedWord(mem, mem.ReadWord(ctx.args[0])));
        converted = ctime_r(&time, text.data());
    }
    if (!converted) {
        SetErrno(dbt, GuestErrno(errno));
        return;
    }
    std::lock_guard lock(dbt.runtime_meta_mutex);
    auto& slot = dbt.bionic->ctime;
    if (!slot)
        slot = AllocateGuest(dbt, text.size());
    if (!slot)
        throw GuestFault{WA_ERR_NOMEM};
    mem.Write(slot, text.data(), std::strlen(text.data()) + 1);
    ctx.ret0 = slot;
}

void DiffTime(wa_host_call_ctx_t& ctx) {
    const GuestMemory mem(ctx);
    ReturnFloat(ctx, std::difftime(SignedWord(mem, ctx.args[0]), SignedWord(mem, ctx.args[1])));
}

void SetTimezone(wa_host_call_ctx_t& ctx) {
    std::lock_guard lock(ctx.dbt->runtime_meta_mutex);
    auto& dbt = *ctx.dbt;
    const GuestMemory mem(ctx);
    tzset();
    std::time_t now = std::time(nullptr);
    struct tm local{};
    localtime_r(&now, &local);
    mem.WriteWord(dbt.bionic->timezone, -(local.tm_gmtoff - (local.tm_isdst > 0 ? 3600 : 0)));
    mem.Write<int32_t>(dbt.bionic->daylight, local.tm_isdst > 0);
    for (size_t i = 0; i < 2; ++i)
        mem.WriteWord(dbt.bionic->tzname + i * mem.width(),
                      InternString(dbt, tzname[i] ? tzname[i] : "UTC"));
}

void Pid(wa_host_call_ctx_t& ctx) {
    ctx.ret0 = 1;
}
void ParentPid(wa_host_call_ctx_t&) {} // This is the root of the guest process namespace.

void Tid(wa_host_call_ctx_t& ctx) {
    ctx.ret0 = CurrentThread(*ctx.dbt)->id;
}
void Uid(wa_host_call_ctx_t& ctx) {
    ctx.ret0 = 10000;
}

void Uname(wa_host_call_ctx_t& ctx) {
    const GuestMemory mem(ctx);
    std::array<char, 6 * 65> result{};
    const char* fields[] = {
        "Linux", "localhost", "6.1.0", "#1", ctx.arch == WA_ARCH_ARM64 ? "aarch64" : "armv7l", ""};
    for (size_t i = 0; i < std::size(fields); ++i)
        std::memcpy(result.data() + i * 65, fields[i], std::strlen(fields[i]));
    mem.Write(ctx.args[0], result.data(), result.size());
}

void GetHostname(wa_host_call_ctx_t& ctx) {
    constexpr char name[] = "localhost";
    if (ctx.args[1] < sizeof(name))
        return Fail(ctx, ENAMETOOLONG);
    GuestMemory(ctx).Write(ctx.args[0], name, sizeof(name));
}

void SetUid(wa_host_call_ctx_t& ctx) {
    if (ctx.args[0] != 10000)
        Fail(ctx, EPERM);
}

void SetGroups(wa_host_call_ctx_t& ctx) {
    Fail(ctx, EPERM);
}

void GetGroup(wa_host_call_ctx_t& ctx) {
    CallReader args(ctx);
    const auto gid = args.Next(), record = args.Next(), storage = args.Next();
    const auto capacity = args.Next(), result = args.Next();
    const GuestMemory mem(ctx);
    mem.WriteWord(result, 0);
    if (gid != 10000) return;
    const auto members = AlignUp(storage, mem.width());
    const auto name = members + mem.width();
    constexpr char group[] = "u0_a0\0x";
    if (name - storage + sizeof(group) > capacity) {
        ctx.ret0 = GuestErrno(ERANGE);
        return;
    }
    mem.WriteWord(members, 0);
    mem.Write(name, group, sizeof(group));
    mem.WriteWord(record, name);
    mem.WriteWord(record + mem.width(), name + sizeof("u0_a0"));
    mem.Write<uint32_t>(record + 2 * mem.width(), gid);
    mem.WriteWord(record + 3 * mem.width(), members);
    mem.WriteWord(result, record);
}

template<bool Set> void ResourceLimits(wa_host_call_ctx_t& ctx) {
    constexpr int resources[]{RLIMIT_CPU, RLIMIT_FSIZE, RLIMIT_DATA, RLIMIT_STACK, RLIMIT_CORE,
                             RLIMIT_RSS, RLIMIT_NPROC, RLIMIT_NOFILE, RLIMIT_MEMLOCK, RLIMIT_AS};
    constexpr unsigned kStack = 3, kCore = 4, kAddressSpace = 9;
    const auto resource = ctx.args[0];
    if (resource >= std::size(resources)) return Fail(ctx, EINVAL);
    std::lock_guard lock(ctx.dbt->runtime_meta_mutex);
    auto& core = ctx.dbt->bionic->core_limits;
    if constexpr (Set) {
        if (resource != kCore) return Fail(ctx, EOPNOTSUPP);
    }
    const GuestMemory mem(ctx);
    const uint64_t maximum = mem.width() == 8 ? UINT64_MAX : UINT32_MAX;
    const auto translate = [maximum](rlim_t value) {
        return value == RLIM_INFINITY ? maximum : std::min<uint64_t>(value, maximum);
    };
    std::array<uint64_t, 2> limits;
    if (resource == kCore && core) {
        limits = *core;
    } else {
        struct rlimit limit{};
        if (resource == kStack) {
            limit = {CurrentThread(*ctx.dbt)->stack_size, 32 * 1024 * 1024};
        } else if (resource == kAddressSpace) {
            limit = {UINT32_MAX, UINT32_MAX};
        } else if (getrlimit(resources[resource], &limit) < 0) {
            return PosixResult(ctx, -1);
        }
        limits = {translate(limit.rlim_cur), translate(limit.rlim_max)};
    }
    const auto address = ctx.args[1];
    if constexpr (Set) {
        const auto soft = mem.ReadWord(address), hard = mem.ReadWord(address + mem.width());
        if (soft > hard) return Fail(ctx, EINVAL);
        if (hard > limits[1]) return Fail(ctx, EPERM);
        // Guest crash configuration belongs to this virtual process.
        core = std::array{soft, hard};
    } else {
        mem.WriteWord(address, limits[0]);
        mem.WriteWord(address + mem.width(), limits[1]);
    }
}

void SystemInfo(wa_host_call_ctx_t& ctx) {
    const GuestMemory mem(ctx);
    const auto address = ctx.args[0];
    const auto word = mem.width();
    const auto used = ctx.dbt->heap.GetPageStats().mapped;
    constexpr uint64_t total = UINT64_C(65536) * WA_PAGE_SIZE;
    const std::array<uint8_t, 112> empty{};
    mem.Write(address, empty.data(), word == 8 ? 112 : 64);
    mem.WriteWord(address, duration_cast<seconds>(Clock::now() - ctx.dbt->bionic->started).count());
    mem.WriteWord(address + 4 * word, total);
    mem.WriteWord(address + 5 * word, total - std::min(used, total));
    mem.Write<uint16_t>(address + 10 * word, 1);
    mem.Write<uint32_t>(address + AlignUp(10 * word + 4, word) + 2 * word, 1);
}

void Nice(wa_host_call_ctx_t& ctx) {
    auto& value = CurrentThread(*ctx.dbt)->nice;
    const auto increment = static_cast<int32_t>(ctx.args[0]);
    if (increment < 0)
        return Fail(ctx, EPERM);
    value = std::clamp<int64_t>(int64_t(value) + increment, -20, 19);
    ctx.ret0 = value;
}

int GuestRegexError(int result) {
    switch (result) {
    case 0: return 0;
    case REG_NOMATCH: return 1;
    case REG_BADPAT: return 2;
    case REG_ECOLLATE: return 3;
    case REG_ECTYPE: return 4;
    case REG_EESCAPE: return 5;
    case REG_ESUBREG: return 6;
    case REG_EBRACK: return 7;
    case REG_EPAREN: return 8;
    case REG_EBRACE: return 9;
    case REG_BADBR: return 10;
    case REG_ERANGE: return 11;
    case REG_ESPACE: return 12;
    case REG_BADRPT: return 13;
    default: return 16; // REG_INVARG.
    }
}

void CompilePosixRegex(wa_host_call_ctx_t& ctx) {
    std::lock_guard lock(ctx.dbt->runtime_meta_mutex);
    const auto flags = static_cast<uint32_t>(ctx.args[2]);
    if (flags & ~0xfu) {
        ctx.ret0 = 16;
        return;
    }
    const GuestMemory mem(ctx);
    const auto pattern = mem.String(ctx.args[1]);
    auto regex = std::make_shared<PosixRegex>();
    regex->no_subexpressions = flags & 4;
    const auto result = regcomp(&regex->regex, pattern.c_str(),
        (flags & 1 ? REG_EXTENDED : 0) | (flags & 2 ? REG_ICASE : 0) |
        (flags & 4 ? REG_NOSUB : 0) | (flags & 8 ? REG_NEWLINE : 0));
    ctx.ret0 = GuestRegexError(result);
    if (result)
        return;
    regex->compiled = true;
    mem.WriteWord(ctx.args[0] + mem.width(), regex->regex.re_nsub);
    ctx.dbt->bionic->regexes.insert_or_assign(ctx.args[0], std::move(regex));
}

void ExecutePosixRegex(wa_host_call_ctx_t& ctx) {
    std::lock_guard lock(ctx.dbt->runtime_meta_mutex);
    const auto& regexes = ctx.dbt->bionic->regexes;
    const auto regex = regexes.find(ctx.args[0]);
    const auto flags = static_cast<uint32_t>(ctx.args[4]);
    if (regex == regexes.end() || flags & ~3u || ctx.args[2] > 4096) {
        ctx.ret0 = 16;
        return;
    }
    const GuestMemory mem(ctx);
    const auto input = mem.String(ctx.args[1]);
    std::vector<regmatch_t> matches(regex->second->no_subexpressions ? 0 : ctx.args[2]);
    const auto result = regexec(&regex->second->regex, input.c_str(), matches.size(), matches.data(),
        (flags & 1 ? REG_NOTBOL : 0) | (flags & 2 ? REG_NOTEOL : 0));
    ctx.ret0 = GuestRegexError(result);
    if (result)
        return;
    auto offset = ctx.args[3];
    for (const auto& match : matches) {
        mem.WriteWord(offset, match.rm_so);
        mem.WriteWord(offset + mem.width(), match.rm_eo);
        offset += 2 * mem.width();
    }
}

void FreePosixRegex(wa_host_call_ctx_t& ctx) {
    std::lock_guard lock(ctx.dbt->runtime_meta_mutex);
    ctx.dbt->bionic->regexes.erase(ctx.args[0]);
}

template <bool Set> void ProcessPriority(wa_host_call_ctx_t& ctx) {
    std::lock_guard lock(ctx.dbt->scheduler_mutex);
    const auto which = static_cast<int32_t>(ctx.args[0]);
    const auto who = static_cast<uint32_t>(ctx.args[1]);
    auto& dbt = *ctx.dbt;
    const auto requested = std::clamp(static_cast<int32_t>(ctx.args[2]), -20, 19);
    if (which == 0) { // PRIO_PROCESS, which addresses Linux threads individually.
        auto* thread = who ? FindThread(dbt, who) : CurrentThread(dbt);
        if (!thread || thread->exited)
            return Fail(ctx, ESRCH);
        if constexpr (Set) {
            if (requested < thread->nice) return Fail(ctx, EACCES);
            thread->nice = requested;
        } else {
            ctx.ret0 = thread->nice;
        }
        return;
    }
    if (which != 1 && which != 2)
        return Fail(ctx, EINVAL);
    if (who && who != (which == 1 ? 1 : 10000))
        return Fail(ctx, ESRCH);
    if constexpr (Set) {
        if (requested < dbt.bionic->main.nice || std::ranges::any_of(dbt.bionic->threads,
                [requested](const auto& entry) { return !entry.second.exited && requested < entry.second.nice; }))
            return Fail(ctx, EACCES);
        dbt.bionic->main.nice = requested;
        for (auto& [id, thread] : dbt.bionic->threads)
            if (!thread.exited) thread.nice = requested;
    } else {
        auto best = dbt.bionic->main.nice;
        for (const auto& [id, thread] : dbt.bionic->threads)
            if (!thread.exited) best = std::min(best, thread.nice);
        ctx.ret0 = best;
    }
}

template <bool Max> void Priority(wa_host_call_ctx_t& ctx) {
    if (ctx.args[0] > 2)
        return Fail(ctx, EINVAL);
    ctx.ret0 = ctx.args[0] ? (Max ? 99 : 1) : 0;
}

template <bool Set> void Scheduling(wa_host_call_ctx_t& ctx) {
    std::lock_guard lock(ctx.dbt->scheduler_mutex);
    const GuestMemory mem(ctx);
    auto* thread = ctx.args[0] ? FindThread(*ctx.dbt, ctx.args[0]) : CurrentThread(*ctx.dbt);
    if (!thread)
        return Fail(ctx, ESRCH);
    if constexpr (Set) {
        const auto policy = ctx.args[1];
        if (policy > 2)
            return Fail(ctx, EINVAL);
        const auto priority = mem.Read<int32_t>(ctx.args[2]);
        if (priority < (policy ? 1 : 0) || priority > (policy ? 99 : 0))
            return Fail(ctx, EINVAL);
        thread->policy = policy;
        thread->priority = priority;
    } else {
        mem.Write<int32_t>(ctx.args[1], thread->priority);
    }
}

void GetAffinity(wa_host_call_ctx_t& ctx) {
    std::lock_guard lock(ctx.dbt->scheduler_mutex);
    auto& dbt = *ctx.dbt;
    const auto* thread = ctx.args[0] ? FindThread(dbt, ctx.args[0]) : CurrentThread(dbt);
    if (!thread || thread->exited) return Fail(ctx, ESRCH);
    const GuestMemory mem(ctx);
    const auto size = ctx.args[1];
    if (size < mem.width() || size > 1024 * 1024) return Fail(ctx, EINVAL);
    std::vector<uint8_t> bits(size);
    bits.front() = 1;
    mem.Write(ctx.args[2], bits.data(), bits.size());
}

void CpuCount(wa_host_call_ctx_t& ctx) {
    const auto size = ctx.args[0];
    if (size > 1024 * 1024) return Fail(ctx, EINVAL);
    std::vector<uint8_t> bits(size);
    GuestMemory(ctx).Read(ctx.args[1], bits.data(), bits.size());
    for (const auto byte : bits) ctx.ret0 += std::popcount(byte);
}

void CurrentCpu(wa_host_call_ctx_t&) {} // The single cooperative guest CPU has index zero.

void Prctl(wa_host_call_ctx_t& ctx) {
    std::lock_guard lock(ctx.dbt->scheduler_mutex);
    auto& thread = *CurrentThread(*ctx.dbt);
    const GuestMemory mem(ctx);
    switch (ctx.args[0]) {
    case 3:
        ctx.ret0 = thread.dumpable;
        break; // PR_GET_DUMPABLE
    case 4:
        if (ctx.args[1] > 1)
            return Fail(ctx, EINVAL);
        thread.dumpable = ctx.args[1];
        break;
    case 15:
        thread.name = mem.String(ctx.args[1], 15, true);
        break; // PR_SET_NAME
    case 16: {
        std::array<char, 16> name{};
        std::memcpy(name.data(), thread.name.data(), thread.name.size());
        mem.Write(ctx.args[1], name.data(), name.size());
        break;
    }
    default:
        Fail(ctx, EINVAL);
        break;
    }
}

void UnsupportedProcess(wa_host_call_ctx_t& ctx) {
    Fail(ctx, ENOSYS);
}

void CreateSession(wa_host_call_ctx_t& ctx) {
    // The only guest process is already its own process-group leader.
    Fail(ctx, EPERM);
}

void BaseName(wa_host_call_ctx_t& ctx) {
    const auto path = ctx.args[0] ? GuestMemory(ctx).String(ctx.args[0]) : std::string{};
    if (path.empty()) {
        ctx.ret0 = InternString(*ctx.dbt, ".");
        return;
    }
    const auto last = path.find_last_not_of('/');
    if (last == path.npos) {
        ctx.ret0 = InternString(*ctx.dbt, "/");
        return;
    }
    const auto slash = path.rfind('/', last);
    const auto first = slash == path.npos ? 0 : slash + 1;
    ctx.ret0 = InternString(*ctx.dbt, std::string_view(path).substr(first, last - first + 1));
}

void DirName(wa_host_call_ctx_t& ctx) {
    const auto path = ctx.args[0] ? GuestMemory(ctx).String(ctx.args[0]) : std::string{};
    const auto last = path.find_last_not_of('/');
    const auto slash = last == path.npos || last == 0 ? path.npos : path.rfind('/', last - 1);
    if (slash == path.npos) {
        ctx.ret0 = InternString(*ctx.dbt, !path.empty() && last == path.npos ? "/" : ".");
        return;
    }
    const auto parent = path.find_last_not_of('/', slash);
    ctx.ret0 = InternString(*ctx.dbt, parent == path.npos ? "/" : std::string_view(path).substr(0, parent + 1));
}

void GetProgramName(wa_host_call_ctx_t& ctx) {
    if (const auto file = FindMountedFile(*ctx.dbt, "/proc/self/cmdline"); file && file->size) {
        std::array<char, 4096> cmdline;
        const auto size = file->read(cmdline.data(), std::min<uint64_t>(file->size, cmdline.size()), 0);
        if (size > 0) {
            std::string_view name(cmdline.data(), size);
            name = name.substr(0, name.find('\0'));
            ctx.ret0 = InternString(*ctx.dbt, name.substr(name.rfind('/') + 1));
            return;
        }
    }
    ctx.ret0 = InternString(*ctx.dbt, ctx.dbt->bionic->main.name);
}

void ExitProcess(wa_host_call_ctx_t& ctx) {
    CurrentThread(*ctx.dbt)->result = ctx.args[0];
    throw GuestFault{kThreadExited};
}

void WaitPid(wa_host_call_ctx_t& ctx) {
    Fail(ctx, ECHILD);
}

void OpenLog(wa_host_call_ctx_t& ctx) {
    std::lock_guard lock(ctx.dbt->runtime_meta_mutex);
    ctx.dbt->bionic->log_tag = ctx.args[0] ? GuestMemory(ctx).String(ctx.args[0], 255, true) : "";
}
void CloseLog(wa_host_call_ctx_t& ctx) {
    std::lock_guard lock(ctx.dbt->runtime_meta_mutex);
    ctx.dbt->bionic->log_tag.clear();
}
void LogMask(wa_host_call_ctx_t& ctx) {
    std::lock_guard lock(ctx.dbt->runtime_meta_mutex);
    auto& mask = ctx.dbt->bionic->log_mask;
    ctx.ret0 = mask;
    if (ctx.args[0])
        mask = ctx.args[0] & 0xff;
}
void Syslog(wa_host_call_ctx_t& ctx) {
    std::string tag;
    {
        std::lock_guard lock(ctx.dbt->runtime_meta_mutex);
        const auto& state = *ctx.dbt->bionic;
        if (!(state.log_mask & (1 << (ctx.args[0] & 7)))) return;
        tag = state.log_tag;
    }
    const auto message = FormatGuest(ctx, ctx.args[1], 2, {}, 4096);
    std::fprintf(stderr, "%s%s%s\n", tag.c_str(), tag.empty() ? "" : ": ",
                 message.c_str());
}

void Seed(wa_host_call_ctx_t& ctx) {
    std::lock_guard lock(ctx.dbt->runtime_meta_mutex);
    ctx.dbt->bionic->random = ctx.args[0];
}

uint32_t NextRandom(uint32_t& state) {
    state = state * UINT32_C(1103515245) + 12345;
    return state & INT32_MAX;
}

template <bool Reentrant> void Random(wa_host_call_ctx_t& ctx) {
    if constexpr (Reentrant) {
        const GuestMemory mem(ctx);
        auto state = mem.Read<uint32_t>(ctx.args[0]);
        ctx.ret0 = NextRandom(state);
        mem.Write<uint32_t>(ctx.args[0], state);
    } else {
        std::lock_guard lock(ctx.dbt->runtime_meta_mutex);
        ctx.ret0 = NextRandom(ctx.dbt->bionic->random);
    }
}

template <int Kind> void Random48(wa_host_call_ctx_t& ctx) {
    const GuestMemory mem(ctx);
    uint64_t state = 0;
    for (unsigned i = 0; i < 3; ++i)
        state |= uint64_t(mem.Read<uint16_t>(ctx.args[0] + i * 2)) << (16 * i);
    state = (state * UINT64_C(0x5deece66d) + 0xb) & UINT64_C(0xffffffffffff);
    for (unsigned i = 0; i < 3; ++i)
        mem.Write<uint16_t>(ctx.args[0] + i * 2, state >> (16 * i));
    if constexpr (Kind == 0)
        ReturnFloat(ctx, std::ldexp(double(state), -48));
    if constexpr (Kind == 1)
        ctx.ret0 = state >> 17;
    if constexpr (Kind == 2)
        ctx.ret0 = static_cast<int32_t>(state >> 16);
}

void SecureRandom(wa_host_call_ctx_t& ctx) {
    ctx.ret0 = std::random_device{}();
}

void WritePasswd(wa_dbt& dbt, uint64_t address, uint64_t base,
                 const std::array<std::string_view, 5>& fields) {
    const GuestMemory mem(dbt.mmu, dbt.arch);
    const auto width = mem.width();
    auto slot = address;
    for (size_t i = 0; i < fields.size(); ++i) {
        if (i == 2) {
            mem.Write<uint32_t>(slot, 10000);
            mem.Write<uint32_t>(slot + 4, 10000);
            slot += 8;
            if (mem.width() == 4)
                continue;
        }
        const auto string = base ? base : InternString(dbt, fields[i]);
        if (base) {
            mem.Write(base, fields[i].data(), fields[i].size());
            mem.Write<uint8_t>(base + fields[i].size(), 0);
            base += fields[i].size() + 1;
        }
        mem.WriteWord(slot, string);
        slot += width;
    }
}

template <bool Reentrant> void Passwd(wa_host_call_ctx_t& ctx) {
    auto& dbt = *ctx.dbt;
    const GuestMemory mem(ctx);
    constexpr std::array<std::string_view, 5> fields{"u0_a0", "x", "", "/data", "/system/bin/sh"};
    if constexpr (Reentrant) {
        CallReader args(ctx);
        const auto uid = args.Next(), address = args.Next(), buffer = args.Next();
        const auto capacity = args.Next(), result = args.Next();
        mem.WriteWord(result, 0);
        if (uid != 10000)
            return;
        size_t size = 0;
        for (const auto field : fields)
            size += field.size() + 1;
        if (capacity < size) {
            ctx.ret0 = GuestErrno(ERANGE);
            return;
        }
        WritePasswd(dbt, address, buffer, fields);
        mem.WriteWord(result, address);
    } else {
        if (mem.String(ctx.args[0]) != fields[0])
            return;
        std::lock_guard lock(dbt.runtime_meta_mutex);
        auto& slot = dbt.bionic->passwd;
        if (!slot)
            slot = AllocateGuest(dbt, 48);
        if (!slot)
            throw GuestFault{WA_ERR_NOMEM};
        WritePasswd(dbt, slot, 0, fields);
        ctx.ret0 = slot;
    }
}

void Usage(wa_host_call_ctx_t& ctx) {
    struct rusage usage{};
    if (getrusage(static_cast<int32_t>(ctx.args[0]), &usage))
        return PosixResult(ctx, -1);
    const GuestMemory mem(ctx);
    const int64_t values[] = {usage.ru_utime.tv_sec,  usage.ru_utime.tv_usec, usage.ru_stime.tv_sec,
                              usage.ru_stime.tv_usec, usage.ru_maxrss,        usage.ru_ixrss,
                              usage.ru_idrss,         usage.ru_isrss,         usage.ru_minflt,
                              usage.ru_majflt,        usage.ru_nswap,         usage.ru_inblock,
                              usage.ru_oublock,       usage.ru_msgsnd,        usage.ru_msgrcv,
                              usage.ru_nsignals,      usage.ru_nvcsw,         usage.ru_nivcsw};
    for (size_t i = 0; i < std::size(values); ++i)
        mem.WriteWord(ctx.args[1] + i * mem.width(), values[i]);
}

enum class SignalSet { Empty, Fill, Add, Del, Contains };
constexpr unsigned kMaxGuestSignal = 64;

void CurrentSignalRtMax(wa_host_call_ctx_t& ctx) {
    ctx.ret0 = kMaxGuestSignal;
}

template <SignalSet op> void Sigset(wa_host_call_ctx_t& ctx) {
    const GuestMemory mem(ctx);
    if constexpr (op == SignalSet::Empty || op == SignalSet::Fill) {
        mem.WriteWord(ctx.args[0], op == SignalSet::Empty ? 0 : UINT64_MAX);
    } else {
        const auto signo = ctx.args[1];
        if (!signo || signo > 8 * mem.width())
            return Fail(ctx, EINVAL);
        const auto bit = uint64_t{1} << (signo - 1), mask = mem.ReadWord(ctx.args[0]);
        if constexpr (op == SignalSet::Contains)
            ctx.ret0 = (mask & bit) != 0;
        else
            mem.WriteWord(ctx.args[0], op == SignalSet::Add ? mask | bit : mask & ~bit);
    }
}

template <bool Pthread> void Sigmask(wa_host_call_ctx_t& ctx) {
    const GuestMemory mem(ctx);
    auto& mask = CurrentThread(*ctx.dbt)->signal_mask;
    const auto old = mask.load();
    if (ctx.args[1]) {
        const auto bits = mem.ReadWord(ctx.args[1]) & ~UINT64_C(0x40100); // SIGKILL/SIGSTOP
        switch (ctx.args[0]) {
        case 0:
            mask |= bits;
            break;
        case 1:
            mask &= ~bits;
            break;
        case 2:
            mask = bits;
            break;
        default:
            if constexpr (Pthread)
                ctx.ret0 = GuestErrno(EINVAL);
            else
                Fail(ctx, EINVAL);
            return;
        }
    }
    if (ctx.args[2])
        mem.WriteWord(ctx.args[2], old);
}

template <bool Simple> void Sigaction(wa_host_call_ctx_t& ctx) {
    std::lock_guard lock(ctx.dbt->runtime_meta_mutex);
    const GuestMemory mem(ctx);
    const auto signo = ctx.args[0];
    if (!signo || signo > kMaxGuestSignal || signo == 9 || signo == 19)
        return Fail(ctx, EINVAL);
    auto& signal = ctx.dbt->bionic->signals[signo]; // handler, mask, flags
    auto replacement = signal;
    if constexpr (Simple) {
        ctx.ret0 = signal[0];
        replacement = {ctx.args[1], 0, 0};
    } else {
        const size_t handler = mem.width() == 8 ? 8 : 0;
        const size_t mask = handler + mem.width(), flags = mem.width() == 8 ? 0 : 8;
        const auto src = ctx.args[1], dst = ctx.args[2];
        if (src)
            replacement = {mem.ReadWord(src + handler), mem.ReadWord(src + mask),
                           mem.Read<uint32_t>(src + flags)};
        if (dst) {
            mem.WriteWord(dst + handler, signal[0]);
            mem.WriteWord(dst + mask, signal[1]);
            mem.Write<uint32_t>(dst + flags, signal[2]);
            mem.WriteWord(dst + 3 * mem.width(), 0);
        }
    }
    signal = replacement;
}

void Sigaltstack(wa_host_call_ctx_t& ctx) {
    constexpr uint32_t kDisabled = 2, kAutodisarm = 1u << 31;
    constexpr uint64_t kMinSize = 2048;
    const GuestMemory mem(ctx);
    auto& stack = CurrentThread(*ctx.dbt)->signal_stack;
    auto next = stack;
    const auto input = ctx.args[0], output = ctx.args[1];
    const auto flags_offset = mem.width(), size_offset = 2 * mem.width();
    if (input) {
        const auto flags = mem.Read<uint32_t>(input + flags_offset);
        if (flags != 0 && flags != kDisabled && flags != kAutodisarm) return Fail(ctx, EINVAL);
        next = {};
        if (flags != kDisabled) {
            next = {mem.ReadWord(input), mem.ReadWord(input + size_offset), flags};
            if (next.size < kMinSize) return Fail(ctx, ENOMEM);
        }
    }
    if (output) {
        mem.WriteWord(output, stack.address);
        mem.WriteWord(output + flags_offset, stack.flags);
        mem.WriteWord(output + size_offset, stack.size);
    }
    stack = next;
}

void Pending(wa_host_call_ctx_t& ctx) {
    GuestMemory(ctx).WriteWord(ctx.args[0], CurrentThread(*ctx.dbt)->pending_signals);
}

void Raise(wa_host_call_ctx_t& ctx) {
    auto& dbt = *ctx.dbt;
    const auto signo = ctx.args[0];
    if (!signo || signo > 64)
        return Fail(ctx, EINVAL);
    const auto bit = uint64_t{1} << (signo - 1);
    uint64_t handler;
    {
        std::lock_guard lock(dbt.runtime_meta_mutex);
        handler = dbt.bionic->signals[signo][0];
    }
    if (CurrentThread(dbt)->signal_mask & bit)
        CurrentThread(dbt)->pending_signals |= bit;
    else if (handler > 1) {
        const uint64_t args[]{signo, 0, 0};
        uint64_t unused;
        CheckGuest(wa_dbt_call(&dbt, handler, args, 3, &unused));
    }
}

void Kill(wa_host_call_ctx_t& ctx) {
    const auto pid = static_cast<int32_t>(ctx.args[0]);
    const auto signo = static_cast<uint32_t>(ctx.args[1]);
    if (signo > 64)
        return Fail(ctx, EINVAL);
    // There is one process and one process group in this guest namespace.
    if (pid < -1 || pid > 1)
        return Fail(ctx, ESRCH);
    if (signo) {
        ctx.args[0] = signo;
        Raise(ctx);
    }
}

void Sigwait(wa_host_call_ctx_t& ctx) {
    auto& dbt = *ctx.dbt;
    const GuestMemory mem(ctx);
    auto& pending = CurrentThread(dbt)->pending_signals;
    const auto mask = mem.ReadWord(ctx.args[0]);
    while (!(pending & mask)) {
        ArmWait(dbt, WaitKind::Signal, CurrentThread(dbt)->id);
        if (pending & mask) break;
        if (const auto error = Park(dbt, WaitKind::Signal, CurrentThread(dbt)->id)) {
            ctx.ret0 = error;
            return;
        }
    }
    const auto signal = std::countr_zero(pending & mask);
    pending &= ~(uint64_t{1} << signal);
    CurrentThread(dbt)->wait = {};
    mem.Write<int32_t>(ctx.args[1], signal + 1);
}

void Sigsuspend(wa_host_call_ctx_t& ctx) {
    auto& dbt = *ctx.dbt;
    auto& thread = *CurrentThread(dbt);
    const auto mask = GuestMemory(ctx).ReadWord(ctx.args[0]) & ~UINT64_C(0x40100); // SIGKILL/SIGSTOP.
    struct RestoreMask {
        GuestThread& thread;
        uint64_t previous;
        ~RestoreMask() { thread.signal_mask = previous; }
    } restore{thread, thread.signal_mask.exchange(mask)};
    while (true) {
        const auto pending = thread.pending_signals & ~mask;
        if (!pending) {
            if (const auto error = Park(dbt, WaitKind::Signal, thread.id)) {
                SetErrno(dbt, error);
                ctx.ret0 = UINT64_MAX;
                return;
            }
            continue;
        }
        const auto index = std::countr_zero(pending);
        const uint64_t bit = uint64_t{1} << index;
        thread.pending_signals &= ~bit;
        const auto [handler, blocked, flags] = [&] {
            std::lock_guard lock(dbt.runtime_meta_mutex);
            return dbt.bionic->signals[index + 1];
        }();
        if (handler <= 1) continue;
        thread.wait = {};
        thread.signal_mask |= blocked | (flags & 0x40000000 ? 0 : bit); // SA_NODEFER.
        const uint64_t args[]{static_cast<uint64_t>(index + 1), 0, 0};
        uint64_t unused;
        CheckGuest(wa_dbt_call(&dbt, handler, args, std::size(args), &unused));
        return Fail(ctx, EINTR);
    }
}

void Tgkill(wa_host_call_ctx_t& ctx) {
    auto& dbt = *ctx.dbt;
    const auto pid = static_cast<int32_t>(ctx.args[0]);
    const auto tid = static_cast<int32_t>(ctx.args[1]);
    const auto signo = static_cast<uint32_t>(ctx.args[2]);
    if (pid <= 0 || tid <= 0 || signo > 64) return Fail(ctx, EINVAL);
    {
        std::lock_guard lock(dbt.scheduler_mutex);
        auto* thread = pid == 1 ? FindThread(dbt, tid) : nullptr;
        if (!thread || thread->exited) return Fail(ctx, ESRCH);
        if (signo) thread->pending_signals |= uint64_t{1} << (signo - 1);
    }
    if (signo) Wake(dbt, WaitKind::Signal, tid);
}

void PthreadKill(wa_host_call_ctx_t& ctx) {
    auto& dbt = *ctx.dbt;
    const auto signo = ctx.args[1], id = ctx.args[0];
    if (signo > 64) {
        ctx.ret0 = GuestErrno(EINVAL);
        return;
    }
    {
        std::lock_guard lock(dbt.scheduler_mutex);
        auto* thread = FindThread(dbt, id);
        if (!thread || thread->exited) {
            ctx.ret0 = GuestErrno(ESRCH);
            return;
        }
        if (signo) thread->pending_signals |= uint64_t{1} << (signo - 1);
    }
    if (signo) Wake(dbt, WaitKind::Signal, id);
}

void Syscall(wa_host_call_ctx_t& ctx) {
    auto& dbt = *ctx.dbt;
    const auto number = ctx.args[0];
    const bool arm = ctx.arch == WA_ARCH_ARM32;
    if (number == (arm ? 224 : 178))
        return Tid(ctx);
    if (number == (arm ? 20 : 172))
        return Pid(ctx);
    if (HandleFdSyscall(ctx, number)) return;
    if (number == (arm ? 240 : 98) || (arm && number == 422))
        return FutexSyscall(ctx, arm && number == 422);
    Fail(ctx, ENOSYS);
}

} // namespace

std::optional<std::string> GetGuestEnvironment(wa_dbt& dbt, std::string_view name) {
    std::lock_guard lock(dbt.runtime_meta_mutex);
    const auto address = EnvironmentValueAddress(dbt, name);
    if (!address) return std::nullopt;
    return GuestMemory(dbt.mmu, dbt.arch).String(address);
}

void SetGuestEnvironment(wa_dbt& dbt, std::string_view name,
                         std::optional<std::string_view> value, bool overwrite) {
    std::lock_guard lock(dbt.runtime_meta_mutex);
    auto& entries = dbt.bionic->environment;
    const auto existing = entries.find(name);
    if (existing != entries.end() ? (value && !overwrite) : !value) return;
    const auto old = existing == entries.end() ? 0 : existing->second;
    auto updated = entries;
    std::optional<GuestBuffer> added;
    if (value) {
        const auto pair = std::string(name) + "=" + std::string(*value);
        added.emplace(dbt, pair.size() + 1);
        GuestMemory(dbt.mmu, dbt.arch).Write(added->address, pair.c_str(), pair.size() + 1);
        updated.insert_or_assign(std::string(name), added->address);
    } else {
        updated.erase(updated.find(name));
    }
    PublishEnvironment(dbt, updated);
    entries.swap(updated);
    if (added) added->address = 0;
    FreeGuest(dbt, old);
}

void WriteGuestTm(wa_dbt& dbt, uint64_t address, const struct tm& value) {
    const GuestMemory mem(dbt.mmu, dbt.arch);
    const int32_t fields[] = {value.tm_sec,  value.tm_min,  value.tm_hour,
                              value.tm_mday, value.tm_mon,  value.tm_year,
                              value.tm_wday, value.tm_yday, value.tm_isdst};
    mem.Write(address, fields, sizeof(fields));
    const auto offset = AlignUp(sizeof(fields), mem.width());
    mem.WriteWord(address + offset, value.tm_gmtoff);
    mem.WriteWord(address + offset + mem.width(),
                  value.tm_zone ? InternString(dbt, value.tm_zone) : 0);
}

struct tm ReadGuestTm(const GuestMemory& mem, uint64_t address) {
    int32_t fields[9];
    mem.Read(address, fields, sizeof(fields));
    struct tm result{};
    result.tm_sec = fields[0];
    result.tm_min = fields[1];
    result.tm_hour = fields[2];
    result.tm_mday = fields[3];
    result.tm_mon = fields[4];
    result.tm_year = fields[5];
    result.tm_wday = fields[6];
    result.tm_yday = fields[7];
    result.tm_isdst = fields[8];
    result.tm_gmtoff =
        SignedWord(mem, mem.ReadWord(address + AlignUp(sizeof(fields), mem.width())));
    return result;
}

void RegisterPosix(wa_dbt& dbt) {
    auto& state = *dbt.bionic;
    const GuestMemory mem(dbt.mmu, dbt.arch);
    const auto globals = AllocateGuest(dbt, 10 * mem.width());
    if (!globals)
        throw GuestFault{WA_ERR_NOMEM};
    state.environ = globals;
    state.timezone = globals + mem.width();
    state.daylight = globals + 2 * mem.width();
    state.tzname = globals + 3 * mem.width();
    const std::pair<const char*, uint64_t> names[] = {
        {"environ", state.environ},
        {"timezone", state.timezone},
        {"daylight", state.daylight},
        {"tzname", state.tzname},
        {"optarg", globals + 5 * mem.width()},
        {"optind", globals + 6 * mem.width()},
        {"opterr", globals + 7 * mem.width()},
        {"optopt", globals + 8 * mem.width()},
    };
    for (const auto& [name, address] : names)
        CheckGuest(RegisterData(dbt, "libc.so", name, address));
    mem.Write<int32_t>(globals + 6 * mem.width(), 1);
    mem.Write<int32_t>(globals + 7 * mem.width(), 1);
    for (const auto& [name, value] : kAndroidEnvironment)
        state.environment.emplace(name, CopyString(dbt, std::string(name) + "=" + std::string(value)));
    PublishEnvironment(dbt, state.environment);
    wa_host_call_ctx_t context{.dbt = &dbt, .mmu = dbt.mmu, .arch = dbt.arch};
    SetTimezone(context);

    const Builtin c[] = {
        {"__errno", Dispatch<Errno>},
        {"strerror", Dispatch<ErrorString<ErrorText::Static>>},
        {"strerror_r", Dispatch<ErrorString<ErrorText::Posix>>},
        {"__gnu_strerror_r", Dispatch<ErrorString<ErrorText::Gnu>>},
        {"getenv", Dispatch<Env<Environment::Get>>},
        {"setenv", Dispatch<Env<Environment::Set>>},
        {"unsetenv", Dispatch<Env<Environment::Unset>>},
        {"sysconf", Dispatch<Sysconf>},
        {"getpagesize", Dispatch<PageSize>},
        {"posix_memalign", Dispatch<AlignedAllocate<true>>},
        {"memalign", Dispatch<AlignedAllocate<false>>},
        {"aligned_alloc", Dispatch<AlignedAllocate<false>>},
        {"time", Dispatch<GetTime>},
        {"gettimeofday", Dispatch<TimeOfDay>},
        {"clock_gettime", Dispatch<ClockTime>},
        {"clock_getres", Dispatch<ClockResolution>},
        {"times", Dispatch<ProcessTimes>},
        {"clock", Dispatch<ClockTicks>},
        {"gmtime", Dispatch<CalendarTime<false, false>>},
        {"localtime", Dispatch<CalendarTime<true, false>>},
        {"gmtime_r", Dispatch<CalendarTime<false, true>>},
        {"localtime_r", Dispatch<CalendarTime<true, true>>},
        {"mktime", Dispatch<MakeTime<true>>},
        {"timegm", Dispatch<MakeTime<false>>},
        {"ctime", Dispatch<CalendarText<false>>},
        {"asctime", Dispatch<CalendarText<true>>},
        {"difftime", Dispatch<DiffTime>},
        {"tzset", Dispatch<SetTimezone>},
        {"getpid", Dispatch<Pid>},
        {"getppid", Dispatch<ParentPid>},
        {"gettid", Dispatch<Tid>},
        {"getuid", Dispatch<Uid>},
        {"geteuid", Dispatch<Uid>},
        {"getgid", Dispatch<Uid>},
        {"getegid", Dispatch<Uid>},
        {"uname", Dispatch<Uname>},
        {"gethostname", Dispatch<GetHostname>},
        {"setuid", Dispatch<SetUid>},
        {"setgid", Dispatch<SetUid>},
        {"setgroups", Dispatch<SetGroups>},
        {"getgrgid_r", Dispatch<GetGroup>},
        {"getrlimit", Dispatch<ResourceLimits<false>>},
        {"setrlimit", Dispatch<ResourceLimits<true>>},
        {"sysinfo", Dispatch<SystemInfo>},
        {"nice", Dispatch<Nice>},
        {"getpriority", Dispatch<ProcessPriority<false>>},
        {"setpriority", Dispatch<ProcessPriority<true>>},
        {"regcomp", Dispatch<CompilePosixRegex>},
        {"regexec", Dispatch<ExecutePosixRegex>},
        {"regfree", Dispatch<FreePosixRegex>},
        {"prctl", Dispatch<Prctl>},
        {"syscall", Dispatch<Syscall>},
        {"sched_get_priority_min", Dispatch<Priority<false>>},
        {"sched_get_priority_max", Dispatch<Priority<true>>},
        {"sched_getparam", Dispatch<Scheduling<false>>},
        {"sched_getaffinity", Dispatch<GetAffinity>},
        {"sched_getcpu", Dispatch<CurrentCpu>},
        {"__sched_cpucount", Dispatch<CpuCount>},
        {"sched_setscheduler", Dispatch<Scheduling<true>>},
        {"openlog", Dispatch<OpenLog>},
        {"closelog", Dispatch<CloseLog>},
        {"setlogmask", Dispatch<LogMask>},
        {"syslog", Dispatch<Syslog>},
        {"exit", Dispatch<ExitProcess>},
        {"_exit", Dispatch<ExitProcess>},
        {"_Exit", Dispatch<ExitProcess>},
        {"fork", Dispatch<UnsupportedProcess>},
        {"ptrace", Dispatch<UnsupportedProcess>},
        {"basename", Dispatch<BaseName>},
        {"dirname", Dispatch<DirName>},
        {"getprogname", Dispatch<GetProgramName>},
        {"vfork", Dispatch<UnsupportedProcess>},
        {"execvp", Dispatch<UnsupportedProcess>},
        {"execlp", Dispatch<UnsupportedProcess>},
        {"system", Dispatch<UnsupportedProcess>},
        {"sched_setaffinity", Dispatch<UnsupportedProcess>},
        {"daemon", Dispatch<UnsupportedProcess>},
        {"setsid", Dispatch<CreateSession>},
        {"wait", Dispatch<WaitPid>},
        {"waitpid", Dispatch<WaitPid>},
        {"vmsplice", Dispatch<UnsupportedProcess>},
        {"srand", Dispatch<Seed>},
        {"srandom", Dispatch<Seed>},
        {"rand", Dispatch<Random<false>>},
        {"random", Dispatch<Random<false>>},
        {"rand_r", Dispatch<Random<true>>},
        {"arc4random", Dispatch<SecureRandom>},
        {"erand48", Dispatch<Random48<0>>},
        {"nrand48", Dispatch<Random48<1>>},
        {"jrand48", Dispatch<Random48<2>>},
        {"getpwnam", Dispatch<Passwd<false>>},
        {"getpwuid_r", Dispatch<Passwd<true>>},
        {"getrusage", Dispatch<Usage>},
        {"__libc_current_sigrtmax", Dispatch<CurrentSignalRtMax>},
        {"sigemptyset", Dispatch<Sigset<SignalSet::Empty>>},
        {"sigfillset", Dispatch<Sigset<SignalSet::Fill>>},
        {"sigaddset", Dispatch<Sigset<SignalSet::Add>>},
        {"sigdelset", Dispatch<Sigset<SignalSet::Del>>},
        {"sigismember", Dispatch<Sigset<SignalSet::Contains>>},
        {"sigaction", Dispatch<Sigaction<false>>},
        {"sigaltstack", Dispatch<Sigaltstack>},
        {"signal", Dispatch<Sigaction<true>>},
        {"pthread_sigmask", Dispatch<Sigmask<true>>},
        {"sigprocmask", Dispatch<Sigmask<false>>},
        {"sigpending", Dispatch<Pending>},
        {"sigwait", Dispatch<Sigwait>},
        {"sigsuspend", Dispatch<Sigsuspend>},
        {"raise", Dispatch<Raise>},
        {"kill", Dispatch<Kill>},
        {"tgkill", Dispatch<Tgkill>},
        {"pthread_kill", Dispatch<PthreadKill>},
    };
    Register(dbt, "libc.so", c);
#ifdef __EMSCRIPTEN__
    RegisterFastHost(dbt, "__errno", FastErrno);
    RegisterFastHost(dbt, "posix_memalign", FastAlignedAllocate<true>);
    RegisterFastHost(dbt, "memalign", FastAlignedAllocate<false>);
    RegisterFastHost(dbt, "aligned_alloc", FastAlignedAllocate<false>);
#endif
    RegisterGuestJumps(dbt);
}

} // namespace wa::dbt
