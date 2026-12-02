#include <arm_neon.h>
#include <errno.h>
#include <linux/futex.h>
#include <malloc.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/mman.h>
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

struct ResidencyFixture {
    uint64_t (*foreground)(uint64_t);
    int (*on_pool)(void);
};

static void* ResidencyThread(void* arg) {
    const struct ResidencyFixture* fixture = arg;
    if (!fixture->on_pool()) return (void*)1;
    for (unsigned phase = 0; phase < 2; ++phase) {
        for (uint64_t call = 0; call < 6; ++call) {
            if (fixture->foreground(call) != (call ^ 0x4827) || fixture->on_pool() != (call < 2))
                return (void*)2;
        }
        const struct timespec brief_wait = {.tv_nsec = 1000000};
        if (nanosleep(&brief_wait, NULL) || fixture->on_pool()) return (void*)3;
        if (phase == 0) {
            if (!wa_native_worker_compute(0x913, 1 << 22) || !fixture->on_pool()) return (void*)4;
        }
    }
    const struct timespec idle = {.tv_sec = 2};
    if (nanosleep(&idle, NULL) || fixture->on_pool()) return (void*)5;
    const struct timespec quiet = {.tv_sec = 2, .tv_nsec = 100000000};
    if (nanosleep(&quiet, NULL) || !fixture->on_pool()) return (void*)6;
    return NULL;
}

int wa_native_workers_residency(uint64_t (*foreground)(uint64_t), int (*on_pool)(void)) {
    struct ResidencyFixture fixture = {foreground, on_pool};
    pthread_t thread;
    void* result = NULL;
    if (pthread_create(&thread, NULL, ResidencyThread, &fixture) || pthread_join(thread, &result)) return 7;
    return (int)(uintptr_t)result;
}

uint64_t wa_native_worker_start(void* (*entry)(void*), void* argument) {
    pthread_t thread;
    return pthread_create(&thread, NULL, entry, argument) ? 0 : (uint64_t)thread;
}

void* wa_native_worker_run(void* argument) {
    uint64_t (*call)(void) = argument;
    return (void*)(uintptr_t)call();
}

void* wa_native_worker_sleep(void* argument) {
    const unsigned ms = (uintptr_t)argument;
    const struct timespec delay = {.tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L};
    return (void*)(uintptr_t)(nanosleep(&delay, NULL) ? errno : 0);
}

static void* WorkerAccess(void* argument) {
    int (*on_pool)(void) = argument;
    if (!on_pool() || access("/system/etc/wa-immutable", R_OK) || !on_pool()) return (void*)1;
    if (access("/system/etc/wa-immutable", W_OK) != -1 || errno != EACCES || !on_pool()) return (void*)2;
    if (access("/arm64.so", R_OK)) return (void*)3;
    return NULL;
}

int wa_native_workers_access(int (*on_pool)(void)) {
    pthread_t thread;
    void* result = NULL;
    if (pthread_create(&thread, NULL, WorkerAccess, on_pool) || pthread_join(thread, &result)) return 4;
    return (int)(uintptr_t)result;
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
