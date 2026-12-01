#include "kernel_internal.h"

#if defined(__EMSCRIPTEN__)
extern "C" WA_IMPORT(clock_ns) int64_t host_clock_ns(int32_t realtime);
#else
#include <chrono>
#include <time.h>
#endif

int64_t wa::clock_ns(int32_t linux_clock) {
    const bool realtime = linux_clock == 0 || linux_clock == 5;
    if (!realtime && linux_clock != 1 && linux_clock != 4 && linux_clock != 6 &&
        linux_clock != 7) {
        return -1;
    }
#if defined(__EMSCRIPTEN__)
    return host_clock_ns(realtime);
#else
    using namespace std::chrono;
    if (realtime) {
        return duration_cast<nanoseconds>(system_clock::now().time_since_epoch()).count();
    }
    if (linux_clock == 7) {
#if defined(__linux__) && defined(CLOCK_BOOTTIME)
        constexpr clockid_t boot_clock = CLOCK_BOOTTIME;
#else
        constexpr clockid_t boot_clock = CLOCK_MONOTONIC;
#endif
        timespec boot{};
        if (::clock_gettime(boot_clock, &boot) == 0) {
            return boot.tv_sec * kNsPerSecond + boot.tv_nsec;
        }
    }
    return duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
#endif
}
