#include <arm_neon.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <malloc.h>
#include <math.h>
#include <netdb.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/eventfd.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

extern uint32_t wa_fixture_route(uint32_t first, uint32_t second);
// Bypass the NDK's inline ctype implementation to exercise the host symbol.
extern int guest_isspace(int value) __asm__("isspace");

volatile uint32_t wa_ctor_value;
volatile uint32_t wa_data = 19;
volatile uint32_t wa_bss[2049];
uint32_t wa_table[3] = {11, 42, 99};
uint32_t* volatile wa_relocated_pointer = &wa_table[1];

__attribute__((aligned(4096), used)) const uint8_t wa_cold[256 * 1024] = {
    0x73,
    [256 * 1024 - 1] = 0x89,
};

__attribute__((constructor)) static void Initialize(void) {
    wa_ctor_value = 0x13579bdf;
    wa_bss[0] = 37;
}

uint32_t wa_get_data(void) {
    return wa_data;
}

uint32_t wa_add_data(uint32_t increment) {
    wa_data += increment;
    return wa_data;
}

uint32_t wa_read_relocated(void) {
    return *wa_relocated_pointer;
}

uint32_t wa_sum6(uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t e, uint32_t f) {
    return a + 2 * b + 3 * c + 4 * d + 5 * e + 6 * f;
}

#if defined(__arm__)
__attribute__((target("arm"))) uint32_t wa_arm_entry(uint32_t value) {
    return value ^ 0x12u;
}
#elif defined(__aarch64__)
uint64_t wa_read_cache_type(void) {
    uint64_t value;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(value));
    return value;
}

__attribute__((noinline)) uint64_t wa_native_worker_compute(uint64_t seed, unsigned count) {
    for (unsigned i = 0; i < count; ++i) {
        seed ^= seed << 13;
        seed ^= seed >> 7;
        seed ^= seed << 17;
    }
    return seed;
}

enum { worker_count = 4, worker_rounds = 4, atomic_rounds = 2048 };
struct PoolFixture {
    pthread_mutex_t mutex;
    pthread_cond_t condition;
    pthread_key_t key;
    unsigned arrivals;
    int start;
    uint64_t counter;
    unsigned count;
    uint64_t (*callback)(uint64_t);
};
struct PoolArgument {
    struct PoolFixture* fixture;
    uint64_t seed;
    uint64_t checksum;
    int error;
};

static void* PoolThread(void* arg) {
    struct PoolArgument* worker = arg;
    struct PoolFixture* test = worker->fixture;
    pthread_mutex_lock(&test->mutex);
    ++test->arrivals;
    pthread_cond_broadcast(&test->condition);
    while (!test->start) pthread_cond_wait(&test->condition, &test->mutex);
    pthread_mutex_unlock(&test->mutex);

    if (pthread_setspecific(test->key, worker)) {
        worker->error = 6;
        return arg;
    }
    for (unsigned round = 0; round < worker_rounds; ++round) {
        volatile uint64_t* mapping = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                                          MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        uint64_t* allocation = malloc(sizeof(*allocation));
        if (mapping == MAP_FAILED || !allocation) {
            worker->error = 1;
            return arg;
        }
        *mapping = worker->seed + round;
        const int thread_errno = 1000 + (int)worker->seed + (int)round;
        errno = thread_errno;
        *allocation = wa_native_worker_compute(*mapping, test->count);
        if (errno != thread_errno || pthread_getspecific(test->key) != worker) {
            worker->error = 7;
            return arg;
        }
        if (mprotect((void*)mapping, 4096, PROT_READ) || *mapping != worker->seed + round ||
            munmap((void*)mapping, 4096)) worker->error = 2;
        worker->checksum ^= *allocation;
        free(allocation);
        for (unsigned i = 0; i < atomic_rounds; ++i) {
            uint64_t value;
            unsigned failed;
            __asm__ volatile("1: ldaxr %0, [%2]\n"
                             "add %0, %0, #1\n"
                             "stlxr %w1, %0, [%2]\n"
                             "cbnz %w1, 1b"
                             : "=&r"(value), "=&r"(failed) : "r"(&test->counter) : "memory");
        }
        struct timespec until;
        if (clock_gettime(CLOCK_REALTIME, &until)) {
            worker->error = 8;
            return arg;
        }
        until.tv_nsec += 1000000;
        if (until.tv_nsec >= 1000000000) {
            ++until.tv_sec;
            until.tv_nsec -= 1000000000;
        }
        pthread_mutex_lock(&test->mutex);
        const int status = pthread_cond_timedwait(&test->condition, &test->mutex, &until);
        pthread_mutex_unlock(&test->mutex);
        if (status != ETIMEDOUT) {
            worker->error = 9;
            return arg;
        }
    }
    pthread_setspecific(test->key, NULL);
    if (test->callback(worker->checksum) != (worker->checksum ^ 0x4827)) worker->error = 3;
    return arg;
}

uint64_t wa_native_workers_check(unsigned count, uint64_t (*callback)(uint64_t), uint64_t expected) {
    struct PoolFixture fixture = {.mutex = PTHREAD_MUTEX_INITIALIZER, .condition = PTHREAD_COND_INITIALIZER,
                                  .count = count, .callback = callback};
    struct PoolArgument workers[worker_count] = {0};
    pthread_t threads[worker_count];
    if (pthread_key_create(&fixture.key, NULL)) return 6;
    for (unsigned i = 0; i < worker_count; ++i) {
        workers[i].fixture = &fixture;
        workers[i].seed = 0x913 + i * worker_rounds;
        if (pthread_create(&threads[i], NULL, PoolThread, &workers[i])) return 1;
    }
    pthread_mutex_lock(&fixture.mutex);
    while (fixture.arrivals < worker_count) pthread_cond_wait(&fixture.condition, &fixture.mutex);
    fixture.start = 1;
    pthread_cond_broadcast(&fixture.condition);
    pthread_mutex_unlock(&fixture.mutex);
    uint64_t checksum = 0;
    for (unsigned i = 0; i < worker_count; ++i) {
        void* result = NULL;
        if (pthread_join(threads[i], &result) || result != &workers[i] || workers[i].error) return 2;
        checksum ^= workers[i].checksum;
    }
    if (pthread_key_delete(fixture.key) || pthread_cond_destroy(&fixture.condition) ||
        pthread_mutex_destroy(&fixture.mutex)) return 3;
    if (fixture.counter != worker_count * worker_rounds * atomic_rounds) return 4;
    return checksum == expected ? 0 : 5;
}

enum { relay_count = 12, relay_rounds = 48 };
struct RelayFixture {
    pthread_mutex_t mutex;
    pthread_cond_t condition;
    int descriptors[relay_count][2];
    unsigned turn;
};
struct RelayArgument {
    struct RelayFixture* fixture;
    unsigned index;
};

static void* RelayThread(void* opaque) {
    struct RelayArgument* arg = opaque;
    struct RelayFixture* test = arg->fixture;
    const unsigned next = (arg->index + 1) % relay_count;
    for (unsigned round = 0; round < relay_rounds; ++round) {
        pthread_mutex_lock(&test->mutex);
        while (test->turn != arg->index) pthread_cond_wait(&test->condition, &test->mutex);
        pthread_mutex_unlock(&test->mutex);

        unsigned* token = malloc(sizeof(*token));
        if (!token || read(test->descriptors[arg->index][0], token, sizeof(*token)) != sizeof(*token))
            return (void*)1;
        if (*token != relay_count * round + arg->index) return (void*)2;
        ++*token;
        if (write(test->descriptors[next][1], token, sizeof(*token)) != sizeof(*token)) return (void*)3;
        free(token);

        pthread_mutex_lock(&test->mutex);
        test->turn = next;
        pthread_cond_broadcast(&test->condition);
        pthread_mutex_unlock(&test->mutex);
    }
    return NULL;
}

int wa_native_workers_relay(void) {
    struct RelayFixture fixture = {.mutex = PTHREAD_MUTEX_INITIALIZER, .condition = PTHREAD_COND_INITIALIZER};
    struct RelayArgument args[relay_count];
    pthread_t threads[relay_count];
    for (unsigned i = 0; i < relay_count; ++i)
        if (pipe(fixture.descriptors[i])) return 1;
    for (unsigned i = 0; i < relay_count; ++i) {
        args[i] = (struct RelayArgument){&fixture, i};
        if (pthread_create(&threads[i], NULL, RelayThread, &args[i])) return 2;
    }
    unsigned token = 0;
    if (write(fixture.descriptors[0][1], &token, sizeof(token)) != sizeof(token)) return 3;
    for (unsigned i = 0; i < relay_count; ++i) {
        void* result;
        if (pthread_join(threads[i], &result) || result) return 4;
    }
    if (read(fixture.descriptors[0][0], &token, sizeof(token)) != sizeof(token)) return 5;
    for (unsigned i = 0; i < relay_count; ++i) {
        close(fixture.descriptors[i][0]);
        close(fixture.descriptors[i][1]);
    }
    return token != relay_count * relay_rounds || pthread_cond_destroy(&fixture.condition) ||
        pthread_mutex_destroy(&fixture.mutex) ? 6 : 0;
}

static pthread_once_t nested_once = PTHREAD_ONCE_INIT;
static int nested_started[2], nested_resume[2], nested_result;
static uint64_t (*nested_foreground)(uint64_t);

static int CompareInt(const void* a, const void* b) {
    return *(const int*)a - *(const int*)b;
}

static int CompareNested(const void* a, const void* b) {
    const int keys[] = {1, 2, 3, 4};
    const int* key = bsearch(a, keys, 4, sizeof(keys[0]), CompareInt);
    return key ? CompareInt(key, b) : 0;
}

static void InitializeNested(void) {
    unsigned token = 7;
    errno = EDOM;
    if (write(nested_started[1], &token, sizeof(token)) != sizeof(token) ||
        read(nested_resume[0], &token, sizeof(token)) != sizeof(token) ||
        token != 11 || nested_foreground(token) != (token ^ 0x4827) || errno != EDOM) {
        nested_result = 1;
        return;
    }
    int keys[] = {4, 1, 3, 2};
    qsort(keys, 4, sizeof(keys[0]), CompareNested);
    for (int i = 0; i < 4; ++i)
        if (keys[i] != i + 1) nested_result = 2;
}

static void* NestedOnceThread(void* ignored) {
    (void)ignored;
    return (void*)(uintptr_t)pthread_once(&nested_once, InitializeNested);
}

int wa_native_workers_nested(uint64_t (*callback)(uint64_t)) {
    nested_foreground = callback;
    if (pipe(nested_started) || pipe(nested_resume)) return 1;
    pthread_t thread;
    if (pthread_create(&thread, NULL, NestedOnceThread, NULL)) return 2;
    unsigned token;
    if (read(nested_started[0], &token, sizeof(token)) != sizeof(token) || token != 7) return 3;
    token = 11;
    if (write(nested_resume[1], &token, sizeof(token)) != sizeof(token)) return 4;
    void* result;
    if (pthread_join(thread, &result) || result || pthread_once(&nested_once, InitializeNested)) return 5;
    for (unsigned i = 0; i < 2; ++i) {
        close(nested_started[i]);
        close(nested_resume[i]);
    }
    return nested_result;
}

struct CallbackAffinityFixture {
    uint64_t (*foreground)(uint64_t);
    int (*on_pool)(void);
};

static void* CallbackAffinityThread(void* arg) {
    const struct CallbackAffinityFixture* fixture = arg;
    if (!fixture->on_pool()) return (void*)1;
    for (unsigned phase = 0; phase < 2; ++phase) {
        for (uint64_t call = 0; call < 6; ++call)
            if (fixture->foreground(call) != (call ^ 0x4827)) return (void*)2;
        const struct timespec brief_wait = {.tv_nsec = 1000000};
        if (nanosleep(&brief_wait, NULL) || !fixture->on_pool()) return (void*)3;
        if (phase == 0) {
            if (!wa_native_worker_compute(0x913, 1 << 22) || !fixture->on_pool()) return (void*)4;
        }
    }
    return NULL;
}

int wa_native_workers_callback_affinity(uint64_t (*foreground)(uint64_t), int (*on_pool)(void)) {
    struct CallbackAffinityFixture fixture = {foreground, on_pool};
    pthread_t thread;
    void* result = NULL;
    if (pthread_create(&thread, NULL, CallbackAffinityThread, &fixture) || pthread_join(thread, &result)) return 7;
    return (int)(uintptr_t)result;
}

static void* PlaybackAffinityThread(void* arg) {
    const struct CallbackAffinityFixture* fixture = arg;
    for (uint64_t call = 0; call < 3; ++call) {
        if (fixture->foreground(call) != (call ^ 0x4827)) return (void*)1;
    }
    if (!wa_native_worker_compute(0x913, 1 << 18) || !fixture->on_pool()) return (void*)3;
    return NULL;
}

int wa_native_workers_playback_affinity(uint64_t (*foreground)(uint64_t), int (*on_pool)(void)) {
    struct CallbackAffinityFixture fixture = {foreground, on_pool};
    pthread_t thread;
    void* result = NULL;
    if (pthread_create(&thread, NULL, PlaybackAffinityThread, &fixture) || pthread_join(thread, &result)) return 4;
    return (int)(uintptr_t)result;
}

#if defined(__aarch64__)
static int OpenRelayStream(unsigned port) {
    char service[6];
    unsigned digit = sizeof(service) - 1;
    service[digit] = '\0';
    do { service[--digit] = '0' + port % 10; } while ((port /= 10) != 0);
    const struct addrinfo hints = {.ai_family = AF_INET, .ai_socktype = SOCK_STREAM};
    struct addrinfo* addr = NULL;
    if (getaddrinfo("localhost", service + digit, &hints, &addr)) return -1;
    const int fd = socket(addr->ai_family, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    const int connected = fd < 0 ? -1 : connect(fd, addr->ai_addr, addr->ai_addrlen);
    freeaddrinfo(addr);
    if (fd < 0) return -1;
    struct pollfd ready = {.fd = fd, .events = POLLOUT};
    int error = 0;
    socklen_t size = sizeof(error);
    if (connected && (errno != EINPROGRESS || poll(&ready, 1, 5000) != 1 ||
                      getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &size) || error)) {
        close(fd);
        return -1;
    }
    const int alias = dup(fd);
    close(fd);
    if (alias < 0) return -1;
    if (fcntl(alias, F_SETFL, 0)) {
        close(alias);
        return -1;
    }
    return alias;
}

static int RelayStreams(int a, int b) {
    const int epoll = epoll_create1(EPOLL_CLOEXEC);
    if (epoll < 0) return __LINE__;
    const int sockets[] = {a, b};
    unsigned open = 2;
    int failure = 0;
    for (unsigned i = 0; i < 2; ++i) {
        struct epoll_event watch = {.events = EPOLLIN | EPOLLRDHUP, .data.u32 = i};
        if (epoll_ctl(epoll, EPOLL_CTL_ADD, sockets[i], &watch)) failure = __LINE__;
    }
    while (!failure && open) {
        struct epoll_event ready;
        if (epoll_wait(epoll, &ready, 1, 10000) != 1) { failure = __LINE__; break; }
        const int from = sockets[ready.data.u32], to = sockets[1 - ready.data.u32];
        char buffer[8192];
        const ssize_t count = recv(from, buffer, sizeof(buffer), MSG_DONTWAIT);
        if (count < 0) {
            if (errno != EAGAIN) failure = __LINE__;
        } else if (count == 0) {
            if (epoll_ctl(epoll, EPOLL_CTL_DEL, from, NULL) || shutdown(to, SHUT_WR)) failure = __LINE__;
            --open;
        } else {
            for (ssize_t sent = 0; sent < count;) {
                struct iovec part = {.iov_base = buffer + sent, .iov_len = count - sent};
                const struct msghdr message = {.msg_iov = &part, .msg_iovlen = 1};
                const ssize_t size = sendmsg(to, &message, MSG_NOSIGNAL);
                if (size <= 0) { failure = __LINE__; break; }
                sent += size;
            }
        }
    }
    if (close(epoll) && !failure) failure = __LINE__;
    return failure;
}

void* wa_native_worker_tls_relay(void* ports) {
    const unsigned packed = (unsigned)(uintptr_t)ports;
    const int client = OpenRelayStream(packed & 0xffff);
    if (client < 0) return (void*)(uintptr_t)__LINE__;
    const int server = OpenRelayStream(packed >> 16);
    int result = server < 0 ? __LINE__ : RelayStreams(client, server);
    if (server >= 0 && close(server) && !result) result = __LINE__;
    if (close(client) && !result) result = __LINE__;
    return (void*)(uintptr_t)result;
}
#endif

uint64_t wa_native_worker_start(void* (*entry)(void*), void* argument) {
    pthread_t thread;
    return pthread_create(&thread, NULL, entry, argument) ? 0 : (uint64_t)thread;
}

void* wa_native_worker_run(void* argument) {
    uint64_t (*call)(void) = argument;
    return (void*)(uintptr_t)call();
}

void* wa_native_worker_gated_call(void* argument) {
    const struct {
        uint64_t entry;
        uint32_t ready;
    }* call = argument;
    while (!__atomic_load_n(&call->ready, __ATOMIC_ACQUIRE)) sched_yield();
    return (void*)(uintptr_t)((uint64_t (*)(void))(uintptr_t)call->entry)();
}

void* wa_native_worker_sleep(void* argument) {
    const unsigned ms = (uintptr_t)argument;
    const struct timespec delay = {.tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L};
    return (void*)(uintptr_t)(nanosleep(&delay, NULL) ? errno : 0);
}

static int CheckWorkerMetadata(void) {
    const char* paths[] = {"wa-immutable", "/system/etc/wa-immutable", "/apex/wa-immutable",
        "/vendor/etc/wa-immutable", "/data/app/example/base.apk", "/sys/devices/system/cpu/online",
        "/proc/cpuinfo", "/proc/self/status"};
    for (unsigned i = 0; i < sizeof(paths) / sizeof(paths[0]); ++i) {
        struct stat info;
        if (access(paths[i], R_OK) || access(paths[i], W_OK) != -1 || errno != EACCES) return 1;
        if (faccessat(AT_FDCWD, paths[i], F_OK, 0) || stat(paths[i], &info) || info.st_size != 8 ||
            !S_ISREG(info.st_mode) || lstat(paths[i], &info) || info.st_mode != (S_IFREG | 0444)) return 2;
    }
    return 0;
}

static void* WorkerFileIo(void* argument) {
    const int immutable = *(int*)argument;
    const int metadata = CheckWorkerMetadata();
    if (metadata) return (void*)(uintptr_t)metadata;
    struct stat mounted;
    if (syscall(__NR_newfstatat, AT_FDCWD, "/proc/cpuinfo", &mounted, AT_SYMLINK_NOFOLLOW) || mounted.st_size != 8)
        return (void*)3;

    for (unsigned i = 0; i < 32; ++i) {
        uint64_t data = 0;
        struct stat64 info;
        if (fstat64(immutable, &info) || info.st_size != 8 || !S_ISREG(info.st_mode) ||
            pread64(immutable, &data, sizeof(data), 0) != sizeof(data) || data != UINT64_C(0x123456789abcdef0))
            return (void*)4;
        const int fd = openat(AT_FDCWD, "/dev/null", O_RDWR | O_CLOEXEC);
        if (fd < 0 || fcntl(fd, F_GETFD) != FD_CLOEXEC || fcntl(fd, F_SETFD, 0) || fcntl(fd, F_GETFD))
            return (void*)5;
        const int copy = fcntl(fd, F_DUPFD_CLOEXEC, 100);
        if (copy < 100 || fcntl(copy, F_GETFD) != FD_CLOEXEC || fcntl(fd, F_SETFL, O_NONBLOCK) ||
            (fcntl(copy, F_GETFL) & (O_ACCMODE | O_NONBLOCK)) != (O_RDWR | O_NONBLOCK) || close(fd))
            return (void*)6;
        if (fstat64(copy, &info) || !S_ISCHR(info.st_mode) || info.st_size ||
            lseek64(copy, INT64_C(1) << 34, SEEK_SET) ||
            write(copy, &data, sizeof(data)) != sizeof(data) || read(copy, &data, sizeof(data)) ||
            pwrite64(copy, &data, sizeof(data), 0) != sizeof(data) || pread64(copy, &data, sizeof(data), 0) ||
            syscall(__NR_close, copy)) return (void*)7;

        int ends[2];
        if (syscall(__NR_pipe2, ends, O_NONBLOCK) || write(ends[1], &data, sizeof(data)) != sizeof(data)) return (void*)8;
        data = 0;
        if (read(ends[0], &data, sizeof(data)) != sizeof(data) || data != UINT64_C(0x123456789abcdef0) ||
            fstat64(ends[0], &info) || !S_ISFIFO(info.st_mode) || close(ends[0]) || close(ends[1])) return (void*)9;
        const int event = eventfd(1, EFD_NONBLOCK);
        if (event < 0 || read(event, &data, sizeof(data)) != sizeof(data) || data != 1 ||
            lseek64(event, 0, SEEK_SET) != -1 || errno != ESPIPE || close(event)) return (void*)10;
    }
    uint64_t entropy[2] = {0, 0};
    const int random = open("/dev/urandom", O_RDONLY);
    if (random < 0 || read(random, entropy, sizeof(entropy)) != sizeof(entropy) ||
        (!entropy[0] && !entropy[1]) || close(random)) return (void*)11;
    return NULL;
}

int wa_native_workers_file_io(int immutable) {
    pthread_t threads[8];
    if (chdir("/system/etc")) return 12;
    int status = 0;
    unsigned started = 0;
    for (; started < sizeof(threads) / sizeof(threads[0]); ++started) {
        if (!pthread_create(&threads[started], NULL, WorkerFileIo, &immutable)) continue;
        status = 13;
        break;
    }
    for (unsigned i = 0; i < started; ++i) {
        void* result = NULL;
        const int joined = pthread_join(threads[i], &result);
        if (!status) status = joined ? 14 : (int)(uintptr_t)result;
    }
    return status;
}

static void* WorkerPlatformIo(void* unused) {
    (void)unused;
    struct stat info;
    unsigned char header = 0;
    // This miss uses an existing MEMFS file under an immutable VFS prefix.
    if (access("/system/wa-platform", R_OK) || stat("/system/wa-platform", &info) || info.st_size != 4)
        return (void*)1;
    if (access("/proc/self/../self/maps", F_OK)) return (void*)2;
    const int fd = open("/system/wa-platform", O_RDWR);
    if (fd < 0 || fstat(fd, &info) || lseek64(fd, 1, SEEK_SET) != 1 || read(fd, &header, 1) != 1 || header != 'E')
        return (void*)3;
    struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
    if (fcntl(fd, F_GETLK, &lock) || lock.l_type != F_UNLCK || fcntl(fd, F_SETFL, O_NONBLOCK)) return (void*)4;
    const int saved_stderr = dup(STDERR_FILENO);
    if (saved_stderr < 0 || dup2(fd, STDERR_FILENO) != STDERR_FILENO || write(STDERR_FILENO, "o", 1) != 1 ||
        dup2(saved_stderr, STDERR_FILENO) != STDERR_FILENO || close(saved_stderr) || pwrite64(fd, "e", 1, 3) != 1 ||
        pread64(fd, &header, 1, 3) != 1 || header != 'e' || close(fd)) return (void*)5;
    return NULL;
}

int wa_native_workers_platform_io(void) {
    pthread_t thread;
    void* result = NULL;
    if (pthread_create(&thread, NULL, WorkerPlatformIo, NULL) || pthread_join(thread, &result)) return 6;
    return (int)(uintptr_t)result;
}

static const char access_first[] = "/tmp/wa-pool-access-first";
static const char access_second[] = "/tmp/wa-pool-access-second";

static int CheckAccess(int result, int error) {
    return error ? result == -1 && errno == error : result == 0;
}

static void* WorkerCachedAccess(void* argument) {
    const unsigned flags = *(const unsigned*)argument;
    const int first = flags & 1 ? 0 : ENOENT;
    const int write = flags & 2 ? 0 : first ? first : EACCES;
    const int second = flags & 4 ? 0 : ENOENT;
    for (unsigned i = 0; i < 24; ++i) {
        if (!CheckAccess(access(access_first, F_OK), first) ||
            !CheckAccess(access(access_first, W_OK), write) ||
            !CheckAccess(faccessat(AT_FDCWD, access_second, F_OK, 0), second))
            return (void*)1;
    }
    return NULL;
}

static int RunFileWorkers(unsigned count, void* (*routine)(void*), void* argument) {
    pthread_t threads[8];
    if (count > sizeof(threads) / sizeof(threads[0])) return 2;
    unsigned started = 0;
    for (; started < count; ++started)
        if (pthread_create(&threads[started], NULL, routine, argument)) break;
    int status = started == count ? 0 : 3;
    for (unsigned i = 0; i < started; ++i) {
        void* value = NULL;
        if (pthread_join(threads[i], &value) || value) status = 4;
    }
    return status;
}

static const char metadata_dir[] = "/tmp/wa-metadata";
static const char metadata_first[] = "/tmp/wa-metadata/first";
static const char metadata_second[] = "/tmp/wa-metadata/second";
static const char metadata_link[] = "/tmp/wa-metadata/link";
static const char metadata_child[] = "/tmp/wa-metadata/child";

struct MetadataWork {
    uint32_t step;
    uint64_t (*on_pool)(void);
};

static unsigned MetadataEntry(const struct dirent* entry) {
    if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) return 0;
    if (!strcmp(entry->d_name, "first") && entry->d_type == DT_REG) return 1;
    if (!strcmp(entry->d_name, "second") && entry->d_type == DT_REG) return 2;
    if (!strcmp(entry->d_name, "link") && entry->d_type == DT_LNK) return 4;
    if (!strcmp(entry->d_name, "child") && entry->d_type == DT_DIR) return 8;
    return 16;
}

static int CheckMetadata(uint32_t step, bool owner) {
    const unsigned expected = step < 2 ? 13 : step == 2 ? 6 : 14;
    const char* path = step < 2 ? metadata_first : metadata_second;
    const off_t size = step == 0 ? 3 : step == 1 || step == 2 ? 6 : step == 3 ? 2 : 7;
    struct stat info, link;
    if (lstat(path, &info) || info.st_size != size || (info.st_mode & 0777) != (step == 0 ? 0600 : 0640) ||
        (step == 1 && (info.st_mtim.tv_sec != 123 || info.st_mtim.tv_nsec != 456000000)) ||
        (step == 3 && info.st_mtim.tv_sec != 222)) return 7;
    DIR* dir = opendir(metadata_dir);
    if (!dir) return 1;
    if (owner) {
        const int fd = dirfd(dir);
        struct stat opened;
        if (fd < 0 || fstat(fd, &opened) || !S_ISDIR(opened.st_mode)) return 2;
    }
    DIR* independent = opendir(metadata_dir);
    if (!independent) return 3;
    unsigned names = 0, count = 0;
    ino_t inode = 0;
    errno = 0;
    while (true) {
        const struct dirent* entry = readdir(dir);
        const struct dirent* other = readdir(independent);
        if (!entry || !other) {
            if (entry || other || errno) return 4;
            break;
        }
        if (entry->d_ino != other->d_ino || strcmp(entry->d_name, other->d_name)) return 5;
        const unsigned bit = MetadataEntry(entry);
        if (bit == (step < 2 ? 1 : 2)) inode = entry->d_ino;
        names |= bit;
        ++count;
    }
    if (names != expected || count != 2u + __builtin_popcount(expected) || closedir(independent) || closedir(dir)) return 6;
    if (info.st_ino != inode || lstat(metadata_link, &link) || !S_ISLNK(link.st_mode) || link.st_ino == inode ||
        stat(path, &info) || fstatat(AT_FDCWD, path, &info, AT_SYMLINK_NOFOLLOW) || info.st_size != size) return 8;
    if (owner) {
        const int status = stat(metadata_link, &info);
        if (step < 2 ? status || info.st_ino != inode : status != -1 || errno != ENOENT) return 9;
    }
    struct dirent** entries;
    const int listed = scandir(metadata_dir, &entries, NULL, NULL);
    if (listed < 0 || (unsigned)listed != count) return 10;
    names = 0;
    for (int i = 0; i < listed; ++i) {
        names |= MetadataEntry(entries[i]);
        free(entries[i]);
    }
    free(entries);
    return names == expected ? 0 : 11;
}

static void* WorkerMetadata(void* argument) {
    const struct MetadataWork* work = argument;
    if (!work->on_pool()) return (void*)12;
    for (unsigned i = 0; i < 8; ++i) {
        const int status = CheckMetadata(work->step, false);
        if (status) return (void*)(uintptr_t)status;
    }
    return NULL;
}

static void* WorkerMetadataWrite(void* argument) {
    const int fd = *(const int*)argument;
    return pwrite(fd, "x", 1, 6) == 1 ? NULL : (void*)1;
}

int wa_memfs_metadata_mutate(uint32_t step) {
    switch (step) {
    case 0: {
        if (mkdir(metadata_dir, 0700) || mkdir(metadata_child, 0700) || symlink("first", metadata_link)) return 1;
        const int fd = open(metadata_first, O_CREAT | O_TRUNC | O_RDWR, 0600);
        return fd < 0 || write(fd, "abc", 3) != 3 || close(fd);
    }
    case 1: {
        const int fd = open(metadata_first, O_WRONLY | O_TRUNC);
        const struct timespec times[2] = {{123, 0}, {123, 456000000}};
        return fd < 0 || write(fd, "abcdef", 6) != 6 || fchmod(fd, 0640) ||
               futimens(fd, times) || close(fd);
    }
    case 2: {
        DIR* dir = opendir(metadata_dir);
        if (!dir || rename(metadata_first, metadata_second) || rmdir(metadata_child)) return 2;
        rewinddir(dir);
        unsigned names = 0;
        const struct dirent* entry;
        while ((entry = readdir(dir))) names |= MetadataEntry(entry);
        return names != 6 || closedir(dir);
    }
    case 4: {
        const int fd = open(metadata_second, O_RDWR);
        if (fd < 0) return 3;
        const int status = RunFileWorkers(1, WorkerMetadataWrite, (void*)&fd);
        return status || close(fd);
    }
    default: return 4;
    }
}

int wa_memfs_metadata_check(uint32_t step, uint32_t workers, uint64_t (*on_pool)(void)) {
    struct MetadataWork work = {step, on_pool};
    return workers ? RunFileWorkers(workers, WorkerMetadata, &work) : CheckMetadata(step, true);
}

enum { memfs_writers = 8, memfs_rounds = 32, memfs_bytes = memfs_writers * memfs_rounds * sizeof(uint64_t) };
static const char memfs_append[] = "/tmp/wa-pool-append";
static const char memfs_seq[] = "/tmp/wa-pool-sequential";
static const off64_t memfs_window = 1280 * 1024;
static struct {
    uint64_t (*on_pool)(void);
    int append[memfs_writers], reader[memfs_writers], sequential, alias, large;
    unsigned started;
} memfs;

static void* WorkerBufferedMemfs(void* unused) {
    (void)unused;
    const unsigned index = __atomic_fetch_add(&memfs.started, 1, __ATOMIC_RELAXED);
    const int append = memfs.append[index], reader = memfs.reader[index];
    const int sequential = index & 1 ? memfs.alias : memfs.sequential;
    if (!memfs.on_pool() || write(reader, "x", 1) != -1 || errno != EBADF ||
        write(-1, "x", 1) != -1 || errno != EBADF) return (void*)1;
    for (unsigned round = 0; round < memfs_rounds; ++round) {
        char large;
        if (pread64(memfs.large, &large, 1, memfs_window) != 1 || large != 'q') return (void*)5;
        if (!index && (lseek64(memfs.large, memfs_window, SEEK_SET) != memfs_window ||
                       read(memfs.large, &large, 1) != 1 || large != 'q')) return (void*)6;
        const uint64_t value = UINT64_C(0xfedcba9800000000) | index << 16 | round;
        if (write(append, &value, sizeof(value)) != sizeof(value) ||
            write(sequential, &value, sizeof(value)) != sizeof(value)) return (void*)2;
        const off64_t end = lseek64(append, 0, SEEK_CUR);
        struct stat64 info;
        if (end < sizeof(value) || end > memfs_bytes || fstat64(reader, &info) || info.st_size < end ||
            lseek64(reader, 0, SEEK_END) < end || lseek64(reader, end - sizeof(value), SEEK_SET) < 0)
            return (void*)3;
        uint64_t actual = 0;
        if (read(reader, &actual, sizeof(actual)) != sizeof(actual) || actual != value ||
            lseek64(reader, 0, SEEK_CUR) != end || lseek64(reader, -1, SEEK_CUR) != end - 1 ||
            !memfs.on_pool()) return (void*)4;
    }
    return NULL;
}

int wa_native_workers_buffered_io(uint64_t (*on_pool)(void)) {
    memfs.on_pool = on_pool;
    memfs.started = 0;
    for (unsigned i = 0; i < memfs_writers; ++i) {
        memfs.append[i] = open(memfs_append, O_CREAT | O_WRONLY | O_APPEND | (i == 0 ? O_TRUNC : 0), 0600);
        memfs.reader[i] = open(memfs_append, O_RDONLY);
        if (memfs.append[i] < 0 || memfs.reader[i] < 0) return 1;
    }
    memfs.sequential = open(memfs_seq, O_CREAT | O_TRUNC | O_RDWR, 0600);
    memfs.alias = dup(memfs.sequential);
    if (memfs.sequential < 0 || memfs.alias < 0) return 2;
    memfs.large = open("/tmp/wa-pool-large", O_CREAT | O_TRUNC | O_RDWR, 0600);
    char large;
    if (memfs.large < 0 || ftruncate(memfs.large, 3 * 1024 * 1024) ||
        pwrite64(memfs.large, "q", 1, memfs_window) != 1 ||
        pread64(memfs.large, &large, 1, memfs_window) != 1 || large != 'q' ||
        pwrite64(memfs.large, "x", 1, 3 * 1024 * 1024) != 1) return 3;
    return RunFileWorkers(memfs_writers, WorkerBufferedMemfs, NULL);
}

static int CheckMemfsRecords(int fd) {
    unsigned next[memfs_writers] = {0};
    uint64_t records[memfs_bytes / sizeof(uint64_t)];
    if (pread64(fd, records, sizeof(records), 0) != sizeof(records)) return 1;
    for (unsigned i = 0; i < sizeof(records) / sizeof(records[0]); ++i) {
        const unsigned writer = (records[i] >> 16) & 0xff;
        if (writer >= memfs_writers || records[i] != (UINT64_C(0xfedcba9800000000) | writer << 16 | next[writer]++))
            return 2;
    }
    for (unsigned i = 0; i < memfs_writers; ++i) if (next[i] != memfs_rounds) return 3;
    return 0;
}

static void* WorkerMemfsObservers(void* unused) {
    (void)unused;
    const int append = memfs.append[0], reader = memfs.reader[0];
    if (!memfs.on_pool() || lseek64(reader, 0, SEEK_END) != 16 ||
        write(append, "log", 3) != 3 || lseek64(append, 0, SEEK_CUR) != 19) return (void*)1;
    uint8_t data[4];
    struct stat64 info;
    if (fstat64(reader, &info) || info.st_size != 19 || pread64(reader, data, sizeof(data), 15) != sizeof(data) ||
        data[0] || memcmp(data + 1, "log", 3) || fsync(append) || fdatasync(append) || close(append) ||
        write(append, "x", 1) != -1 || errno != EBADF) return (void*)2;
    char large;
    if (pread64(memfs.large, &large, 1, memfs_window) != 1 || large != 'r') return (void*)3;
    return NULL;
}

static void* WorkerMemfsCapacity(void* unused) {
    (void)unused;
    const int fd = memfs.alias;
    const off64_t full = 128 * 1024;
    if (!memfs.on_pool() || lseek64(fd, full, SEEK_SET) != full || write(fd, "x", 1) != -1 || errno != ENOSPC ||
        lseek64(fd, 0, SEEK_CUR) != full || lseek64(fd, 80 * 1024, SEEK_SET) != 80 * 1024 || write(fd, "g", 1) != 1)
        return (void*)1;
    if (lseek64(fd, 0, SEEK_CUR) != 80 * 1024 + 1 || lseek64(fd, 0, SEEK_END) != 80 * 1024 + 1) return (void*)2;
    return NULL;
}

int wa_native_workers_memfs_barriers(void) {
    struct stat64 info;
    const int reader = memfs.reader[0];
    const char moved[] = "/tmp/wa-pool-append-moved";
    if (stat64(memfs_append, &info) || info.st_size != memfs_bytes ||
        lseek64(memfs.alias, 0, SEEK_CUR) != memfs_bytes || CheckMemfsRecords(reader) ||
        CheckMemfsRecords(memfs.sequential)) return 1;
    const off64_t before = lseek64(memfs.append[0], 0, SEEK_CUR);
    if (ftruncate(memfs.append[0], 5) || truncate(memfs_append, 16) ||
        lseek64(memfs.append[0], 0, SEEK_CUR) != before || rename(memfs_append, moved) ||
        fstat64(reader, &info) || info.st_size != 16 || unlink(moved) || stat64(moved, &info) != -1 || errno != ENOENT)
        return 2;
    if (pwrite64(memfs.large, "r", 1, memfs_window) != 1) return 3;
    if (RunFileWorkers(1, WorkerMemfsObservers, NULL)) return 3;
    void* map = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, reader, 0);
    if (map == MAP_FAILED || memcmp((char*)map + 16, "log", 3) || munmap(map, 4096)) return 4;
    if (RunFileWorkers(1, WorkerMemfsCapacity, NULL)) return 5;
    for (unsigned i = 0; i < memfs_writers; ++i) {
        if (close(memfs.reader[i]) || (i && close(memfs.append[i]))) return 6;
    }
    return close(memfs.alias) || close(memfs.sequential) || close(memfs.large) ? 7 : 0;
}

int wa_native_workers_cached_access(unsigned flags, unsigned count) {
    return RunFileWorkers(count, WorkerCachedAccess, &flags);
}

int wa_native_workers_mutate_access(unsigned operation) {
    switch (operation) {
    case 1: return mkdir(access_first, 0700);
    case 2: return rmdir(access_first);
    case 3: {
        const int fd = open(access_first, O_WRONLY | O_CREAT | O_EXCL, 0600);
        return fd < 0 ? -1 : close(fd);
    }
    case 4: {
        const int fd = open(access_first, O_WRONLY | O_TRUNC);
        return fd < 0 ? -1 : close(fd);
    }
    case 5: return chmod(access_first, 0400);
    case 6: return rename(access_first, access_second);
    case 7: return symlink(access_second, access_first);
    case 8: return unlink(access_second);
    case 9: return unlink(access_first);
    default: return -1;
    }
}

static void* WorkerConsoleWrite(void* argument) {
    (void)argument;
    const char line[] = "Native worker stderr\n";
    char prefix[] = "Native worker ", suffix[] = "stdout\n";
    const struct iovec fragments[] = {{prefix, sizeof(prefix) - 1}, {suffix, sizeof(suffix) - 1}};
    if (write(STDERR_FILENO, line, sizeof(line) - 1) != sizeof(line) - 1 ||
        writev(STDOUT_FILENO, fragments, 2) != sizeof(prefix) + sizeof(suffix) - 2) return (void*)1;
    return NULL;
}

int wa_native_workers_console_write(void) {
    return RunFileWorkers(8, WorkerConsoleWrite, NULL);
}

uint64_t wa_native_workers_bursts(uint64_t (*on_pool)(void)) {
    unsigned counts[4] = {0, 0, 0, 0};
    for (unsigned round = 0; round < 48; ++round) {
        pthread_t threads[2];
        const unsigned count = 1 + round % 2;
        for (unsigned i = 0; i < count; ++i)
            if (pthread_create(&threads[i], NULL, wa_native_worker_run, on_pool)) return 0;
        for (unsigned i = 0; i < count; ++i) {
            void* worker = NULL;
            if (pthread_join(threads[i], &worker) || (uintptr_t)worker - 1 >= 4) return 0;
            ++counts[(uintptr_t)worker - 1];
        }
        const struct timespec pause = {.tv_nsec = 1000000};
        nanosleep(&pause, NULL);
    }
    return counts[0] | (counts[1] << 8) | (counts[2] << 16) | ((uint64_t)counts[3] << 24);
}
#endif

int32_t wa_neon_dot(const int32_t* a, const int32_t* b) {
    const int32x4_t products = vmulq_s32(vld1q_s32(a), vld1q_s32(b));
#if defined(__aarch64__)
    return vaddvq_s32(products);
#else
    const int32x2_t pairs = vadd_s32(vget_low_s32(products), vget_high_s32(products));
    return vget_lane_s32(vpadd_s32(pairs, pairs), 0);
#endif
}

uint32_t wa_math_bits(uint32_t bits) {
    union {
        uint32_t bits;
        float value;
    } scalar = {.bits = bits};
    scalar.value = sinf(scalar.value) + cosf(scalar.value) + sqrtf(4.0f);
    return scalar.bits;
}

uint32_t wa_libc_roundtrip(const char* text, uint32_t length) {
    char* buffer = malloc(length + 2);
    if (!buffer)
        return 0;
    memset(buffer, 'x', length + 2);
    memcpy(buffer, text, length + 1);
    memmove(buffer + 1, buffer, length + 1);
    const uint32_t result = strcmp(text, buffer + 1) == 0 ? (uint32_t)strlen(buffer) : 0;
    free(buffer);
    return result;
}

uint32_t wa_hot_libc(char* buffer, const char* text, uint32_t length, uint32_t rounds) {
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    uint32_t total = 0;
    while (rounds--) {
        if (pthread_mutex_lock(&lock)) return 0;
        // Touch both spans so a warmed unit can hand resident bytes to libc.
        *(volatile char*)buffer = *(const volatile char*)text;
        memcpy(buffer, text, length);
        memmove(buffer + 1, buffer, length);
        if (memcmp(buffer + 1, text, length)) return 0;
        total += strlen(buffer + 1);
        if (pthread_mutex_unlock(&lock)) return 0;
    }
    return total;
}

uint32_t wa_hot_space(uint32_t rounds) {
    uint32_t total = 0;
    while (rounds--)
        total += guest_isspace((rounds & 1) ? ' ' : 'x') != 0;
    return total;
}

void wa_ctype_results(int (*ctype)(int), int* results, uint32_t count) {
    for (uint32_t i = 0; i < count; ++i)
        results[i] = ctype((int)i - 2);
}

uint32_t wa_hot_poll(int (*poll_once)(int, int*, int*, void**), uint32_t rounds) {
    uint32_t timeouts = 0;
    while (rounds--) {
        int fd = -1, events = -1;
        void* data = (void*)1;
        const int result = poll_once(0, &fd, &events, &data);
        if (fd || events || data) return UINT32_MAX;
        timeouts += result == -3; // ALOOPER_POLL_TIMEOUT
    }
    return timeouts;
}

uint32_t wa_hot_heap(uint32_t rounds) {
    uint32_t total = 0;
    for (uint32_t i = 0; i < rounds; ++i) {
        char* bytes = malloc(31);
        if (!bytes) return UINT32_MAX;
        *(volatile char*)bytes = 7;
        char* grown = realloc(bytes, 32);
        if (!grown || malloc_usable_size(grown) < 32) return UINT32_MAX;
        total += (uint8_t)*grown;
        free(grown);
        bytes = calloc(8, 4);
        if (!bytes) return UINT32_MAX;
        total += (uint8_t)*bytes;
        free(bytes);
    }
    return total;
}

uint32_t wa_hot_memory(char* dst, const char* text, uint32_t size, uint32_t rounds) {
    uint32_t total = 0;
    while (rounds--) {
        memset(dst, 0xff, size + 4);
        memcpy(dst, text, size);
        memmove(dst + 3, dst, size);
        if (strcmp(dst + 3, text) || strncmp(dst + 3, text, size) ||
            memcmp(dst + 3, text, size) || strnlen(dst + 3, size - 1) != size - 1 ||
            strchr(dst + 3, '\0') != dst + 3 + size - 1 ||
            memchr(dst + 3, text[0], size) != dst + 3)
            return UINT32_MAX;
        total += strlen(dst + 3);
        strcpy(dst, text);
        strncpy(dst + 1, text, size + 2);
        memmove(dst, dst + 1, size + 2);
        if (dst[size + 1]) return UINT32_MAX;
    }
    return total;
}

typedef uint32_t (*SameObject)(uintptr_t env, uintptr_t left, uintptr_t right);

uint32_t wa_hot_same_object(SameObject same, uint32_t rounds) {
    uint32_t total = 0;
    while (rounds--)
        total += same(5, 1, (rounds & 1) ? 2 : 0);
    return total;
}

void* wa_move_bytes(void* dst, const void* src, size_t size) {
    return memmove(dst, src, size);
}

static int Compare(const void* left, const void* right) {
    const int32_t a = *(const int32_t*)left;
    const int32_t b = *(const int32_t*)right;
    return (a > b) - (a < b);
}

uint32_t wa_sort(int32_t* values, uint32_t count) {
    volatile uint32_t marker = 0x2468;
    qsort(values, count, sizeof(*values), Compare);
    return marker;
}

uint32_t wa_call_virtual(uint32_t a, uint32_t b) {
    return wa_fixture_route(a, b) + 3;
}

uint32_t wa_wasm_unit(uint32_t* word, uint32_t addend) {
    const uint32_t result = *word + addend;
    *word = result;
    return result;
}

static void* RunWorker(void* argument) {
    for (uint32_t remaining = (uintptr_t)argument; remaining; --remaining)
        __asm__ volatile("" ::: "memory");
    return argument;
}

int wa_run_sliced_worker(uint32_t iterations) {
    pthread_t worker;
    void* const argument = (void*)(uintptr_t)iterations;
    void* result = NULL;
    if (pthread_create(&worker, NULL, RunWorker, argument))
        return 0;
    return pthread_join(worker, &result) == 0 && result == argument;
}

static uint32_t futex_source = 42, futex_destination;

static void* WaitForFutex(void* mask) {
    const long status = syscall(SYS_futex, &futex_source, FUTEX_WAIT_BITSET | FUTEX_PRIVATE_FLAG,
                                42, NULL, NULL, (uintptr_t)mask);
    return status == 0 ? mask : NULL;
}

int wa_sync_futex(void) {
    const struct timespec expired = {0, 0};
    if (syscall(SYS_futex, &futex_source, FUTEX_WAIT, 41, NULL) != -1 || errno != EAGAIN)
        return 1;
    if (syscall(SYS_futex, &futex_source, FUTEX_WAIT, 42, &expired) != -1 || errno != ETIMEDOUT)
        return 2;
    if (syscall(SYS_futex, &futex_source, FUTEX_WAIT_BITSET, 42, NULL, NULL, 0) != -1 || errno != EINVAL)
        return 3;

    pthread_t one, two, four;
    if (pthread_create(&one, NULL, WaitForFutex, (void*)1) ||
        pthread_create(&two, NULL, WaitForFutex, (void*)2) ||
        pthread_create(&four, NULL, WaitForFutex, (void*)4))
        return 4;

    if (syscall(SYS_futex, &futex_source, FUTEX_WAKE_BITSET, 3, NULL, NULL, 2) != 1 ||
        syscall(SYS_futex, &futex_source, FUTEX_CMP_REQUEUE, 1, 1, &futex_destination, 41) != -1 ||
        errno != EAGAIN)
        return 5;
    if (syscall(SYS_futex, &futex_source, FUTEX_CMP_REQUEUE, 0, 1, &futex_destination, 42) != 1 ||
        syscall(SYS_futex, &futex_source, FUTEX_REQUEUE, 0, 1, &futex_destination) != 1 ||
        syscall(SYS_futex, &futex_source, FUTEX_WAKE, 3) != 0)
        return 6;
    if (syscall(SYS_futex, &futex_destination, FUTEX_WAKE_BITSET, 2, NULL, NULL, 1) != 1 ||
        syscall(SYS_futex, &futex_destination, FUTEX_WAKE, 2) != 1)
        return 7;

    void* result;
    if (pthread_join(one, &result) || result != (void*)1 ||
        pthread_join(two, &result) || result != (void*)2 ||
        pthread_join(four, &result) || result != (void*)4)
        return 8;
    return 0;
}

int wa_sync_timed_condition(void) {
    const struct timespec expired = {0, 0};
    pthread_condattr_t mono;
    pthread_cond_t condition;
    pthread_cond_t realtime = PTHREAD_COND_INITIALIZER;
    pthread_mutex_t mutex = PTHREAD_ERRORCHECK_MUTEX_INITIALIZER_NP;
    return pthread_condattr_init(&mono) || pthread_condattr_setclock(&mono, CLOCK_MONOTONIC) ||
           pthread_cond_init(&condition, &mono) || pthread_condattr_destroy(&mono) ||
           pthread_mutex_lock(&mutex) ||
           pthread_cond_timedwait(&condition, &mutex, &expired) != ETIMEDOUT ||
           pthread_cond_timedwait(&realtime, &mutex, &expired) != ETIMEDOUT ||
           pthread_mutex_unlock(&mutex) || pthread_mutex_destroy(&mutex) ||
           pthread_cond_destroy(&condition) || pthread_cond_destroy(&realtime);
}
