#include "wasmandroid/softmmu_linker.h"
#include "bionic_internal.h"
#include "boot_profile.h"
#include "elf_image.h"
#include "mounted_host_file.h"
#include "resumable_host_call.h"
#include "runtime/arch/arm64/numeric.h"
#include "softmmu_internal.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <iostream>
#include <iterator>
#include <memory>
#include <optional>
#include <sys/stat.h>
#include <string>
#include <string_view>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>
#ifdef __EMSCRIPTEN__
#include "runtime/exit.h"
#include "wasm_jit.h"
#ifdef WA_TEST_NATIVE_WORKERS
#include "bionic_crypto.h"
#include "native_workers.h"
#include <emscripten/proxying.h>
#include <emscripten/threading.h>
#include <pthread.h>
extern "C" void wa_dbt_configure_native_workers(unsigned count);
#endif
#include <emscripten.h>
#endif

namespace {

using Mmu = std::unique_ptr<wa_softmmu_t, decltype(&wa_softmmu_destroy)>;
using Dbt = std::unique_ptr<wa_dbt_t, decltype(&wa_dbt_destroy)>;

void Check(bool success, const char* expression, int line) {
    if (!success) {
        std::cerr << "Line " << line << " failed: " << expression << '\n';
        std::exit(1);
    }
}

void CheckStatus(int32_t actual, int32_t expected, const char* expression, int line) {
    if (actual != expected) {
        std::cerr << "Line " << line << " failed: " << expression << " returned " << actual
                  << ", expected " << expected << '\n';
        std::exit(1);
    }
}

#define CHECK(expr) Check((expr), #expr, __LINE__)
#define STATUS(expr, expected) CheckStatus((expr), (expected), #expr, __LINE__)
#define OK(expr) STATUS(expr, WA_OK)

struct ReadEvent {
    uint64_t offset;
    size_t length;
};

struct BackingFile {
    std::vector<uint8_t> bytes;
    std::vector<ReadEvent> reads;
    uint32_t file_id;
    bool short_read = false;

    static int64_t Read(void* user, uint32_t file_id, void* dst, size_t length, uint64_t offset) {
        auto& backing = *static_cast<BackingFile*>(user);
        CHECK(backing.file_id == file_id);
        CHECK(length > 0 && length <= WA_PAGE_SIZE);
        CHECK(offset <= backing.bytes.size() && length <= backing.bytes.size() - offset);
        backing.reads.push_back({offset, length});
        const auto accepted = backing.short_read ? length - 1 : length;
        std::memcpy(dst, backing.bytes.data() + offset, accepted);
        return static_cast<int64_t>(accepted);
    }
};

wa_softmmu_stats_t MemoryStats(const wa_softmmu_t* mmu) {
    wa_softmmu_stats_t stats{};
    wa_softmmu_get_stats(mmu, &stats);
    return stats;
}

wa_dbt_stats_t DbtStats(const wa_dbt_t* dbt) {
    wa_dbt_stats_t stats{};
    wa_dbt_get_stats(dbt, &stats);
    return stats;
}

template <typename T> T Read(wa_softmmu_t* mmu, uint64_t address) {
    T result{};
    OK(wa_softmmu_read(mmu, address, &result, sizeof(result)));
    return result;
}

template <typename T> void Write(wa_softmmu_t* mmu, uint64_t address, const T& value) {
    OK(wa_softmmu_write(mmu, address, &value, sizeof(value)));
}

void TestSoftMMU() {
    constexpr auto page = WA_PAGE_SIZE;
    constexpr uint64_t mapping = 0x200000;
    constexpr uint64_t readonly = mapping + 4 * page;
    constexpr uint64_t guard = mapping + 5 * page;
    constexpr uint64_t high_page = 0xfffff000;
    constexpr size_t valid = page + 7;
    BackingFile file{.bytes = std::vector<uint8_t>(valid, 0xab), .reads = {}, .file_id = 27};
    Mmu source(wa_softmmu_create(BackingFile::Read, &file), wa_softmmu_destroy);
    Mmu clone(wa_softmmu_create(nullptr, nullptr), wa_softmmu_destroy);
    CHECK(source && clone);
    OK(wa_softmmu_map_file_lazy(source.get(), mapping, page * 3, WA_PROT_READ | WA_PROT_WRITE,
                                file.file_id, 0, valid, 1));
    OK(wa_softmmu_map_file_lazy(source.get(), readonly, page, WA_PROT_READ, file.file_id, 0, page,
                                0));
    OK(wa_softmmu_map_guard(source.get(), guard, page));
    OK(wa_softmmu_map_anon(source.get(), high_page, page, WA_PROT_READ | WA_PROT_WRITE));
    STATUS(wa_softmmu_map_anon(source.get(), mapping - page, page * 2, WA_PROT_READ), WA_ERR_EXIST);
    uint8_t byte = 0;
    STATUS(wa_softmmu_read(source.get(), mapping - 1, &byte, 1), WA_ERR_FAULT);
    OK(wa_softmmu_clone_shared_mappings(clone.get(), source.get()));
    CHECK(file.reads.empty());

    STATUS(wa_softmmu_write(source.get(), readonly, &byte, 1), WA_ERR_FAULT);
    CHECK(file.reads.empty());
    Write(clone.get(), mapping, uint8_t{0x45});
    CHECK(file.reads.size() == 1 && file.reads[0].offset == 0 && file.reads[0].length == page);
    CHECK(Read<uint8_t>(source.get(), mapping) == 0xab);
    CHECK(Read<uint8_t>(clone.get(), mapping) == 0x45);
    CHECK(file.reads.size() == 1);
    CHECK(MemoryStats(source.get()).demand_file_faults == 0);
    const auto cloned = MemoryStats(clone.get());
    CHECK(cloned.demand_file_faults == 1 && cloned.cow_faults == 1 &&
          cloned.private_pages_allocated == 1);

    const uint16_t word = 0;
    file.short_read = true;
    STATUS(wa_softmmu_write(source.get(), mapping + page - 1, &word, sizeof(word)), WA_ERR_FAULT);
    CHECK(Read<uint8_t>(source.get(), mapping + page - 1) == 0xab);
    CHECK(MemoryStats(source.get()).cow_faults == 0);
    CHECK(file.reads.size() == 2 && file.reads.back().length == 7);
    file.short_read = false;

    const auto tail = Read<std::array<uint8_t, 10>>(source.get(), mapping + page + 4);
    CHECK((tail == std::array<uint8_t, 10>{0xab, 0xab, 0xab}));
    CHECK(file.reads.size() == 3 && file.reads.back().offset == page &&
          file.reads.back().length == 7);
    CHECK(Read<uint32_t>(source.get(), mapping + 2 * page) == 0);
    CHECK(file.reads.size() == 3);

    file.short_read = true;
    STATUS(wa_softmmu_read(source.get(), readonly, &byte, 1), WA_ERR_FAULT);
    file.short_read = false;
    CHECK(Read<uint8_t>(clone.get(), readonly) == 0xab);
    CHECK(Read<uint8_t>(source.get(), readonly) == 0xab);
    CHECK(file.reads.size() == 5);
    STATUS(wa_softmmu_read(source.get(), guard, &byte, 1), WA_ERR_FAULT);
    STATUS(wa_softmmu_write(source.get(), guard, &byte, 1), WA_ERR_FAULT);
    CHECK(MemoryStats(source.get()).guard_faults == 2);

    Write(source.get(), high_page + page - 1, uint8_t{0x99});
    CHECK(Read<uint8_t>(source.get(), high_page + page - 1) == 0x99);
    STATUS(wa_softmmu_write(source.get(), high_page + page - 1, &word, sizeof(word)), WA_ERR_FAULT);
    CHECK(Read<uint8_t>(source.get(), high_page + page - 1) == 0x99);
    STATUS(wa_softmmu_read(clone.get(), high_page, &byte, 1), WA_ERR_FAULT);
}

uint64_t Find(const wa_dbt_t* dbt, const char* name) {
    uint64_t address = 0;
    OK(wa_dbt_find_symbol(dbt, name, &address));
    return address;
}

uint64_t Call(wa_dbt_t* dbt, uint64_t address, std::initializer_list<uint64_t> args = {}) {
    uint64_t result = 0;
    const auto status =
        wa_dbt_call(dbt, address, args.begin(), static_cast<uint32_t>(args.size()), &result);
    if (status != WA_OK)
        std::cerr << "Guest call at 0x" << std::hex << address << std::dec << '\n';
    OK(status);
    return result;
}

void TestGraphicsImports() {
    Mmu mmu(wa_softmmu_create(nullptr, nullptr), wa_softmmu_destroy);
    Dbt dbt(wa_dbt_create(WA_ARCH_ARM64, mmu.get()), wa_dbt_destroy);
    CHECK(mmu && dbt);
    const auto uniform = wa::dbt::FindVirtualSymbol(*dbt, "libGLESv3.so", "glGetUniformuiv");
    const auto attribute = wa::dbt::FindVirtualSymbol(*dbt, "libGLESv2.so", "glVertexAttrib1fv");
    const auto error = wa::dbt::FindVirtualSymbol(*dbt, "libGLESv3.so", "glGetError");
    CHECK(uniform && attribute && error);
    constexpr uint64_t output = 0x00200000;
    OK(wa_softmmu_map_anon(mmu.get(), output, WA_PAGE_SIZE, WA_PROT_READ | WA_PROT_WRITE));
    Write(mmu.get(), output, uint32_t{0xfeed1234});
    Call(dbt.get(), uniform, {1, 0, output});
    CHECK(Call(dbt.get(), error) == 0x0502);
    CHECK(Read<uint32_t>(mmu.get(), output) == 0xfeed1234);
    Call(dbt.get(), attribute, {0, output});
    CHECK(Call(dbt.get(), error) == 0x0502);
    CHECK(Call(dbt.get(), error) == 0);
}

void TestSharedMappingWriteback() {
    Mmu mmu(wa_softmmu_create(nullptr, nullptr), wa_softmmu_destroy);
    Dbt dbt(wa_dbt_create(WA_ARCH_ARM64, mmu.get()), wa_dbt_destroy);
    CHECK(mmu && dbt);
    char path[] = "/tmp/wa-shared-mapping-XXXXXX";
    const auto fd = mkstemp(path);
    CHECK(fd >= 0 && ftruncate(fd, 4) == 0);
    const auto guest_fd = wa::dbt::AdoptFd(*dbt, fd, false);
    CHECK(guest_fd >= 0);
    const auto mmap_stub = wa::dbt::FindVirtualSymbol(*dbt, "", "mmap");
    const auto munmap_stub = wa::dbt::FindVirtualSymbol(*dbt, "", "munmap");
    CHECK(mmap_stub && munmap_stub);
    const auto mapping = Call(dbt.get(), mmap_stub, {0, WA_PAGE_SIZE, 3, 1, uint64_t(guest_fd), 0});
    CHECK(mapping && mapping != UINT64_MAX);

    constexpr uint64_t code = 0x00200000;
    constexpr std::array store{0x39000001u, 0xd65f03c0u}; // strb w1, [x0]; ret
    OK(wa_softmmu_map_anon(mmu.get(), code, WA_PAGE_SIZE, WA_PROT_READ | WA_PROT_WRITE | WA_PROT_EXEC));
    Write(mmu.get(), code, store);
    Call(dbt.get(), code, {mapping, 'A'});
    CHECK(pwrite(fd, "B", 1, 1) == 1);

    const auto contents = [&] {
        std::array<char, 4> bytes{};
        CHECK(pread(fd, bytes.data(), bytes.size(), 0) == bytes.size());
        return bytes;
    };
    dbt->bionic->FlushSharedMappings(true);
    CHECK((contents() == std::array<char, 4>{0, 'B'}));
    const auto preference = std::string(path) + ".blk";
    CHECK(std::rename(path, preference.c_str()) == 0);
    const bool preferences_only =
#ifdef __EMSCRIPTEN__
        EM_ASM_INT({ return !!Module['waAppDataIsPreference']; });
#else
        false;
#endif
    dbt->bionic->FlushSharedMappings(preferences_only);
    CHECK((contents() == std::array<char, 4>{'A', 'B'}));
    CHECK(pwrite(fd, "C", 1, 0) == 1);
    dbt->bionic->FlushSharedMappings(preferences_only);
    CHECK((contents() == std::array<char, 4>{'C', 'B'}));
    CHECK(Call(dbt.get(), munmap_stub, {mapping, WA_PAGE_SIZE}) == 0);
    CHECK(close(fd) == 0 && unlink(preference.c_str()) == 0);
}

void TestGuestHeap(wa_guest_arch_t arch) {
    Mmu mmu(wa_softmmu_create(nullptr, nullptr), wa_softmmu_destroy);
    Dbt dbt(wa_dbt_create(arch, mmu.get()), wa_dbt_destroy);
    CHECK(mmu && dbt);
    const auto symbol = [&](const char* name) {
        const auto stub = wa::dbt::FindVirtualSymbol(*dbt, "", name);
        if (!stub) std::cerr << "Missing host symbol " << name << '\n';
        CHECK(stub);
        return stub;
    };
    const auto call = [&](const char* name, std::initializer_list<uint64_t> args) {
        return Call(dbt.get(), symbol(name), args);
    };
    const auto malloc_stub = symbol("malloc");
    const auto free_stub = symbol("free");
    const auto malloc = [&](uint64_t size) {
        const auto address = Call(dbt.get(), malloc_stub, {size});
        CHECK(address && !(address & 15));
        return address;
    };
    const auto free = [&](uint64_t address) { Call(dbt.get(), free_stub, {address}); };

    // Reserve adjacent page allocations, then put a fixed mmap in the middle
    // of the released interval. Both sides must remain available.
    const auto page = uint64_t{WA_PAGE_SIZE};
    const auto first = malloc(3 * page);
    const auto second = malloc(3 * page);
    const auto barrier = malloc(3 * page);
    CHECK(second == first + 3 * page && barrier == second + 3 * page);
    free(first);
    free(second);
    const auto mapping = call("mmap", {first + page, page, 3, 0x100022, UINT32_MAX, 0});
    CHECK(mapping == first + page);
    const auto after = malloc(4 * page);
    CHECK(after == mapping + page);
    free(after);
    CHECK(call("munmap", {mapping, page}) == 0);
    const auto joined = malloc(6 * page);
    CHECK(joined == first);
    free(joined);
    free(barrier);

    const auto split = call("mmap", {0, 4 * page, 3, 0x22, UINT32_MAX, 0});
    CHECK(split && split != UINT64_MAX);
    Write(mmu.get(), split, uint8_t{1});
    Write(mmu.get(), split + 2 * page, uint8_t{2});
    Write(mmu.get(), split + 3 * page, uint8_t{3});
    CHECK(call("munmap", {split + page, page}) == 0);
    CHECK(Read<uint8_t>(mmu.get(), split) == 1);
    CHECK(Read<uint8_t>(mmu.get(), split + 2 * page) == 2);
    CHECK(Read<uint8_t>(mmu.get(), split + 3 * page) == 3);
    CHECK(call("munmap", {split, 4 * page}) == 0);
    CHECK(!dbt->heap.ContainsPageAllocation(split));
    uint8_t unmapped = 0;
    for (uint64_t offset = 0; offset < 4 * page; offset += page)
        CHECK(wa_softmmu_read(mmu.get(), split + offset, &unmapped, sizeof(unmapped)) == WA_ERR_FAULT);

    free(0);
    const auto marker = uint64_t{0x12345678abcdef00};
    const auto small = call("realloc", {0, 33});
    CHECK((small & 15) == 0 && call("malloc_usable_size", {small}) == 48);
    Write(mmu.get(), small, marker);
    CHECK(call("realloc", {small, 47}) == small);
    CHECK(Read<uint64_t>(mmu.get(), small) == marker);
    const auto medium = call("realloc", {small, 100});
    CHECK(medium != small && Read<uint64_t>(mmu.get(), medium) == marker);
    const auto large = call("realloc", {medium, WA_PAGE_SIZE + 1});
    CHECK(large && (large & (page - 1)) == 0 && Read<uint64_t>(mmu.get(), large) == marker);
    CHECK(call("realloc", {large, UINT64_MAX}) == 0);
    CHECK(Read<uint64_t>(mmu.get(), large) == marker);
    const auto back = call("realloc", {large, 35});
    CHECK(back && Read<uint64_t>(mmu.get(), back) == marker);
    CHECK(call("realloc", {back, 0}) == 0);
    uint64_t result;
    STATUS(wa_dbt_call(dbt.get(), free_stub, &back, 1, &result), WA_ERR_FAULT);
    CHECK(call("malloc_usable_size", {back}) == 0);
    CHECK(call("malloc_usable_size", {0}) == 0);
    const auto zero = call("calloc", {7, 5});
    CHECK(zero == back);
    CHECK((Read<std::array<uint8_t, 35>>(mmu.get(), zero) == std::array<uint8_t, 35>{}));
    free(zero);
    CHECK(call("calloc", {UINT64_MAX, 2}) == 0);
    free(malloc(0));

    const auto output = malloc(16);
    CHECK(call("posix_memalign", {output, 16, 87}) == 0);
    const auto aligned = arch == WA_ARCH_ARM32 ? Read<uint32_t>(mmu.get(), output) :
                                                Read<uint64_t>(mmu.get(), output);
    CHECK(aligned && !(aligned & 15) && call("malloc_usable_size", {aligned}) == 96);
    free(aligned);
    CHECK(call("posix_memalign", {output, 12, 87}) == 22);
    free(output);
    const auto aligned_page = call("memalign", {256, 87});
    CHECK(aligned_page && !(aligned_page & 255) && call("malloc_usable_size", {aligned_page}) == 87);
    free(aligned_page);
    const auto cpp = call(arch == WA_ARCH_ARM32 ? "_Znwj" : "_Znwm", {31});
    CHECK(cpp && call("malloc_usable_size", {cpp}) == 32);
    call("_ZdlPv", {cpp});

    struct Block {
        uint64_t address = 0;
        uint32_t value = 0;
    };
    std::array<Block, 2048> blocks{};
    constexpr std::array sizes{8, 23, 41, 64, 79, 120, 162, 221, 291, 420, 650, 900,
                               1040, 2048, 3001, 7000};
    uint32_t seed = 0x31825c;
    const auto random = [&] {
        seed ^= seed << 13;
        seed ^= seed >> 17;
        seed ^= seed << 5;
        return seed;
    };
    constexpr uint32_t rounds = 100'000;
    const auto pages = MemoryStats(mmu.get()).private_pages_allocated;
    const auto start = std::chrono::steady_clock::now();
    for (uint32_t i = 0; i < rounds; ++i) {
        auto& block = blocks[random() % blocks.size()];
        if (block.address) {
            CHECK(Read<uint32_t>(mmu.get(), block.address) == block.value);
            free(block.address);
        }
        block = {malloc(sizes[random() % sizes.size()]), i};
        Write(mmu.get(), block.address, block.value);
    }
    for (const auto& block : blocks) {
        CHECK(block.address && Read<uint32_t>(mmu.get(), block.address) == block.value);
        free(block.address);
    }
    const auto elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start);
    const auto allocated = MemoryStats(mmu.get()).private_pages_allocated - pages;
    CHECK(allocated < rounds / 6);
    std::cout << "Heap " << (arch == WA_ARCH_ARM32 ? "ARM32" : "ARM64") << ' ' << rounds
              << " mixed allocations and frees in " << elapsed.count() << " ms, "
              << allocated << " resident pages allocated\n";
    dbt.reset();
    uint8_t byte;
    STATUS(wa_softmmu_read(mmu.get(), small, &byte, 1), WA_ERR_FAULT);
}

struct ObjectHandles {
    std::array<uint32_t, 3> objects{0, 41, 41};

    bool Same(const uint64_t* args, uint64_t& result) const {
        if (args[0] != 5 || args[1] >= objects.size() || args[2] >= objects.size()) return false;
        result = objects[args[1]] == objects[args[2]];
        return true;
    }
    static int32_t Call(wa_host_call_ctx_t* ctx, void* user) {
        return static_cast<ObjectHandles*>(user)->Same(ctx->args, ctx->ret0) ? WA_OK : WA_ERR_INVALID;
    }
#ifdef __EMSCRIPTEN__
    static bool Fast(wa::dbt::FastHostCall& call) {
        return static_cast<ObjectHandles*>(call.user)->Same(call.args, call.result);
    }
#endif
};

void TestFastHosts(wa_dbt& dbt, wa_guest_arch_t arch, wa_softmmu_t* mmu, uint32_t file_id) {
    constexpr uint64_t page = WA_PAGE_SIZE;
    constexpr uint64_t src_page = 0x400000, dst_page = 0x500000, cow_page = 0x600000;
    constexpr uint32_t rw = WA_PROT_READ | WA_PROT_WRITE;
    constexpr char text[] = "Phase 15 resident bytes";
    constexpr auto src = src_page + page - 4, dst = dst_page + page - 11;
    OK(wa_softmmu_map_anon(mmu, src_page, 2 * page, rw));
    OK(wa_softmmu_map_anon(mmu, dst_page, 2 * page, rw));
    OK(wa_softmmu_map_guard(mmu, dst_page + 2 * page, page));
    Write(mmu, src, text);
    Write(mmu, dst, std::array<uint8_t, sizeof(text) + 4>{});

    ObjectHandles objects;
    uint64_t same;
    OK(wa::dbt::RegisterHost(dbt, "JNIEnv", "FixtureIsSameObject", ObjectHandles::Call,
                             &objects, false, &same));
#ifdef __EMSCRIPTEN__
    wa::dbt::RegisterFastHost(dbt, same, ObjectHandles::Fast);
#endif
    CHECK(Call(&dbt, same, {5, 0, 0}) == 1);
    CHECK(Call(&dbt, same, {5, 1, 2}) == 1);
    CHECK(Call(&dbt, same, {5, 0, 2}) == 0);
    const uint64_t invalid[]{5, 1, 3};
    uint64_t result;
    STATUS(wa_dbt_call(&dbt, same, invalid, std::size(invalid), &result), WA_ERR_INVALID);

    constexpr uint32_t warmup = 256, rounds = 10'000, memory_rounds = 2048;
    const auto measure = [&](const char* name, std::initializer_list<uint64_t> warm_args,
                             std::initializer_list<uint64_t> args, uint64_t warm_result,
                             uint64_t expected) {
        const auto entry = Find(&dbt, name);
        wa::BootProfile cold;
        {
            const wa::BootProfile::Capture capture(cold);
            CHECK(Call(&dbt, entry, warm_args) == warm_result);
        }
        wa::BootProfile hot;
        const auto start = std::chrono::steady_clock::now();
        {
            const wa::BootProfile::Capture capture(hot);
            CHECK(Call(&dbt, entry, args) == expected);
        }
        const auto elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start);
        std::cout << name << ' ' << elapsed.count() << " ms, " << hot.dbt_stats.jit_chains
                  << " chains, " << hot.dbt_stats.jit_fast_host_calls << " fast calls, "
                  << hot.dbt_stats.iotlb_slow_writes << " slow writes, "
                  << cold.dbt_stats.wasm_units_compiled << " warmup units, "
                  << cold.dbt_stats.wasm_bytes_emitted << " Wasm bytes, "
                  << cold.dbt_stats.jit_emit_ms << " ms emission, " << cold.dbt_stats.jit_install_ms
                  << " ms install, " << cold.dbt_stats.tier0_insns << " warmup Tier-0 instructions\n";
        CHECK(!cold.dbt_stats.jit_evictions && !hot.dbt_stats.jit_evictions);
        return hot.dbt_stats;
    };
    constexpr uint32_t space_rounds = 100'000;
#ifdef __EMSCRIPTEN__
    const auto space_entry = Find(&dbt, "wa_hot_space");
    CHECK(Call(&dbt, space_entry, {4096}) == 2048);
    for (unsigned i = 0; i < 128; ++i) CHECK(Call(&dbt, space_entry, {4}) == 2);
    const auto benchmark_space = [&](bool inlined) {
        const auto before = DbtStats(&dbt).host_calls;
        wa::BootProfile profile;
        const auto start = std::chrono::steady_clock::now();
        {
            const wa::BootProfile::Capture capture(profile);
            CHECK(Call(&dbt, space_entry, {space_rounds}) == space_rounds / 2);
        }
        const auto elapsed = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - start);
        const auto& stats = profile.dbt_stats;
        CHECK(DbtStats(&dbt).host_calls - before == space_rounds);
        CHECK(stats.jit_chains && stats.jit_direct_chains == stats.jit_chains);
        std::cout << "isspace x " << space_rounds << (inlined ? " inline " : " imported ")
                  << elapsed.count() << " ms, "
                  << stats.jit_fast_host_calls - stats.jit_inline_host_calls << " fast_host imports, "
                  << stats.jit_inline_host_calls << " inlined, "
                  << stats.jit_direct_chains << " direct chains\n";
        CHECK(stats.jit_fast_host_calls >= space_rounds - 256);
        CHECK(stats.jit_inline_host_calls == (inlined ? stats.jit_fast_host_calls : 0));
    };
    // Disable only the inline op table, keeping the same Wasm code and profiling level.
    const auto ctype_stubs = std::exchange(dbt.inline_ctype, {});
    benchmark_space(false);
    dbt.inline_ctype = ctype_stubs;
    benchmark_space(true);
#else
    measure("wa_hot_space", {warmup}, {space_rounds}, warmup / 2, space_rounds / 2);
#endif
    const auto heap = measure("wa_hot_heap", {warmup}, {rounds}, 7 * warmup, 7 * rounds);
    const auto memory = measure("wa_hot_memory", {dst, src, sizeof(text), warmup},
        {dst, src, sizeof(text), memory_rounds}, warmup * (sizeof(text) - 1),
        memory_rounds * (sizeof(text) - 1));
    const auto jni = measure("wa_hot_same_object", {same, warmup}, {same, rounds}, warmup / 2, rounds / 2);
#ifdef __EMSCRIPTEN__
    // Run through the regular DBT entry point. Each 8192-tick guest scheduler
    // slice can start another chain, and the function prologues are still cold.
    CHECK(heap.jit_fast_host_calls >= 6 * rounds - 32 && heap.iotlb_slow_writes < 10);
    CHECK(memory.jit_fast_host_calls >= 13 * memory_rounds - 32);
    CHECK(jni.jit_fast_host_calls >= rounds - 32);
    wa::BootProfile accounting;
    accounting.collect_hotspots = true;
    {
        const wa::BootProfile::Capture capture(accounting);
        CHECK(Call(&dbt, Find(&dbt, "wa_hot_space"), {rounds}) == rounds / 2);
        CHECK(Call(&dbt, Find(&dbt, "wa_hot_same_object"), {same, rounds}) == rounds / 2);
        CHECK(Call(&dbt, Find(&dbt, "wa_hot_heap"), {warmup}) == 7 * warmup);
    }
    CHECK(accounting.host_calls.at("isspace").calls == rounds);
    CHECK(accounting.dbt_stats.jit_inline_host_calls == 0);
    CHECK(accounting.host_calls.at("FixtureIsSameObject").calls == rounds);
    CHECK(accounting.host_calls.at("malloc").calls == warmup);
    CHECK(accounting.host_calls.at("free").calls == 2 * warmup);
#endif

    const std::pair<const char*, int (*)(int)> ctype[] = {
        {"isspace", ::isspace}, {"isalpha", ::isalpha}, {"isdigit", ::isdigit},
        {"isalnum", ::isalnum}, {"isxdigit", ::isxdigit}, {"isupper", ::isupper},
        {"islower", ::islower}, {"isprint", ::isprint}, {"isgraph", ::isgraph},
        {"ispunct", ::ispunct}, {"iscntrl", ::iscntrl}, {"isblank", ::isblank},
        {"isascii", ::isascii}, {"tolower", ::tolower}, {"toupper", ::toupper},
    };
    constexpr uint32_t count = 259;
    const auto batch = Find(&dbt, "wa_ctype_results");
    for (const auto& [name, fn] : ctype) {
        const auto stub = wa::dbt::FindVirtualSymbol(dbt, "libc.so", name);
        CHECK(stub);
        Call(&dbt, batch, {stub, dst, count});
        const auto results = Read<std::array<int32_t, count>>(mmu, dst);
        for (size_t i = 0; i < results.size(); ++i) {
            const auto value = static_cast<int>(i) - 2;
            const auto expected = value >= -1 && value <= 255 ? fn(value) : 0;
            CHECK(static_cast<int32_t>(Call(&dbt, stub, {static_cast<uint32_t>(value)})) == expected);
            CHECK(results[i] == expected);
        }
    }

    const auto looper_symbol = [&](const char* name) {
        const auto stub = wa::dbt::FindVirtualSymbol(dbt, "libandroid.so", name);
        CHECK(stub);
        return stub;
    };
    const auto poll_once = looper_symbol("ALooper_pollOnce");
    const auto looper = Call(&dbt, looper_symbol("ALooper_prepare"), {1});
    CHECK(looper && Call(&dbt, looper_symbol("ALooper_forThread")) == looper);
    const auto poll_loop = Find(&dbt, "wa_hot_poll");
#ifdef __EMSCRIPTEN__
    for (unsigned i = 0; i < 128; ++i) CHECK(Call(&dbt, poll_loop, {poll_once, 4}) == 4);
#endif
    const auto polls = measure("wa_hot_poll", {poll_once, warmup}, {poll_once, rounds}, warmup, rounds);
    Call(&dbt, looper_symbol("ALooper_wake"), {looper});
    CHECK(Call(&dbt, poll_loop, {poll_once, warmup}) == warmup - 1);
#ifdef __EMSCRIPTEN__
    CHECK(polls.jit_fast_host_calls >= rounds - 64);
    CHECK(polls.jit_chains < 64 && polls.jit_direct_chains == polls.jit_chains);
#endif
    const auto eventfd = wa::dbt::FindVirtualSymbol(dbt, "libc.so", "eventfd");
    CHECK(eventfd);
    const auto fd = Call(&dbt, eventfd, {0, 0x800}); // EFD_NONBLOCK
    CHECK(fd <= INT32_MAX);
    CHECK(Call(&dbt, looper_symbol("ALooper_addFd"), {looper, fd, 17, 1, 0, 0}) == 1);
    wa::BootProfile watched;
    {
        const wa::BootProfile::Capture capture(watched);
        CHECK(Call(&dbt, poll_loop, {poll_once, warmup}) == warmup);
    }
    CHECK(watched.dbt_stats.jit_fast_host_calls == 0);
    CHECK(Call(&dbt, looper_symbol("ALooper_removeFd"), {looper, fd}) == 1);
    CHECK(Call(&dbt, wa::dbt::FindVirtualSymbol(dbt, "libc.so", "close"), {fd}) == 0);

    const auto move = Find(&dbt, "wa_move_bytes");
    for (uint32_t i = 0; i < 64; ++i)
        CHECK(Call(&dbt, move, {dst, src, sizeof(text)}) == dst);
    const auto crossing = dst_page + 2 * page - 2;
    Write(mmu, crossing, uint16_t{0xbeef});
    const uint64_t guard_args[]{crossing, src, sizeof(text)};
    STATUS(wa_dbt_call(&dbt, move, guard_args, std::size(guard_args), &result), WA_ERR_FAULT);
    CHECK(Read<uint16_t>(mmu, crossing) == 0xbeef);
    OK(wa_softmmu_map_file_lazy(mmu, cow_page, page, rw, file_id, 0, page, 1));
    const auto cow = MemoryStats(mmu).cow_faults;
    CHECK(Call(&dbt, move, {cow_page, src, sizeof(text)}) == cow_page);
    CHECK(MemoryStats(mmu).cow_faults == cow + 1);
    CHECK(std::memcmp(Read<std::array<char, sizeof(text)>>(mmu, cow_page).data(), text, sizeof(text)) == 0);
}

struct RoutedSymbol {
    wa_guest_arch_t arch;
    wa_dbt_t* dbt;
    wa_softmmu_t* mmu;
    unsigned calls = 0;

    static int32_t Call(wa_host_call_ctx_t* ctx, void* user) {
        auto& route = *static_cast<RoutedSymbol*>(user);
        CHECK(ctx->arch == route.arch && ctx->dbt == route.dbt && ctx->mmu == route.mmu);
        CHECK(ctx->args[0] == 7 && ctx->args[1] == 13);
        ++route.calls;
        ctx->ret0 = ctx->args[0] * ctx->args[1];
        return WA_OK;
    }

    static int32_t Unexpected(wa_host_call_ctx_t*, void*) {
        CHECK(false);
        return WA_ERR_INTERNAL;
    }
};

constexpr size_t kColdSize = 256 * 1024;

size_t ColdFileOffset(const std::vector<uint8_t>& bytes) {
    for (size_t offset = 0; offset + kColdSize <= bytes.size(); offset += WA_PAGE_SIZE) {
        if (bytes[offset] == 0x73 && bytes[offset + kColdSize - 1] == 0x89 &&
            std::all_of(bytes.data() + offset + 1, bytes.data() + offset + kColdSize - 1,
                        [](uint8_t byte) { return byte == 0; }))
            return offset;
    }
    CHECK(false);
    return 0;
}

void EmitWasm(wa_dbt_t* dbt, uint64_t entry, const char* path) {
    const auto before = DbtStats(dbt);
    uint8_t* bytes = nullptr;
    size_t length = 0;
    OK(wa_dbt_compile_wasm_unit(dbt, entry, &bytes, &length));
    const std::unique_ptr<uint8_t, decltype(&wa_dbt_free_buffer)> output(bytes, wa_dbt_free_buffer);
    CHECK(bytes && length > 8 && !std::memcmp(bytes, "\0asm\1\0\0\0", 8));
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    file.write(reinterpret_cast<const char*>(output.get()), static_cast<std::streamsize>(length));
    file.close();
    CHECK(file.good());
    const auto stats = DbtStats(dbt);
    CHECK(stats.wasm_units_compiled - before.wasm_units_compiled == 1 &&
          stats.wasm_bytes_emitted - before.wasm_bytes_emitted == length);
}

void EmitArm64CryptoWasm(const char* path) {
    constexpr uint64_t entry = 0x1000;
    constexpr std::array<uint32_t, 15> code{
        0x4e284820, // aese v0.16b, v1.16b
        0x4e285862, // aesd v2.16b, v3.16b
        0x4e2868a4, // aesmc v4.16b, v5.16b
        0x4e2878e6, // aesimc v6.16b, v7.16b
        0x0ee9e108, // pmull v8.1q, v8.1d, v9.1d
        0x4eebe14b, // pmull2 v11.1q, v10.2d, v11.2d
        0x4e28498c, // aese v12.16b, v12.16b
        0x4e2859ad, // aesd v13.16b, v13.16b
        0x4e2869ce, // aesmc v14.16b, v14.16b
        0x4e2879ef, // aesimc v15.16b, v15.16b
        0x5e124230, // sha256h q16, q17, v18.4s
        0x5e125293, // sha256h2 q19, q20, v18.4s
        0x5e282ad5, // sha256su0 v21.4s, v22.4s
        0x5e196317, // sha256su1 v23.4s, v24.4s, v25.4s
        0xd65f03c0, // ret
    };
    Mmu mmu(wa_softmmu_create(nullptr, nullptr), wa_softmmu_destroy);
    CHECK(mmu != nullptr);
    Dbt dbt(wa_dbt_create(WA_ARCH_ARM64, mmu.get()), wa_dbt_destroy);
    CHECK(dbt != nullptr);
    OK(wa_softmmu_map_anon(mmu.get(), entry, WA_PAGE_SIZE, WA_PROT_READ | WA_PROT_WRITE | WA_PROT_EXEC));
    Write(mmu.get(), entry, code);
    EmitWasm(dbt.get(), entry, path);
}

void TestArm64FusedMath() {
    using swift::runtime::arm64::EvaluateFusedFP;
    const auto check = [](uint32_t a, uint32_t b, uint32_t c, uint32_t fpcr, uint32_t bits, uint32_t flags) {
        const auto result = EvaluateFusedFP(a, b, c, 32, 0, fpcr);
        CHECK(result.value == bits);
        CHECK(result.exceptions == flags);
    };
    check(0x3f800800, 0x3f7ff000, 0xbf800000, 0, 0xb3800000, 0); // Fused cancellation.
    check(0x3f800000, 0x33800000, 0x3f800000, 0, 0x3f800000, 16); // Nearest even.
    check(0x3f800000, 0x33800000, 0x3f800000, 1u << 22, 0x3f800001, 16);
    check(0x3f800000, 0xbf800000, 0x3f800000, 2u << 22, 0x80000000, 0);
    check(0x00800000, 0x3f000000, 0, 0, 0x00400000, 0); // Exact subnormal.
    check(0x00800000, 0x3f000000, 0, 1u << 24, 0, 8); // Flush to zero.
    check(0x00000001, 0x3f000000, 0, 0, 0, 24); // Inexact underflow.
    check(0x7f7fffff, 0x40000000, 0, 0, 0x7f800000, 20);
    check(0x7f800000, 0, 0x3f800000, 0, 0x7fc00000, 1);
    check(0x7fa01234, 0x3f800000, 0, 0, 0x7fe01234, 1);
}

void TestResumableHostCalls(wa_dbt& dbt, const std::function<void()>& drive_pool = {}) {
    using namespace wa::dbt;
    using namespace std::chrono_literals;
    struct Callback {
        bool timed = false;
        unsigned calls = 0;
        std::optional<ResumableHostCall::Wakeup> wakeup;
        Deadline due = kNoDeadline;

        static int32_t Invoke(wa_host_call_ctx_t* ctx, void* arg) {
            auto& self = *static_cast<Callback*>(arg);
            const auto* call = ResumableHostCall::Current();
            CHECK(call && call->wakeup.thread == CurrentThread(*ctx->dbt)->id);
            if (++self.calls == 1) {
                self.wakeup = call->wakeup;
                if (self.timed) self.due = Clock::now() + 30ms;
                call->ParkUntil(self.due);
            }
            CHECK(self.calls == 2 && (!self.timed || Clock::now() >= self.due));
            ctx->ret0 = 43;
            return WA_OK;
        }
    } signaled, timed{.timed = true};
    const auto start = Find(&dbt, "wa_native_worker_start");
    const auto run = Find(&dbt, "wa_native_worker_gated_call");
    const auto gate = AllocateGuest(dbt, 32);
    CHECK(gate);
    const auto spawn = [&](const char* name, Callback& callback, uint64_t args) {
        uint64_t stub = 0;
        OK(RegisterHost(dbt, "", name, Callback::Invoke, &callback, false, &stub));
        Write(dbt.mmu, args, stub);
        Write(dbt.mmu, args + 8, uint32_t{0});
        const auto thread = Call(&dbt, start, {run, args});
        CHECK(thread);
        // pthread_create can give the new thread a turn on the native caller's stack.
        Write(dbt.mmu, args + 8, uint32_t{1});
        return thread;
    };
    const auto step = [&](bool allow_callbacks) {
        if (drive_pool) drive_pool();
        RunReadyWorker(dbt, WorkerSelection::Any, allow_callbacks, Clock::now() + 10ms);
        CHECK(!ResumableHostCall::Current());
    };
    const auto until = [&](const auto& ready) {
        const auto limit = Clock::now() + 2s;
        while (!ready() && Clock::now() < limit) step(true);
        CHECK(ready());
    };
    const auto finished = [&](uint64_t id) {
        std::lock_guard lock(dbt.scheduler_mutex);
        return dbt.bionic->threads.at(id).exited;
    };

    const auto first = spawn("wa_test_signaled_host_wait", signaled, gate);
    until([&] { return signaled.calls == 1; });
    const auto second = spawn("wa_test_timed_host_wait", timed, gate + 16);
    until([&] { return timed.calls == 1; });
    CHECK(!finished(first) && signaled.calls == 1);
    CHECK(signaled.wakeup->thread == first);
    signaled.wakeup->Signal();
    step(false);
    CHECK(signaled.calls == 1);
    until([&] { return finished(first); });
    std::this_thread::sleep_until(timed.due);
    until([&] { return finished(second); });
    CHECK(dbt.bionic->threads.at(first).result == 43 && dbt.bionic->threads.at(second).result == 43);
    FreeGuest(dbt, gate);
}

void TestELF(wa_guest_arch_t arch, const char* fixture, const char* wasm_output) {
    const auto arch_name = arch == WA_ARCH_ARM32 ? "armeabi-v7a" : "arm64-v8a";
    std::cout << "Testing " << arch_name << std::endl;
    std::ifstream input(fixture, std::ios::binary);
    CHECK(input.good());
    BackingFile file{
        .bytes = {std::istreambuf_iterator<char>(input), {}}, .reads = {}, .file_id = 21};
    const auto cold_file_offset = ColdFileOffset(file.bytes);
    Mmu source(wa_softmmu_create(BackingFile::Read, &file), wa_softmmu_destroy);
    Mmu clone(wa_softmmu_create(nullptr, nullptr), wa_softmmu_destroy);
    CHECK(source && clone);
    Dbt dbt(wa_dbt_create(arch, source.get()), wa_dbt_destroy);
    Dbt child(wa_dbt_create(arch, clone.get()), wa_dbt_destroy);
    CHECK(dbt && child);
    RoutedSymbol route{arch, dbt.get(), source.get()};
    OK(wa_dbt_register_symbol(dbt.get(), "libunrelated.so", "wa_fixture_route",
                              RoutedSymbol::Unexpected, nullptr));

    constexpr uint64_t bias = 0x12000000;
    uint64_t base = 0;
    STATUS(
        wa_dbt_load_elf(dbt.get(), file.file_id, file.bytes.data(), file.bytes.size(), bias, &base),
        WA_ERR_NOENT);
    uint8_t byte;
    STATUS(wa_softmmu_read(source.get(), bias, &byte, 1), WA_ERR_FAULT);
    CHECK(MemoryStats(source.get()).shared_pages_mapped == 0);
    const auto failed_load_faults = MemoryStats(source.get()).demand_file_faults;
    file.reads.clear();
    OK(wa_dbt_register_symbol(dbt.get(), "libwa_virtual.so", "wa_fixture_route", RoutedSymbol::Call,
                              &route));
    OK(wa_dbt_load_elf(dbt.get(), file.file_id, file.bytes.data(), file.bytes.size(), bias, &base));
    CHECK(base == bias);

    const auto data = Find(dbt.get(), "wa_data");
    const auto getter = Find(dbt.get(), "wa_get_data");
    const auto add_data = Find(dbt.get(), "wa_add_data");
    const auto cold = Find(dbt.get(), "wa_cold");
    const auto bss = Find(dbt.get(), "wa_bss");
    CHECK(Read<uint32_t>(source.get(), Find(dbt.get(), "wa_ctor_value")) == 0x13579bdf);
    CHECK(Read<uint32_t>(source.get(), bss) == 37);
    const auto before_bss = file.reads.size();
    CHECK(Read<uint32_t>(source.get(), bss + 2048 * sizeof(uint32_t)) == 0);
    CHECK(file.reads.size() == before_bss);
    CHECK(Call(dbt.get(), Find(dbt.get(), "wa_read_relocated")) == 42);
    STATUS(wa_dbt_find_symbol(dbt.get(), "wa_missing", &base), WA_ERR_NOENT);

    OK(wa_softmmu_clone_shared_mappings(clone.get(), source.get()));
    CHECK(Read<uint32_t>(clone.get(), data) == 19);
    CHECK(Call(child.get(), getter) == 19);
    const auto before_cow = MemoryStats(clone.get());
    CHECK(before_cow.cow_faults == 0);
    CHECK(Call(child.get(), add_data, {23}) == 42);
    CHECK(MemoryStats(clone.get()).cow_faults == 1);
    CHECK(MemoryStats(clone.get()).private_pages_allocated > before_cow.private_pages_allocated);
    CHECK(Call(dbt.get(), getter) == 19 && Call(child.get(), getter) == 42);

    constexpr uint64_t scratch = 0x00200000;
    constexpr uint64_t guard = scratch + WA_PAGE_SIZE;
    constexpr auto rw = WA_PROT_READ | WA_PROT_WRITE;
    OK(wa_softmmu_map_anon(source.get(), scratch, WA_PAGE_SIZE, rw));
    OK(wa_softmmu_map_guard(source.get(), guard, WA_PAGE_SIZE));
    STATUS(wa_softmmu_read(source.get(), guard, &byte, 1), WA_ERR_FAULT);
    STATUS(wa_softmmu_write(source.get(), guard, &byte, 1), WA_ERR_FAULT);
    CHECK(MemoryStats(source.get()).guard_faults == 2);

    CHECK(Call(dbt.get(), Find(dbt.get(), "wa_sum6"), {1, 2, 3, 4, 5, 6}) == 91);
    if (arch == WA_ARCH_ARM32) {
        const auto arm = Find(dbt.get(), "wa_arm_entry");
        CHECK((arm & 1u) == 0 && (getter & 1u) == 1);
        CHECK(Call(dbt.get(), arm, {0x5a}) == (0x5a ^ 0x12));
    } else {
        const auto cache_type = Call(dbt.get(), Find(dbt.get(), "wa_read_cache_type"));
        constexpr auto coherence = (1u << 29) | (1u << 28);
        CHECK((cache_type & coherence) == coherence);
    }

    const std::array<int32_t, 4> first{3, -5, 7, 11};
    const std::array<int32_t, 4> second{13, 2, -3, 17};
    Write(source.get(), scratch, first);
    Write(source.get(), scratch + sizeof(first), second);
    CHECK(Call(dbt.get(), Find(dbt.get(), "wa_neon_dot"), {scratch, scratch + sizeof(first)}) ==
          195);

    const float angle = 0.5f;
    const auto expected_math = std::bit_cast<uint32_t>(std::sin(angle) + std::cos(angle) + 2.0f);
    CHECK(Call(dbt.get(), Find(dbt.get(), "wa_math_bits"), {std::bit_cast<uint32_t>(angle)}) ==
          expected_math);
    const char message[] = "Hello from guest memory";
    Write(source.get(), scratch, message);
    CHECK(Call(dbt.get(), Find(dbt.get(), "wa_libc_roundtrip"), {scratch, sizeof(message) - 1}) ==
          sizeof(message));
    CHECK(Call(dbt.get(), Find(dbt.get(), "wa_sync_futex")) == 0);
    CHECK(Call(dbt.get(), Find(dbt.get(), "wa_sync_timed_condition")) == 0);
#ifdef __EMSCRIPTEN__
    if (arch == WA_ARCH_ARM64) {
        wa::BootProfile profile;
        profile.collect_hotspots = true;
        constexpr uint32_t rounds = 1024;
        {
            const wa::BootProfile::Capture capture(profile);
            CHECK(Call(dbt.get(), Find(dbt.get(), "wa_hot_libc"),
                       {scratch + 128, scratch, sizeof(message), rounds}) == rounds * (sizeof(message) - 1));
        }
        CHECK(profile.dbt_stats.jit_fast_host_calls > rounds);
        for (const auto* name : {"pthread_mutex_lock", "pthread_mutex_unlock", "memcpy", "memmove",
                                 "memcmp", "strlen"})
            CHECK(profile.host_calls.at(name).calls == rounds);
    }
#endif
    CHECK(Call(dbt.get(), Find(dbt.get(), "wa_call_virtual"), {7, 13}) == 94 && route.calls == 1);

    const std::array<int32_t, 8> values{42, -7, 17, INT32_MAX, 9, -7, INT32_MIN, 0};
    auto sorted = values;
    std::sort(sorted.begin(), sorted.end());
    Write(source.get(), scratch, values);
    CHECK(Call(dbt.get(), Find(dbt.get(), "wa_sort"), {scratch, values.size()}) == 0x2468);
    CHECK((Read<decltype(sorted)>(source.get(), scratch) == sorted));

    const auto unit = Find(dbt.get(), "wa_wasm_unit");
    const uint64_t fault_args[] = {guard, 5};
    uint64_t ret;
    STATUS(wa_dbt_call(dbt.get(), unit, fault_args, 2, &ret), WA_ERR_FAULT);
    CHECK(MemoryStats(source.get()).guard_faults == 3);
    Write(source.get(), scratch, uint32_t{37});
    CHECK(Call(dbt.get(), unit, {scratch, 5}) == 42);
    CHECK(Read<uint32_t>(source.get(), scratch) == 42);
    EmitWasm(dbt.get(), unit, wasm_output);

    const auto memory = MemoryStats(source.get());
    const auto faults = memory.demand_file_faults - failed_load_faults;
    CHECK(faults > 0 && faults < (kColdSize / WA_PAGE_SIZE) / 4);
    CHECK(memory.shared_pages_mapped >= kColdSize / WA_PAGE_SIZE);
    CHECK(faults + MemoryStats(clone.get()).demand_file_faults == file.reads.size());
    CHECK(std::none_of(file.reads.begin(), file.reads.end(), [&](const auto& read) {
        return read.offset < cold_file_offset + kColdSize &&
               read.offset + read.length > cold_file_offset;
    }));
    const auto before_cold = file.reads.size();
    CHECK(Read<uint8_t>(clone.get(), cold + kColdSize - 1) == 0x89);
    CHECK(Read<uint8_t>(source.get(), cold + kColdSize - 1) == 0x89);
    CHECK(file.reads.size() == before_cold + 1);
    STATUS(wa_softmmu_write(source.get(), cold, &byte, 1), WA_ERR_FAULT);

    const auto stats = DbtStats(dbt.get());
    CHECK(stats.blocks_executed > 0 && stats.insns_executed > 0);
    CHECK(stats.host_calls >= 11 && stats.reverse_callbacks >= values.size() - 1);
    if (arch == WA_ARCH_ARM64) {
        // The worker's countdown spans more than 10 million instructions
        // while the calling guest is parked in pthread_join.
        CHECK(Call(dbt.get(), Find(dbt.get(), "wa_run_sliced_worker"), {6'000'000}) == 1);
        const auto after = DbtStats(dbt.get());
        const auto instructions = after.insns_executed - stats.insns_executed;
        CHECK(instructions > 10'000'000);
#ifdef __EMSCRIPTEN__
        CHECK(after.jit_entries > stats.jit_entries);
        CHECK(after.tier0_insns - stats.tier0_insns < instructions / 20);
#endif
        TestResumableHostCalls(*dbt);
    }
    std::cout << arch_name << " passed with " << faults << " file faults across "
              << memory.shared_pages_mapped << " shared mappings and " << stats.reverse_callbacks
              << " reverse callbacks\n";
    TestFastHosts(*dbt, arch, source.get(), file.file_id);
}

#ifdef __EMSCRIPTEN__
EM_JS(void, AllowDispatcherTableGrowth, (int allow), {
    const prototype = WebAssembly.Table.prototype;
    if (allow) {
        prototype.grow = Module['testTableGrow'];
        delete Module['testTableGrow'];
    } else {
        Module['testTableGrow'] = prototype.grow;
        prototype.grow = () => { throw new RangeError('Test dispatcher table limit'); };
    }
});

EM_JS(void, ReplaceFirstJitUnit, (const wa_dbt_t* dbt, uintptr_t unit), {
    Module['waDbtJit'].get(dbt).table.set(1, wasmTable.get(unit));
});

EM_JS(uint64_t, InvokeJitTestUnit, (const wa_dbt_t* dbt, wa::dbt::GuestCpu* cpu,
                                     uint64_t pc, unsigned slot), {
    const cache = Module['waDbtJit'].get(dbt);
    return slot ? cache.table.get(slot)(cpu) : cache.dispatch(cpu, pc, 0);
});

EM_JS(int, InstallDispatcherOnlyUnit, (const wa_dbt_t* dbt, unsigned slot,
                                        const uint8_t* bytes, size_t size), {
    const cache = Module['waDbtJit'].get(dbt);
    const originals = cache.testOriginals || (cache.testOriginals = new Map());
    if (!bytes) {
        cache.table.set(slot, originals.get(slot));
        originals.delete(slot);
        return 1;
    }
    const code = HEAPU8.subarray(bytes, bytes + size);
    if (!WebAssembly.validate(code) || cache.svm.unit_table !== cache.table) return 0;
    const unit = new WebAssembly.Instance(new WebAssembly.Module(code), { svm: cache.svm });
    originals.set(slot, cache.table.get(slot));
    cache.table.set(slot, unit.exports.run);
    return 1;
});

EM_JS(int, TestMemoryIsShared, (), {
    return wasmMemory.buffer instanceof SharedArrayBuffer;
});

EM_JS(void, HoldUnitTable, (const wa_dbt_t* dbt), {
    Module['testInvalidatedTable'] = Module['waDbtJit'].get(dbt).table;
});

EM_JS(int, CheckInvalidatedUnitTable, (const wa_dbt_t* dbt), {
    const table = Module['testInvalidatedTable'];
    delete Module['testInvalidatedTable'];
    if (Module['waDbtJit'].has(dbt)) return 0;
    for (let slot = 0; slot < table.length; ++slot)
        if (table.get(slot)) return 0;
    return 1;
});

EM_JS(void, SetMockJitCache, (int mode), {
    if (mode === -2) {
        delete Module['waJitCache'].observePcs;
        return;
    }
    if (mode < 0) {
        delete Module['waJitCache'];
        delete Module['testJitCache'];
        return;
    }
    if (Module['testJitCache']) {
        Module['testJitCache'].mode = mode;
        return;
    }
    const cache = { mode, entries: new Map(), observers: new Set(), hits: 0, misses: 0, puts: 0, valid: true };
    Module['testJitCache'] = cache;
    Module['waJitCache'] = {
        observePcs(observe) {
            for (const entry of cache.entries.values()) observe(entry.pc);
            cache.observers.add(observe);
            return () => cache.observers.delete(observe);
        },
        get(pc, hash) {
            cache.valid &&= typeof pc === 'bigint' && typeof hash === 'bigint' &&
                            BigInt.asUintN(64, hash) === hash;
            const entry = cache.entries.get(pc + '/' + hash);
            if (!entry) {
                ++cache.misses;
                return undefined;
            }
            ++cache.hits;
            if (cache.mode === 1) return entry.bytes;
            if (cache.mode === 2) return Uint8Array.of(0);
            if (cache.mode === 3) {
                // Valid module with the expected table import and run(i32) -> i32.
                return new WebAssembly.Module(Uint8Array.of(
                    0, 97, 115, 109, 1, 0, 0, 0,
                    1, 6, 1, 0x60, 1, 0x7f, 1, 0x7f,
                    2, 20, 1, 3, 115, 118, 109, 10, 117, 110, 105, 116, 95, 116, 97, 98, 108, 101,
                    1, 0x70, 0, 0,
                    3, 2, 1, 0,
                    7, 7, 1, 3, 114, 117, 110, 0, 0,
                    10, 6, 1, 4, 0, 0x41, 0, 0x0b
                ));
            }
            return entry.module;
        },
        put(pc, hash, bytes, compiled) {
            ++cache.puts;
            cache.valid &&= bytes instanceof Uint8Array &&
                bytes.buffer !== wasmMemory.buffer && !(bytes.buffer instanceof SharedArrayBuffer) &&
                compiled instanceof WebAssembly.Module && WebAssembly.validate(bytes) &&
                WebAssembly.Module.imports(compiled).some(entry =>
                    entry.module === 'svm' && entry.name === 'unit_table' && entry.kind === 'table') &&
                WebAssembly.Module.imports(compiled).some(entry => entry.name === 'sym_19');
            cache.entries.set(pc + '/' + hash, { pc, bytes, module: compiled });
            for (const observe of cache.observers) observe(pc);
        },
    };
});

EM_JS(int, CheckMockJitCache, (int hits, int misses, int puts), {
    const cache = Module['testJitCache'];
    return cache.valid && cache.hits === hits && cache.misses === misses && cache.puts === puts;
});

constexpr uint32_t kCodeRX = WA_PROT_READ | WA_PROT_EXEC;
constexpr uint32_t kCodeRWX = kCodeRX | WA_PROT_WRITE;

template <typename T> void MapJitCode(wa_softmmu_t* mmu, uint64_t pc, const T& instructions) {
    const auto page = pc & ~uint64_t(WA_PAGE_SIZE - 1);
    OK(wa_softmmu_map_anon(mmu, page, WA_PAGE_SIZE, kCodeRWX));
    Write(mmu, pc, instructions);
    OK(wa::softmmu::Protect(mmu, page, WA_PAGE_SIZE, kCodeRX));
}

uint32_t Arm64Branch(uint64_t from, uint64_t to) {
    return 0x14000000u | (((to - from) >> 2) & 0x03ffffffu);
}

void WarmJitUnit(wa::dbt::WasmJit& jit, uint64_t pc) {
    for (unsigned i = 0; i < 254; ++i) {
        if (jit.Observe(pc)) {
            CHECK(jit.Prepare(pc));
            return;
        }
    }
    CHECK(false);
}

void TestArm64HintsAndBitOperations() {
    using namespace wa::dbt;
    constexpr uint64_t code = 0x200000;
    constexpr uint32_t ret = 0xd65f03c0, nop = 0xd503201f;
    using Function = std::array<uint32_t, 8>;
    constexpr std::array instructions{
        Function{0xd503245f, 0xd503233f, nop, 0xd503241f, 0xd503237f, 0xd50323ff, 0xd50323bf, ret},
        Function{0x5ac00020, ret}, // rbit w0, w1
        Function{0xdac00020, ret}, // rbit x0, x1
        Function{0x5ac01020, ret}, // clz w0, w1
        Function{0xdac01020, ret}, // clz x0, x1
        Function{0x4f02e740, 0x6f00e400, 0x4e083c00, 0x4e183c01, ret}, // movi v0.2d, #0
        Function{0x4f02e740, 0x4e083c00, 0x4e183c01, ret}, // movi v0.16b, #0x5a
        Function{0xb3781c20, ret}, // bfi x0, x1, #8, #8
        Function{0xd53bd040, ret}, // mrs x0, tpidr_el0
        Function{0x90000000, ret}, // adrp x0, this page
    };
    const auto pc = [&](size_t i) { return code + sizeof(Function) * i; };
    Mmu mmu(wa_softmmu_create(nullptr, nullptr), wa_softmmu_destroy);
    Dbt dbt(wa_dbt_create(WA_ARCH_ARM64, mmu.get()), wa_dbt_destroy);
    CHECK(mmu && dbt);
    MapJitCode(mmu.get(), code, instructions);
    const uint64_t thread_pointer = Call(dbt.get(), pc(8), {});
    CHECK(thread_pointer != 0);
    for (size_t i = 0; i < instructions.size(); ++i) WarmJitUnit(*dbt->wasm_jit, pc(i));
    const auto before = DbtStats(dbt.get());
    const auto exits_before = dbt->foreground.jit_tier0_exits;
    const wa_guest_call_frame_t args{.gpr = {0x11223344, 0x0123456789abcdef}};
    constexpr uint64_t fill = 0x5a5a5a5a5a5a5a5a;
    const std::array<uint64_t, instructions.size()> expected{
        args.gpr[0], 0xf7b3d591, 0xf7b3d591e6a2c480, 0, 7, 0, fill, 0x1122ef44, thread_pointer, code,
    };
    for (size_t i = 0; i < instructions.size(); ++i) {
        wa_guest_call_result_t result{};
        OK(wa_dbt_call_abi(dbt.get(), pc(i), &args, &result));
        CHECK(result.gpr[0] == expected[i]);
        if (i == 5 || i == 6) CHECK(result.gpr[1] == expected[i]);
    }
    CHECK(Call(dbt.get(), pc(3), {0, 0x100000000}) == 32);
    CHECK(Call(dbt.get(), pc(4), {0, 0}) == 64);
    const auto after = DbtStats(dbt.get());
    CHECK(after.jit_entries - before.jit_entries == instructions.size() + 2);
    CHECK(after.tier0_insns == before.tier0_insns && dbt->foreground.jit_tier0_exits == exits_before);
}

void TestArm64ExclusiveLowering() {
    using namespace wa::dbt;
    constexpr uint64_t code = 0x200000, data = 0x400000;
    constexpr uint32_t ret = 0xd65f03c0, nop = 0xd503201f, clrex = 0xd503335f;
    constexpr uint32_t move_loaded = 0xaa0303e0, move_status = 0x2a0403e1;
    using Function = std::array<uint32_t, 6>;
    constexpr uint64_t initial = 0x9988776655443322, replacement = 0xfedcba9876543210;
    Mmu mmu(wa_softmmu_create(nullptr, nullptr), wa_softmmu_destroy);
    Dbt dbt(wa_dbt_create(WA_ARCH_ARM64, mmu.get()), wa_dbt_destroy);
    CHECK(mmu && dbt);
    OK(wa_softmmu_map_anon(mmu.get(), data, WA_PAGE_SIZE, WA_PROT_READ | WA_PROT_WRITE));
    std::array<Function, 40> functions{};
    const auto pc = [&](size_t i) { return code + sizeof(Function) * i; };
    for (unsigned size = 0; size < 4; ++size) {
        for (unsigned ordered = 0; ordered < 2; ++ordered) {
            const uint32_t load = 0x085f7c03u | (size << 30) | (ordered << 15);
            const uint32_t store = 0x08047c02u | (size << 30) | (ordered << 15);
            auto variants = std::span{functions}.subspan((2 * size + ordered) * 5, 5);
            variants[0] = {load, nop, store, move_loaded, move_status, ret};
            variants[1] = {load, clrex, store, move_loaded, move_status, ret};
            variants[2] = {load, 0xf9000402, store, move_loaded, move_status, ret}; // ordinary store clears
            variants[3] = {load, nop, store | (5u << 5), move_loaded, move_status, ret}; // other address
            variants[4] = {load, nop, store ^ (1u << 30), move_loaded, move_status, ret}; // other size
        }
    }
    MapJitCode(mmu.get(), code, functions);
    auto& jit = *(dbt->wasm_jit = std::make_unique<WasmJit>(*dbt));
    for (size_t i = 0; i < functions.size(); ++i) WarmJitUnit(jit, pc(i));
    const auto before = DbtStats(dbt.get());
    const auto exits_before = dbt->foreground.jit_tier0_exits;
    const wa_guest_call_frame_t args{.gpr = {data, 0, replacement, 0, 0, data + 16}};
    for (size_t i = 0; i < functions.size(); ++i) {
        const unsigned width = 8u << (i / 10);
        const uint64_t mask = UINT64_MAX >> (64 - width);
        OK(wa_softmmu_write(mmu.get(), data, &initial, sizeof(initial)));
        OK(wa_softmmu_write(mmu.get(), data + 16, &initial, sizeof(initial)));
        wa_guest_call_result_t result{};
        OK(wa_dbt_call_abi(dbt.get(), pc(i), &args, &result));
        const bool failed = i % 5 != 0;
        CHECK(result.gpr[0] == (initial & mask) && result.gpr[1] == failed);
        uint64_t actual{}, other{};
        OK(wa_softmmu_read(mmu.get(), data, &actual, sizeof(actual)));
        OK(wa_softmmu_read(mmu.get(), data + 16, &other, sizeof(other)));
        CHECK(actual == (failed ? initial : (replacement & mask) | (initial & ~mask)) && other == initial);
    }
    const auto after = DbtStats(dbt.get());
    CHECK(after.jit_entries - before.jit_entries == functions.size());
    CHECK(after.tier0_insns == before.tier0_insns && dbt->foreground.jit_tier0_exits == exits_before);

    auto misaligned = args;
    ++misaligned.gpr[0];
    wa_guest_call_result_t result{};
    CHECK(wa_dbt_call_abi(dbt.get(), pc(30), &misaligned, &result) == WA_ERR_FAULT);
    CHECK(dbt->foreground.last_pc == pc(30) && dbt->foreground.last_fault_address == data + 1);
    OK(wa::softmmu::Protect(mmu.get(), data, WA_PAGE_SIZE, WA_PROT_READ));
    CHECK(wa_dbt_call_abi(dbt.get(), pc(30), &args, &result) == WA_ERR_FAULT);
    CHECK(dbt->foreground.last_pc == pc(30) + 8 && dbt->foreground.last_fault_address == data);
    OK(wa::softmmu::Protect(mmu.get(), data, WA_PAGE_SIZE, WA_PROT_READ | WA_PROT_WRITE));

    // Translate one half of the sequence, with the other half on a cold page.
    constexpr uint64_t load_page = 0x220000, store_page = 0x240000;
    MapJitCode(mmu.get(), load_page, std::array{0xc85ffc03u, Arm64Branch(load_page + 4, store_page)});
    MapJitCode(mmu.get(), store_page, std::array{0xc804fc02u, move_loaded, move_status, ret});
    for (const auto hot : {load_page, store_page}) {
        dbt->wasm_jit = std::make_unique<WasmJit>(*dbt);
        WarmJitUnit(*dbt->wasm_jit, hot);
        OK(wa_softmmu_write(mmu.get(), data, &initial, sizeof(initial)));
        const auto mixed = DbtStats(dbt.get());
        OK(wa_dbt_call_abi(dbt.get(), load_page, &args, &result));
        CHECK(result.gpr[0] == initial && result.gpr[1] == 0);
        CHECK(DbtStats(dbt.get()).jit_entries == mixed.jit_entries + 1);
        CHECK(DbtStats(dbt.get()).tier0_insns > mixed.tier0_insns);
    }
}

void TestArm64Crc32() {
    using namespace wa::dbt;
    constexpr uint64_t code = 0x200000;
    constexpr uint32_t seed = 0x98765432;
    constexpr uint64_t input = 0x0ffedcba76543210;
    using Function = std::array<uint32_t, 2>;
    std::array<Function, 8> functions;
    for (unsigned i = 0; i < functions.size(); ++i) {
        const unsigned width = i % 4;
        // CRC32{B,H,W,X} and CRC32C{B,H,W,X} w0, w0, w1/x1.
        functions[i] = {0x1ac14000u | (uint32_t(width == 3) << 31) | (i << 10), 0xd65f03c0u};
    }
    const auto pc = [&](size_t i) { return code + sizeof(Function) * i; };
    Mmu mmu(wa_softmmu_create(nullptr, nullptr), wa_softmmu_destroy);
    Dbt dbt(wa_dbt_create(WA_ARCH_ARM64, mmu.get()), wa_dbt_destroy);
    CHECK(mmu && dbt);
    MapJitCode(mmu.get(), code, functions);
    for (unsigned i = 0; i < functions.size(); ++i) {
        uint32_t expected = seed;
        const uint32_t polynomial = i < 4 ? 0xedb88320 : 0x82f63b78;
        for (unsigned bit = 0; bit < (8u << (i % 4)); ++bit) {
            const bool feedback = ((expected ^ (input >> bit)) & 1) != 0;
            expected >>= 1;
            if (feedback) expected ^= polynomial;
        }
        CHECK(Call(dbt.get(), pc(i), {seed, input}) == expected);
        WarmJitUnit(*dbt->wasm_jit, pc(i));
        const auto before = DbtStats(dbt.get());
        CHECK(Call(dbt.get(), pc(i), {seed, input}) == expected);
        const auto after = DbtStats(dbt.get());
        CHECK(after.jit_entries == before.jit_entries + 1 && after.tier0_insns == before.tier0_insns);
    }
}

void TestArm64FloatLowering() {
    using namespace wa::dbt;
    using swift::runtime::arm64::EvaluateBinaryFP;
    using swift::runtime::arm64::EvaluateFusedFP;
    struct Instruction {
        uint32_t word, lanes, operation;
        bool fused;
    };
    constexpr std::array operations{
        Instruction{0x1e222820, 1, 2, false}, // fadd s0, s1, s2
        Instruction{0x1e223820, 1, 3, false}, // fsub s0, s1, s2
        Instruction{0x1e220820, 1, 0, false}, // fmul s0, s1, s2
        Instruction{0x0e22d420, 2, 2, false}, // fadd v0.2s, v1.2s, v2.2s
        Instruction{0x0ea2d420, 2, 3, false}, // fsub v0.2s, v1.2s, v2.2s
        Instruction{0x2e22dc20, 2, 0, false}, // fmul v0.2s, v1.2s, v2.2s
        Instruction{0x4e22d420, 4, 2, false}, // fadd v0.4s, v1.4s, v2.4s
        Instruction{0x4ea2d420, 4, 3, false}, // fsub v0.4s, v1.4s, v2.4s
        Instruction{0x6e22dc20, 4, 0, false}, // fmul v0.4s, v1.4s, v2.4s
        Instruction{0x0e22cc20, 2, 0, true}, // fmla v0.2s, v1.2s, v2.2s
        Instruction{0x0ea2cc20, 2, 1, true}, // fmls v0.2s, v1.2s, v2.2s
        Instruction{0x4e22cc20, 4, 0, true}, // fmla v0.4s, v1.4s, v2.4s
        Instruction{0x4ea2cc20, 4, 1, true}, // fmls v0.4s, v1.4s, v2.4s
        Instruction{0x1f020c20, 1, 0, true}, // fmadd s0, s1, s2, s3
        Instruction{0x1f028c20, 1, 1, true}, // fmsub s0, s1, s2, s3
        Instruction{0x1f220c20, 1, 3, true}, // fnmadd s0, s1, s2, s3
        Instruction{0x1f228c20, 1, 2, true}, // fnmsub s0, s1, s2, s3
    };
    constexpr std::array edge_cases{
        0u, 0x80000000u, 1u, 0x00012345u, 0x007fffffu, 0x00800000u,
        0x33000000u, 0x33800000u, 0x3eaaaaabu, 0x3f000000u, 0x3f7ff000u, 0x3f800000u,
        0x3f800800u, 0x40000000u, 0xbf800000u, 0xc0000000u, 0x7f7fffffu, 0xff7fffffu,
        0x7f800000u, 0xff800000u, 0x7fa12345u, 0x7fc12345u, 0xffc54321u,
    };
    constexpr uint64_t entry = 0x200000, exit = 0x300000;
    std::array<uint32_t, 2 * operations.size()> code;
    for (size_t i = 0; i < operations.size(); ++i) {
        code[2 * i] = operations[i].word;
        code[2 * i + 1] = 0xd65f03c0; // ret
    }
    Mmu mmu(wa_softmmu_create(nullptr, nullptr), wa_softmmu_destroy);
    Dbt dbt(wa_dbt_create(WA_ARCH_ARM64, mmu.get()), wa_dbt_destroy);
    CHECK(mmu && dbt);
    MapJitCode(mmu.get(), entry, code);
    auto& jit = *(dbt->wasm_jit = std::make_unique<WasmJit>(*dbt));
    uint32_t seed = 0x2de1a231;
    const auto random = [&] {
        seed = seed * 1664525u + 1013904223u;
        return seed;
    };
    for (size_t i = 0; i < operations.size(); ++i) {
        const auto& op = operations[i];
        const auto pc = entry + i * 8;
        WarmJitUnit(jit, pc);
        for (const uint32_t fpcr : {0u, 1u << 22, 2u << 22, 3u << 22, 1u << 24, 1u << 25}) {
            for (const uint32_t fpsr : {0u, 16u, 17u}) {
                constexpr size_t combinations = edge_cases.size() * edge_cases.size();
                for (size_t sample = 0; sample <= combinations; ++sample) {
                    std::array<uint32_t, 4> left, right, addend, expected{};
                    uint32_t expected_flags = fpsr;
                    for (size_t lane = 0; lane < left.size(); ++lane) {
                        left[lane] = edge_cases[(sample + lane) % edge_cases.size()];
                        right[lane] = edge_cases[(sample / edge_cases.size() + lane) % edge_cases.size()];
                        addend[lane] = (sample & 1) ? random() : edge_cases[(sample + lane * 3) % edge_cases.size()];
                        if (sample == combinations) {
                            // The product lies at a binary32 midpoint. A tiny addend
                            // selects a side even when it disappears in binary64.
                            left[lane] = 0x3f800001 + 2 * lane;
                            right[lane] = 0x3fc00000;
                            addend[lane] = lane % 2 ? 0x0d800000 : 0x8d800000;
                        }
                        if (lane >= op.lanes) continue;
                        const auto result = op.fused
                            ? EvaluateFusedFP(left[lane], right[lane], addend[lane], 32, op.operation, fpcr)
                            : EvaluateBinaryFP(left[lane], right[lane], 32, op.operation, fpcr);
                        expected[lane] = result.value;
                        expected_flags |= result.exceptions;
                    }
                    GuestCpu cpu;
                    cpu.arm64.pc = pc;
                    cpu.arm64.gprs[30] = exit;
                    cpu.arm64.fpcr = fpcr;
                    cpu.arm64.fpsr = fpsr;
                    std::memcpy(cpu.arm64.q[0], addend.data(), sizeof(addend));
                    std::memcpy(cpu.arm64.q[1], left.data(), sizeof(left));
                    std::memcpy(cpu.arm64.q[2], right.data(), sizeof(right));
                    std::memcpy(cpu.arm64.q[3], addend.data(), sizeof(addend));
                    wa::softmmu::CpuAccess memory(mmu.get());
                    const auto result = jit.Run(cpu, pc, 8, memory, nullptr);
                    CHECK(result.status == WA_OK && result.entries == 1 && result.exit == exit);
                    CHECK(!std::memcmp(cpu.arm64.q[0], expected.data(), sizeof(expected)));
                    CHECK(cpu.arm64.fpsr == expected_flags && cpu.arm64.fpcr == fpcr);
                }
            }
        }
    }
}

void TestUnitChaining(bool indirect) {
    using namespace wa::dbt;
    constexpr uint64_t first = 0x200000, second = 0x220000;
    constexpr uint32_t add = 0x91000400u; // add x0, x0, #1
    Mmu mmu(wa_softmmu_create(nullptr, nullptr), wa_softmmu_destroy);
    Dbt dbt(wa_dbt_create(WA_ARCH_ARM64, mmu.get()), wa_dbt_destroy);
    CHECK(mmu && dbt);
    MapJitCode(mmu.get(), first, std::array{add, Arm64Branch(first + 4, second)});
    MapJitCode(mmu.get(), second,
               std::array{add, indirect ? 0xd61f0020u : Arm64Branch(second + 4, first)}); // br x1
    auto& jit = *(dbt->wasm_jit = std::make_unique<WasmJit>(*dbt));
    WarmJitUnit(jit, first);
    WarmJitUnit(jit, second);
    constexpr size_t capacity = 128;
    const auto entries = std::make_unique<std::array<JitDispatchEntry, capacity + 1>>();
    entries->front().slot = (capacity - 1) << kJitDispatchEntryShift;
    auto& first_entry = FindJitDispatchEntry(entries->data(), first);
    first_entry = {first, 1};
    auto& second_entry = FindJitDispatchEntry(entries->data(), second);
    second_entry = {second, 2};
    const auto make_cpu = [&](uint64_t pc, int64_t ticks) {
        GuestCpu cpu;
        cpu.arm64.pc = pc;
        cpu.arm64.gprs[1] = first;
        cpu.run.l1_offset = reinterpret_cast<uintptr_t>(entries->data());
        cpu.run.slice_ticks = ticks;
        return cpu;
    };
    constexpr unsigned hops = 120'000;
    auto cpu = make_cpu(first, 2 * hops);
    // Enter slot 1 directly. Every subsequent invocation must be a Wasm tail call.
    CHECK(InvokeJitTestUnit(dbt.get(), &cpu, first, 1) == first);
    CHECK(cpu.arm64.pc == first && cpu.arm64.gprs[0] == hops);
    CHECK(cpu.run.dispatches == hops - 1 && cpu.run.slice_ticks == 0);
    CHECK(first_entry.slot == 1 && second_entry.slot == 2);

    cpu = make_cpu(first, 3);
    CHECK(InvokeJitTestUnit(dbt.get(), &cpu, first, 1) ==
          swift::runtime::ExitValue(swift::runtime::NativeExit::GuestEvents));
    CHECK(cpu.arm64.pc == second && cpu.arm64.gprs[0] == 1);
    CHECK(cpu.run.dispatches == 1 && cpu.run.slice_ticks == 1);

    cpu = make_cpu(first, 4);
    cpu.run.exit_subcode = 9;
    CHECK(InvokeJitTestUnit(dbt.get(), &cpu, first, 1) == second);
    CHECK(cpu.arm64.gprs[0] == 1 && cpu.run.dispatches == 0 && cpu.run.slice_ticks == 2);

    second_entry = {second, 0};
    cpu = make_cpu(first, 8);
    CHECK(InvokeJitTestUnit(dbt.get(), &cpu, first, 0) == second);
    CHECK(cpu.arm64.gprs[0] == 1 && cpu.run.dispatches == 1 && cpu.run.slice_ticks == 6);
    second_entry = {second, 2};

    if (indirect) {
        // Even a matching tag cannot make a host stub or native exit chain.
        for (const auto target : {uint64_t(WA_HOST_STUB_BASE + WA_HOST_STUB_STRIDE), uint64_t{0}}) {
            auto& forbidden = FindJitDispatchEntry(entries->data(), target);
            forbidden = {target, 1};
            cpu = make_cpu(second, 8);
            cpu.arm64.gprs[1] = target;
            CHECK(InvokeJitTestUnit(dbt.get(), &cpu, second, 2) == target);
            CHECK(cpu.arm64.gprs[0] == 1 && cpu.run.dispatches == 0 && cpu.run.slice_ticks == 6);
            forbidden = {};
        }
    }

    const auto benchmark = [&] {
        constexpr unsigned run_hops = 1'000'000;
        std::array<double, 5> samples;
        for (size_t i = 0; i <= samples.size(); ++i) {
            cpu = make_cpu(first, 2 * run_hops);
            const auto start = std::chrono::steady_clock::now();
            const auto exit = InvokeJitTestUnit(dbt.get(), &cpu, first, 0);
            const auto elapsed = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - start).count();
            CHECK(exit == first && cpu.arm64.gprs[0] == run_hops);
            CHECK(cpu.run.dispatches == run_hops && cpu.run.slice_ticks == 0);
            if (i) samples[i - 1] = elapsed;
        }
        std::ranges::sort(samples);
        return samples[samples.size() / 2];
    };

    WasmCompileScratch scratch;
    unsigned slot = 0;
    for (const auto pc : {first, second}) {
        WasmCodeRegion code;
        OK(PinForegroundWasmCode(*dbt, pc, code));
        const auto bytes = CompileForegroundWasm(*dbt, pc, code, TestMemoryIsShared(), scratch, false);
        CHECK(!bytes.empty() && InstallDispatcherOnlyUnit(dbt.get(), ++slot, bytes.data(), bytes.size()));
    }
    const auto before = benchmark();
    for (unsigned i = 1; i <= slot; ++i) CHECK(InstallDispatcherOnlyUnit(dbt.get(), i, nullptr, 0));
    const auto after = benchmark();
    std::cout << (indirect ? "Mixed direct/indirect" : "Constant-target")
              << " chain, 1,000,000 entries (median of five) "
              << before << " ms through dispatcher, " << after << " ms with tail calls\n";
}

void TestThumbUnitChaining() {
    using namespace wa::dbt;
    constexpr uint32_t first = 0x200000, second = 0x220000;
    const auto first_key = swift::runtime::arm32::Location::Make(first, true).Key();
    const auto second_key = swift::runtime::arm32::Location::Make(second, true).Key();
    Mmu mmu(wa_softmmu_create(nullptr, nullptr), wa_softmmu_destroy);
    Dbt dbt(wa_dbt_create(WA_ARCH_ARM32, mmu.get()), wa_dbt_destroy);
    CHECK(mmu && dbt);
    // adds r0, #1; bx r1/r2
    MapJitCode(mmu.get(), first, std::array<uint16_t, 2>{0x3001, 0x4708});
    MapJitCode(mmu.get(), second, std::array<uint16_t, 2>{0x3001, 0x4710});
    auto& jit = *(dbt->wasm_jit = std::make_unique<WasmJit>(*dbt));
    WarmJitUnit(jit, first_key);
    WarmJitUnit(jit, second_key);
    GuestCpu cpu;
    cpu.arm32 = {};
    cpu.arm32.pc = first_key;
    cpu.arm32.r[1] = second | 1;
    cpu.arm32.r[2] = first | 1;
    wa::softmmu::CpuAccess memory(mmu.get());
    const auto result = jit.Run(cpu, first_key, 8192, memory, nullptr);
    CHECK(result.status == WA_OK && result.entries == 4096 && result.ticks == 8192);
    CHECK(result.exit == first_key && cpu.arm32.pc == first_key && cpu.arm32.r[0] == 4096);
}

void TestUnitGrowthAndInvalidation() {
    using namespace wa::dbt;
    constexpr uint64_t first = 0x212124, target = 0x214804, collision = 0x217774;
    constexpr unsigned mask = 2047;
    static_assert((JitDispatchHash(first) & mask) == mask &&
                  (JitDispatchHash(target) & mask) == mask &&
                  (JitDispatchHash(collision) & mask) == mask);
    constexpr uint32_t ret = 0xd65f03c0u;
    Mmu mmu(wa_softmmu_create(nullptr, nullptr), wa_softmmu_destroy);
    Dbt dbt(wa_dbt_create(WA_ARCH_ARM64, mmu.get()), wa_dbt_destroy);
    CHECK(mmu && dbt);
    MapJitCode(mmu.get(), first, Arm64Branch(first, target));
    MapJitCode(mmu.get(), target, std::array{0x528000e0u, ret}); // mov w0, #7; ret
    MapJitCode(mmu.get(), collision, std::array{0x52800120u, ret}); // mov w0, #9; ret
    constexpr uint64_t pool = 0x300000;
    constexpr unsigned unit_count = 640;
    std::array<uint32_t, 2 * unit_count> functions;
    for (unsigned i = 0; i < unit_count; ++i) {
        functions[2 * i] = 0x52800000u | (i << 5); // mov w0, #i
        functions[2 * i + 1] = ret;
    }
    const auto size = (sizeof(functions) + WA_PAGE_SIZE - 1) & ~(WA_PAGE_SIZE - 1);
    OK(wa_softmmu_map_anon(mmu.get(), pool, size, kCodeRWX));
    Write(mmu.get(), pool, functions);
    OK(wa::softmmu::Protect(mmu.get(), pool, size, kCodeRX));
    auto& jit = *(dbt->wasm_jit = std::make_unique<WasmJit>(*dbt));
    WarmJitUnit(jit, target);
    WarmJitUnit(jit, first);
    CHECK(Call(dbt.get(), first) == 7);
    for (unsigned i = 0; i < unit_count; ++i) WarmJitUnit(jit, pool + i * 8);
    WarmJitUnit(jit, collision);
    CHECK(dbt->foreground.jit_units_installed == unit_count + 3);
    CHECK(jit.Ready(first) && jit.Ready(collision) && jit.Ready(target));
    for (unsigned i = 0; i < unit_count; ++i) CHECK(jit.Ready(pool + i * 8));
    CHECK(Call(dbt.get(), collision) == 9);
    CHECK(Call(dbt.get(), first) == 7);
    const auto run = [&] {
        GuestCpu cpu;
        cpu.arm64.pc = first;
        wa::softmmu::CpuAccess memory(mmu.get());
        return jit.Run(cpu, first, 8, memory, nullptr);
    };
    const auto chained = run();
    CHECK(chained.status == WA_OK && chained.entries == 2 && chained.ticks == 3);

    HoldUnitTable(dbt.get());
    const auto page = target & ~uint64_t(WA_PAGE_SIZE - 1);
    OK(wa::softmmu::Protect(mmu.get(), page, WA_PAGE_SIZE, kCodeRWX));
    Write(mmu.get(), target, std::array{0xf9400040u, ret}); // ldr x0, [x2]; ret
    OK(wa::softmmu::Protect(mmu.get(), page, WA_PAGE_SIZE, kCodeRX));
    CHECK(run().entries == 0 && !jit.Ready(first) && !jit.Ready(target) && !jit.Ready(collision));
    CHECK(CheckInvalidatedUnitTable(dbt.get()));
    WarmJitUnit(jit, target);
    WarmJitUnit(jit, first);
    const auto fault = run();
    CHECK(fault.status == WA_ERR_FAULT && fault.entries == 2);
}

void TestPersistentJitCache() {
    constexpr uint64_t pc = 0x200000;
    constexpr uint32_t ret = 0xd65f03c0u;
    std::array<uint32_t, 12> code;
    code.fill(0xd503201fu); // nop
    code[0] = 0x1e6e1000u; // fmov d0, #1.0
    code[1] = 0x1e684000u; // frint32z d0, d0 (numeric callback)
    code[2] = 0x9e660001u; // fmov x1, d0
    code[9] = 0x528000e0u; // mov w0, #7, outside the first 32 bytes
    code[10] = 0x8b010000u; // add x0, x0, x1
    code[11] = ret;
    Mmu mmu(wa_softmmu_create(nullptr, nullptr), wa_softmmu_destroy);
    CHECK(mmu != nullptr);
    MapJitCode(mmu.get(), pc, code);
    SetMockJitCache(0);
    const auto run = [&](uint64_t expected, bool emits, bool early_hit = true) {
        Dbt dbt(wa_dbt_create(WA_ARCH_ARM64, mmu.get()), wa_dbt_destroy);
        CHECK(dbt != nullptr);
        wa::BootProfile profile;
        const wa::BootProfile::Capture capture(profile);
        for (unsigned i = 0; i < (emits || !early_hit ? 256u : 1u); ++i)
            CHECK(Call(dbt.get(), pc) == std::bit_cast<uint64_t>(1.0) + expected);
        const auto stats = DbtStats(dbt.get());
        CHECK(stats.jit_entries > 0 && !stats.jit_compile_failures);
        CHECK(stats.wasm_units_compiled == unsigned(emits));
        CHECK((stats.wasm_bytes_emitted > 0) == emits);
        if (!emits) {
            CHECK(profile.dbt_stats.jit_emit_ms == 0);
            CHECK((wa::dbt::Counters(*dbt).tier0_dispatches == 0) == early_hit);
        }
    };
    run(7, true);
    CHECK(CheckMockJitCache(0, 0, 1));
    {
        Dbt dbt(wa_dbt_create(WA_ARCH_ARM64, mmu.get()), wa_dbt_destroy);
        CHECK(dbt != nullptr);
        auto jit = std::make_unique<wa::dbt::WasmJit>(*dbt);
        CHECK(!jit->Observe(pc + 0x1000, true));
        CHECK(jit->Observe(pc, true));
    }
    run(7, false);
    CHECK(CheckMockJitCache(1, 0, 1));
    SetMockJitCache(1);
    run(7, false);
    CHECK(CheckMockJitCache(2, 0, 1));
    SetMockJitCache(2);
    run(7, true);
    CHECK(CheckMockJitCache(3, 0, 2));
    SetMockJitCache(3);
    run(7, true);
    CHECK(CheckMockJitCache(4, 0, 3));
    SetMockJitCache(0);
    run(7, false);
    CHECK(CheckMockJitCache(5, 0, 3));

    OK(wa::softmmu::Protect(mmu.get(), pc, WA_PAGE_SIZE, kCodeRWX));
    Write(mmu.get(), pc + 9 * sizeof(uint32_t), uint32_t{0x52800120}); // mov w0, #9
    OK(wa::softmmu::Protect(mmu.get(), pc, WA_PAGE_SIZE, kCodeRX));
    run(9, true);
    CHECK(CheckMockJitCache(5, 1, 4));
    run(9, false);
    CHECK(CheckMockJitCache(6, 1, 4));
    SetMockJitCache(-2);
    run(9, false, false);
    CHECK(CheckMockJitCache(7, 1, 4));
    SetMockJitCache(-1);
    std::cout << "Persistent JIT cache passed module and byte hits, corrupt entries, and code changes\n";
}

uint64_t TrapUnit(void*) { __builtin_trap(); }

void TestDispatcherEntry(bool direct) {
    constexpr uint64_t code = 0x200000;
    constexpr uint32_t rwx = WA_PROT_READ | WA_PROT_WRITE | WA_PROT_EXEC;
    constexpr std::array instructions{0x528000e0u, 0xd65f03c0u}; // mov w0, #7; ret
    Mmu mmu(wa_softmmu_create(nullptr, nullptr), wa_softmmu_destroy);
    Dbt dbt(wa_dbt_create(WA_ARCH_ARM64, mmu.get()), wa_dbt_destroy);
    CHECK(mmu && dbt);
    OK(wa_softmmu_map_anon(mmu.get(), code, WA_PAGE_SIZE, rwx));
    Write(mmu.get(), code, instructions);
    Write(mmu.get(), code + 16, instructions);
    OK(wa::softmmu::Protect(mmu.get(), code, WA_PAGE_SIZE, WA_PROT_READ | WA_PROT_EXEC));
    if (!direct) AllowDispatcherTableGrowth(0);
    for (unsigned i = 0; i < 128; ++i) CHECK(Call(dbt.get(), code) == 7);
    if (!direct) AllowDispatcherTableGrowth(1);

    constexpr unsigned chains = 10'000;
    wa::BootProfile profile;
    const auto start = std::chrono::steady_clock::now();
    {
        const wa::BootProfile::Capture capture(profile);
        for (unsigned i = 0; i < chains; ++i) CHECK(Call(dbt.get(), code) == 7);
    }
    const auto elapsed = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - start);
    CHECK(profile.dbt_stats.jit_chains == chains);
    CHECK(profile.dbt_stats.jit_direct_chains == (direct ? chains : 0));
    std::cout << chains << (direct ? " direct dispatcher chains " : " checked dispatcher chains ")
              << elapsed.count() << " ms\n";

    if (!direct) {
        ReplaceFirstJitUnit(dbt.get(), reinterpret_cast<uintptr_t>(TrapUnit));
        uint64_t result = 0;
        STATUS(wa_dbt_call(dbt.get(), code, nullptr, 0, &result), WA_ERR_INTERNAL);
        CHECK(Call(dbt.get(), code + 16) == 7);
    }
}

void TestJitRegionDensity() {
    constexpr uint64_t code = 0x200000;
    constexpr size_t blocks = 48;
    constexpr uint32_t rwx = WA_PROT_READ | WA_PROT_WRITE | WA_PROT_EXEC;
    std::array<uint32_t, blocks * 8 + 3> instructions;
    for (size_t block = 0; block < blocks; ++block) {
        const auto start = block * 8;
        for (unsigned i = 0; i < 7; ++i)
            instructions[start + i] = 0x91000000 | ((i + 1) << 10); // add x0, x0, #i
        const auto branch = start + 7;
        const auto to_ret = instructions.size() - 1 - branch;
        instructions[branch] = 0xb4000000 | (to_ret << 5); // cbz x0, ret
    }
    instructions[blocks * 8] = 0x71000421; // subs w1, w1, #1
    instructions[blocks * 8 + 1] = 0x54000001 | ((0x7ffff - blocks * 8) << 5); // b.ne start
    instructions.back() = 0xd65f03c0;
    Mmu mmu(wa_softmmu_create(nullptr, nullptr), wa_softmmu_destroy);
    Dbt dbt(wa_dbt_create(WA_ARCH_ARM64, mmu.get()), wa_dbt_destroy);
    CHECK(mmu && dbt);
    OK(wa_softmmu_map_anon(mmu.get(), code, WA_PAGE_SIZE, rwx));
    Write(mmu.get(), code, instructions);
    OK(wa::softmmu::Protect(mmu.get(), code, WA_PAGE_SIZE, WA_PROT_READ | WA_PROT_EXEC));
    const auto run = [&](wa::BootProfile& profile, uint32_t rounds) {
        const auto start = std::chrono::steady_clock::now();
        const wa::BootProfile::Capture capture(profile);
        CHECK(Call(dbt.get(), code, {1, rounds}) == 1 + rounds * blocks * 28);
        return std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - start).count();
    };
    wa::BootProfile cold, hot;
    const auto warmup = run(cold, 128);
    const auto elapsed = run(hot, 10'000);
    const auto& compiled = cold.dbt_stats;
    CHECK(compiled.wasm_units_compiled > 0 && compiled.jit_compile_failures == 0);
    std::cout << "JIT region warmup " << warmup << " ms, " << compiled.wasm_units_compiled << " units, "
              << compiled.wasm_bytes_emitted << " Wasm bytes, " << compiled.jit_emit_ms << " ms emission, "
              << compiled.jit_install_ms << " ms install, " << compiled.tier0_insns << " Tier-0 instructions. "
              << "Hot " << elapsed << " ms, " << hot.dbt_stats.jit_entries << " entries, "
              << hot.dbt_stats.tier0_insns << " Tier-0 instructions\n";
    CHECK(hot.dbt_stats.tier0_insns < 4'000 && hot.dbt_stats.jit_entries > 0);
}

void TestArm64ConditionalCompare() {
    constexpr uint64_t code = 0x200000;
    constexpr std::array<std::pair<uint64_t, uint64_t>, 9> operands{{
        {0, 0}, {0, 1}, {7, 7}, {UINT64_MAX, 1},
        {0x80000000, 1}, {0x7fffffff, 1}, {0x8000000000000000, 1}, {0x7fffffffffffffff, 1},
        {0x100000007, 0x200000001},
    }};
    const auto condition_passed = [](unsigned flags, unsigned condition) {
        const bool n = flags & 8, z = flags & 4, c = flags & 2, v = flags & 1;
        const std::array conditions{z, !z, c, !c, n, !n, v, !v, c && !z, !c || z,
                                     n == v, n != v, !z && n == v, z || n != v, true, true};
        return conditions[condition];
    };
    const auto arithmetic_flags = [](uint64_t left, uint64_t right, bool wide, bool subtract) {
        const auto mask = wide ? UINT64_MAX : uint64_t{UINT32_MAX};
        const uint64_t sign = wide ? uint64_t{1} << 63 : uint64_t{1} << 31;
        left &= mask;
        right &= mask;
        const auto result = (subtract ? left - right : left + right) & mask;
        const bool carry = subtract ? left >= right : result < left;
        const auto opposite_sign = left ^ right;
        const auto overflow = (subtract ? opposite_sign : ~opposite_sign) & (left ^ result) & sign;
        return ((result & sign) ? 8u : 0u) | (result == 0 ? 4u : 0u) |
               (carry ? 2u : 0u) | (overflow ? 1u : 0u);
    };
    struct Case {
        unsigned condition, fallback;
        bool wide, subtract, immediate;
    };
    std::array<Case, 8 * 16> cases;
    using Function = std::array<uint32_t, 4>;
    std::array<Function, cases.size()> instructions;
    size_t index = 0;
    for (bool wide : {false, true}) {
        for (bool subtract : {false, true}) {
            for (bool immediate : {false, true}) {
                for (unsigned condition = 0; condition < 16; ++condition) {
                    const unsigned fallback = condition ^ 0xb;
                    const auto instruction = 0x3a400000u | (uint32_t(wide) << 31) |
                        (uint32_t(subtract) << 30) | (immediate ? 0x70800u : 0x10000u) |
                        (condition << 12) | fallback;
                    // msr nzcv, x2; ccmp/ccmn; mrs x0, nzcv; ret
                    instructions[index] = {0xd51b4202u, instruction, 0xd53b4200u, 0xd65f03c0u};
                    cases[index++] = {condition, fallback, wide, subtract, immediate};
                }
            }
        }
    }
    Mmu mmu(wa_softmmu_create(nullptr, nullptr), wa_softmmu_destroy);
    Dbt dbt(wa_dbt_create(WA_ARCH_ARM64, mmu.get()), wa_dbt_destroy);
    CHECK(mmu && dbt);
    MapJitCode(mmu.get(), code, instructions);
    auto& jit = *(dbt->wasm_jit = std::make_unique<wa::dbt::WasmJit>(*dbt));
    for (size_t i = 0; i < cases.size(); ++i)
        WarmJitUnit(jit, code + i * sizeof(Function));
    const auto before = DbtStats(dbt.get());
    for (size_t i = 0; i < cases.size(); ++i) {
        const auto& test = cases[i];
        for (unsigned flags = 0; flags < 16; ++flags) {
            for (const auto& [left, right] : operands) {
                const auto expected = condition_passed(flags, test.condition)
                    ? arithmetic_flags(left, test.immediate ? 7 : right, test.wide, test.subtract)
                    : test.fallback;
                CHECK(Call(dbt.get(), code + i * sizeof(Function), {left, right, uint64_t(flags) << 28}) ==
                      uint64_t(expected) << 28);
            }
        }
    }
    const auto after = DbtStats(dbt.get());
    CHECK(after.jit_entries - before.jit_entries == cases.size() * 16 * operands.size());
    CHECK(after.tier0_insns == before.tier0_insns);
    std::cout << "ARM64 CCMP/CCMN " << after.jit_entries - before.jit_entries
              << " NZCV vectors executed entirely in Wasm JIT\n";
}

void TestArm64ByteScan() {
    constexpr uint64_t code = 0x200000, data = 0x400000, start = data + WA_PAGE_SIZE - 128;
    constexpr std::array instructions{
        0xaa1f03e2u, // mov x2, xzr
        0xeb01005fu, // cmp x2, x1
        0x540000e2u, // b.hs done
        0x38626803u, // ldrb w3, [x0, x2]
        0x7100347fu, // cmp w3, #13
        0x7a4a9860u, // ccmp w3, #10, #0, ls
        0x54000060u, // b.eq done
        0x91000442u, // add x2, x2, #1
        0x17fffff9u, // b back to loop
        0xaa0203e0u, // mov x0, x2
        0xd65f03c0u, // ret
    };
    Mmu mmu(wa_softmmu_create(nullptr, nullptr), wa_softmmu_destroy);
    Dbt dbt(wa_dbt_create(WA_ARCH_ARM64, mmu.get()), wa_dbt_destroy);
    CHECK(mmu && dbt);
    MapJitCode(mmu.get(), code, instructions);
    OK(wa_softmmu_map_anon(mmu.get(), data, 2 * WA_PAGE_SIZE, WA_PROT_READ | WA_PROT_WRITE));
    std::array<uint8_t, 512> bytes;
    bytes.fill('A');
    bytes[11] = '\r';
    bytes[383] = '\n';
    Write(mmu.get(), start, bytes);
    auto& jit = *(dbt->wasm_jit = std::make_unique<wa::dbt::WasmJit>(*dbt));
    WarmJitUnit(jit, code);
    const auto before = DbtStats(dbt.get());
    CHECK(Call(dbt.get(), code, {start, bytes.size()}) == 383);
    CHECK(Call(dbt.get(), code, {start, 333}) == 333);
    const auto after = DbtStats(dbt.get());
    CHECK(after.jit_entries - before.jit_entries == 2);
    CHECK(after.tier0_insns == before.tier0_insns);
}

void TestDeadlineJitHeat() {
    constexpr uint64_t code = 0x200000;
    constexpr uint32_t ret = 0xd65f03c0u;
    Mmu mmu(wa_softmmu_create(nullptr, nullptr), wa_softmmu_destroy);
    Dbt dbt(wa_dbt_create(WA_ARCH_ARM64, mmu.get()), wa_dbt_destroy);
    CHECK(mmu && dbt);
    MapJitCode(mmu.get(), code, std::array{ret, ret, ret, ret});
    auto& jit = *(dbt->wasm_jit = std::make_unique<wa::dbt::WasmJit>(*dbt));
    const auto heat = [&](uint64_t pc, bool deadline_worker = false, bool reactor_worker = false) {
        for (unsigned hit = 1; hit <= 254; ++hit)
            if (jit.Observe(pc, deadline_worker, reactor_worker)) return hit;
        CHECK(false);
        return 0u;
    };
    const auto normal = heat(code);
    const auto urgent = heat(code + 4, true);
    CHECK(urgent == std::min(4 * normal, 254u));
    CHECK(heat(code + 12, true, true) == std::min(16 * normal, 254u));
    CHECK(jit.Prepare(code + 12));
    CHECK(jit.Prepare(code + 4));
    CHECK(jit.Observe(code + 4, true) && jit.Ready(code + 4));
    for (unsigned i = 0; i < normal; ++i)
        CHECK(jit.Observe(code + 8, true) == (i + 1 == urgent));
    CHECK(jit.Observe(code + 8));
    CHECK(jit.Prepare(code + 8));
}

void TestForegroundLse() {
    constexpr uint64_t code = 0x200000, data = 0x400000;
    constexpr uint64_t load = code + 0x400, cas_pair = code + 0x420, exclusive = code + 0x440;
    constexpr uint32_t rw = WA_PROT_READ | WA_PROT_WRITE;
    constexpr uint32_t rx = WA_PROT_READ | WA_PROT_EXEC;
    constexpr uint32_t ret = 0xd65f03c0u;
    struct Operation {
        uint32_t word;
        uint64_t operand;
    };
    constexpr std::array operations{
        Operation{0xf8210004, 7},    // LDADD
        Operation{0xf8218004, 5},    // SWP
        Operation{0xc8a17c02, 0},    // CAS
        Operation{0xf8213004, 0x42}, // LDSET
        Operation{0xf8211004, 0x14}, // LDCLR
        Operation{0xf8212004, 0x19}, // LDEOR
        Operation{0xf8215004, 0x42}, // LDSMIN
        Operation{0xf8214004, 0x42}, // LDSMAX
        Operation{0xf8217004, 0x42}, // LDUMIN
        Operation{0xf8216004, 0x42}, // LDUMAX
    };
    Mmu mmu(wa_softmmu_create(nullptr, nullptr), wa_softmmu_destroy);
    Dbt dbt(wa_dbt_create(WA_ARCH_ARM64, mmu.get()), wa_dbt_destroy);
    CHECK(mmu && dbt);
    OK(wa_softmmu_map_anon(mmu.get(), code, WA_PAGE_SIZE, rw | rx));
    OK(wa_softmmu_map_anon(mmu.get(), data, 2 * WA_PAGE_SIZE, rw));
    OK(wa_softmmu_map_guard(mmu.get(), data + 2 * WA_PAGE_SIZE, WA_PAGE_SIZE));
    Write(mmu.get(), load, std::array{0xf9400000u, ret}); // ldr x0, [x0]
    Write(mmu.get(), cas_pair, std::array{0x48227c04u, 0xaa0203e0u, ret}); // casp x2, x3, x4, x5, [x0]
    Write(mmu.get(), exclusive, std::array{0xc85f7c05u, 0xf8218064u, 0xc8067c02u, 0x2a0603e0u, ret});
    const auto entry = [&](unsigned size, size_t index) {
        return code + (size * operations.size() + index) * 16;
    };
    for (unsigned size = 0; size < 4; ++size) {
        for (size_t i = 0; i < operations.size(); ++i) {
            const auto op = (operations[i].word & 0x3fffffffu) | (size << 30);
            Write(mmu.get(), entry(size, i), std::array{op, i == 2 ? 0xaa0103e0u : 0xaa0403e0u, ret});
        }
    }
    OK(wa::softmmu::Protect(mmu.get(), code, WA_PAGE_SIZE, rx));
    Write(mmu.get(), data, uint64_t{0});
    for (unsigned i = 0; i < 128; ++i) CHECK(Call(dbt.get(), load, {data}) == 0);

    wa::BootProfile hot;
    for (unsigned size = 0; size < 4; ++size) {
        const auto bits = 8u << size;
        const auto mask = UINT64_MAX >> (64 - bits);
        const auto initial = (uint64_t{1} << (bits - 1)) | 0x15;
        const auto upper = uint64_t{0xfedcba9876543210} & ~mask;
        constexpr uint64_t desired = 73;
        const std::array expected{initial + 7, uint64_t{5}, desired, initial | 0x42, initial & ~uint64_t{0x14},
                                  initial ^ 0x19, initial, uint64_t{0x42}, uint64_t{0x42}, initial};
        for (size_t i = 0; i < operations.size(); ++i) {
            const auto operand = i == 2 ? initial : operations[i].operand;
            const auto verify = [&] {
                Write(mmu.get(), data, upper | initial);
                CHECK(Call(dbt.get(), entry(size, i), {data, operand, desired}) == initial);
                CHECK(Read<uint64_t>(mmu.get(), data) == (upper | expected[i]));
            };
            for (unsigned j = 0; j < 96; ++j) verify();
            const wa::BootProfile::Capture capture(hot);
            verify();
            if (i == 2) {
                CHECK(Call(dbt.get(), entry(size, i), {data, desired - 1, 9}) == desired);
                CHECK(Read<uint64_t>(mmu.get(), data) == (upper | desired));
            }
        }
    }
    CHECK(hot.dbt_stats.jit_entries == 44 && hot.dbt_stats.jit_direct_chains == 44);
    CHECK(hot.dbt_stats.jit_atomic_fallbacks == 0 && hot.dbt_stats.tier0_insns == 0);
    std::cout << "ARM64 LSE " << hot.dbt_stats.jit_entries << " resident JIT runs, "
              << hot.dbt_stats.jit_atomic_fallbacks << " atomic fallbacks\n";

    const auto ldadd = entry(3, 0);
    const auto check_fallback = [&](uint64_t address, int32_t status, uint64_t expected) {
        wa::BootProfile profile;
        {
            const wa::BootProfile::Capture capture(profile);
            const uint64_t args[]{address, 7};
            uint64_t result{};
            STATUS(wa_dbt_call(dbt.get(), ldadd, args, std::size(args), &result), status);
            if (status == WA_OK) CHECK(result == expected);
        }
        CHECK(profile.dbt_stats.jit_direct_chains >= 1 && profile.dbt_stats.jit_atomic_fallbacks == 1);
    };
    const auto cold = data + WA_PAGE_SIZE;
    Write(mmu.get(), cold, uint64_t{17});
    check_fallback(cold, WA_OK, 17);
    CHECK(Read<uint64_t>(mmu.get(), cold) == 24);
    wa::BootProfile warmed;
    {
        const wa::BootProfile::Capture capture(warmed);
        CHECK(Call(dbt.get(), ldadd, {cold, 7}) == 24);
    }
    CHECK(warmed.dbt_stats.jit_direct_chains == 1 && warmed.dbt_stats.jit_atomic_fallbacks == 0);
    CHECK(Read<uint64_t>(mmu.get(), cold) == 31);
    Write(mmu.get(), data, uint64_t{31});
    check_fallback(data + 1, WA_ERR_FAULT, 0);
    CHECK(Read<uint64_t>(mmu.get(), data) == 31);
    OK(wa::softmmu::Protect(mmu.get(), data, WA_PAGE_SIZE, WA_PROT_READ));
    check_fallback(data, WA_ERR_FAULT, 0);
    CHECK(Read<uint64_t>(mmu.get(), data) == 31);
    check_fallback(cold + WA_PAGE_SIZE, WA_ERR_FAULT, 0);
    uint64_t high = wa::softmmu::kAddressLimit + data;
    OK(wa::softmmu::MapSparse(mmu.get(), high, WA_PAGE_SIZE, rw, wa::softmmu::Placement::Fixed));
    Write(mmu.get(), high, uint64_t{21});
    check_fallback(high, WA_OK, 21);
    CHECK(Read<uint64_t>(mmu.get(), high) == 28 && Read<uint64_t>(mmu.get(), data) == 31);

    OK(wa::softmmu::Protect(mmu.get(), data, WA_PAGE_SIZE, rw));
    Call(dbt.get(), load, {data});
    Write(mmu.get(), data + 8, uint64_t{41});
    for (unsigned i = 0; i < 96; ++i) {
        Write(mmu.get(), data, uint64_t{31});
        CHECK(Call(dbt.get(), exclusive, {data, 9, 7, data + 8}) == 1);
        CHECK(Read<uint64_t>(mmu.get(), data) == 31 && Read<uint64_t>(mmu.get(), data + 8) == 9);
        CHECK(Call(dbt.get(), cas_pair, {data, 0, 31, 9, 51, 61}) == 31);
        CHECK(Read<uint64_t>(mmu.get(), data) == 51 && Read<uint64_t>(mmu.get(), data + 8) == 61);
    }
    wa::BootProfile pair;
    {
        const wa::BootProfile::Capture capture(pair);
        CHECK(Call(dbt.get(), cas_pair, {data, 0, 51, 61, 31, 41}) == 51);
    }
    CHECK(pair.dbt_stats.jit_atomic_fallbacks == 1);
}

void TestForegroundJitMemory() {
    namespace softmmu = wa::softmmu;
    constexpr uint64_t code = 0x00200000;
    constexpr uint64_t pc = code + WA_PAGE_SIZE - 4;
    constexpr uint64_t grouped_pc = code + WA_PAGE_SIZE + 128;
    constexpr uint64_t source = 0x00400000;
    constexpr uint64_t dest = 0x00500000;
    constexpr uint32_t rw = WA_PROT_READ | WA_PROT_WRITE;
    constexpr uint32_t rx = WA_PROT_READ | WA_PROT_EXEC;
    std::array instructions{
        0x3dc00000u, // ldr q0, [x0]
        0x3d800020u, // str q0, [x1]
        0x71000442u, // subs w2, w2, #1
        0x54ffffa1u, // b.ne to the load on the previous page
        0xf9400020u, // ldr x0, [x1]
        0xd65f03c0u, // ret
    };
    constexpr std::array paired{
        0xa9401003u, // ldp x3, x4, [x0]
        0xa9001023u, // stp x3, x4, [x1]
        0x71000442u, // subs w2, w2, #1
        0x54ffffa1u, // b.ne to ldp
        0xf9400020u, // ldr x0, [x1]
        0xd65f03c0u, // ret
    };
    BackingFile file{.bytes = std::vector<uint8_t>(WA_PAGE_SIZE), .file_id = 27};
    Mmu mmu(wa_softmmu_create(BackingFile::Read, &file), wa_softmmu_destroy);
    Mmu clone(wa_softmmu_create(nullptr, nullptr), wa_softmmu_destroy);
    CHECK(mmu && clone);
    Dbt dbt(wa_dbt_create(WA_ARCH_ARM64, mmu.get()), wa_dbt_destroy);
    CHECK(dbt != nullptr);
    const auto map_code = [&] {
        OK(wa_softmmu_map_anon(mmu.get(), code, 2 * WA_PAGE_SIZE, rw | rx));
        Write(mmu.get(), pc, instructions);
        Write(mmu.get(), grouped_pc, paired);
        OK(softmmu::Protect(mmu.get(), code, 2 * WA_PAGE_SIZE, rx));
    };
    map_code();
    OK(wa_softmmu_map_anon(mmu.get(), source, WA_PAGE_SIZE, rw));
    OK(wa_softmmu_map_file_lazy(mmu.get(), dest, WA_PAGE_SIZE, rw, file.file_id,
                               0, WA_PAGE_SIZE, 1));
    OK(wa_softmmu_clone_shared_mappings(clone.get(), mmu.get()));
    using Vector128 = std::array<uint64_t, 2>;
    constexpr Vector128 value{0xfedcba9876543210, 0x1234567890abcdef};
    Write(mmu.get(), source + 3, value);
    CHECK(Call(dbt.get(), pc, {source + 3, dest + 7, 1024}) == value[0]);
    const auto warm = DbtStats(dbt.get());
    CHECK(warm.wasm_units_compiled > 0 && warm.jit_entries > 0 && warm.tier0_insns < 512);
    CHECK(MemoryStats(mmu.get()).cow_faults == 1);
    CHECK(Read<uint64_t>(clone.get(), dest + 7) == 0);
    CHECK(Read<Vector128>(mmu.get(), dest + 7) == value);

    // Warm translations must honor protection changes and replacement.
    const auto fault = [&](uint64_t read, uint64_t write) {
        const uint64_t args[]{read, write, 1};
        uint64_t result{};
        wa::BootProfile profile;
        {
            const wa::BootProfile::Capture capture(profile);
            STATUS(wa_dbt_call(dbt.get(), pc, args, 3, &result), WA_ERR_FAULT);
        }
        CHECK(profile.dbt_stats.jit_direct_chains == 1);
    };
    OK(softmmu::Protect(mmu.get(), dest, WA_PAGE_SIZE, WA_PROT_READ));
    fault(source + 3, dest + 7);
    OK(softmmu::Protect(mmu.get(), dest, WA_PAGE_SIZE, rw));
    constexpr auto crossing = dest + WA_PAGE_SIZE - 8;
    Write(mmu.get(), crossing, uint64_t{12345});
    OK(wa_softmmu_map_guard(mmu.get(), dest + WA_PAGE_SIZE, WA_PAGE_SIZE));
    fault(source + 3, crossing);
    CHECK(Read<uint64_t>(mmu.get(), crossing) == 12345);
    fault(source + 3 + softmmu::kAddressLimit, dest + 7);
    uint64_t high = softmmu::kAddressLimit + source;
    OK(softmmu::MapSparse(mmu.get(), high, WA_PAGE_SIZE, rw, softmmu::Placement::Fixed));
    Write(mmu.get(), high + 3, value);
    CHECK(Call(dbt.get(), pc, {high + 3, dest + 7, 1}) == value[0]);
    CHECK(DbtStats(dbt.get()).jit_entries > warm.jit_entries);

    CHECK(Call(dbt.get(), grouped_pc, {source + 3, dest + 7, 1024}) == value[0]);
    const auto grouped = DbtStats(dbt.get());
    constexpr Vector128 high_value{0x456789abcdef0123, 0x56789abcdef01234};
    Write(mmu.get(), high + 3, high_value);
    CHECK(Call(dbt.get(), grouped_pc, {high + 3, dest + 7, 1}) == high_value[0]);
    CHECK(Read<Vector128>(mmu.get(), dest + 7) == high_value);
    CHECK(DbtStats(dbt.get()).jit_entries > grouped.jit_entries);

    softmmu::Unmap(mmu.get(), code, 2 * WA_PAGE_SIZE);
    instructions[4] = 0x528000e0u; // mov w0, #7
    map_code();
    CHECK(Call(dbt.get(), pc, {source + 3, dest + 7, 1}) == 7);
}
#endif

#ifdef WA_TEST_NATIVE_WORKERS
void TestMountedFileReopen() {
    auto* temporary = std::tmpfile();
    CHECK(temporary != nullptr);
    std::shared_ptr<std::FILE> backing(temporary, std::fclose);
    const int source = fileno(temporary);
    CHECK(write(source, "APK", 3) == 3);
    const wa::dbt::GuestMountedFile file{
        .size = 3, .read = wa::dbt::MountedHostFile{std::move(backing), 3},
    };
    CHECK(wa::dbt::OpenMountedFile(file, O_RDWR) == -1 && errno == EROFS);
    const int first = wa::dbt::OpenMountedFile(file, O_RDONLY);
    const int second = wa::dbt::OpenMountedFile(file, O_RDONLY);
    CHECK(first >= 0 && second >= 0);
    struct stat original{}, reopened{};
    CHECK(fstat(source, &original) == 0 && fstat(first, &reopened) == 0);
    CHECK(original.st_ino == reopened.st_ino && original.st_size == reopened.st_size);
    char byte;
    CHECK(read(first, &byte, 1) == 1 && byte == 'A');
    CHECK(read(first, &byte, 1) == 1 && byte == 'P');
    CHECK(read(second, &byte, 1) == 1 && byte == 'A');
    CHECK(lseek(source, 0, SEEK_CUR) == 3);
    CHECK(close(first) == 0 && close(second) == 0);
}

#ifdef WA_GUEST_BORINGSSL
void TestGuestDigestFallback(wa_dbt& dbt, const std::function<void()>& drive_pool) {
    using namespace wa::dbt;
    using namespace std::chrono_literals;
    constexpr uint64_t original = 0x00200000, caller = original + 64;
    OK(wa_softmmu_map_anon(dbt.mmu, original, WA_PAGE_SIZE, WA_PROT_READ | WA_PROT_WRITE | WA_PROT_EXEC));
    // Model a guest digest that needs more than the synchronous call budget.
    Write(dbt.mmu, original, std::array{
        0x52a00c03u, // mov w3, #0x600000
        0x71000463u, // 1: subs w3, w3, #1
        0x54ffffe1u, // b.ne 1b
        0xaa0203e0u, // mov x0, x2
        0xd65f03c0u, // ret
    });
    Write(dbt.mmu, caller, std::array{
        0xf81f0ffeu, // str x30, [sp, #-16]!
        0xaa0003f0u, // mov x16, x0
        0xd2a00041u, // mov x1, #0x20000, above the native one-shot digest limit
        0xd2800522u, // mov x2, #41
        0xd63f0200u, // blr x16
        0xf84107feu, // ldr x30, [sp], #16
        0x91000400u, // add x0, x0, #1
        0xd65f03c0u, // ret
    });
    auto& provider = dbt.images.emplace_back();
    provider.soname = kGuestCryptoLibrary;
    provider.exports.emplace("MD5", original);
    const auto accelerated = [&] {
        wa::softmmu::CpuAccess memory(dbt.mmu);
        return AccelerateCryptoRelocation(dbt, memory, {}, provider, "MD5", original, true);
    }();
    CHECK(accelerated != original);

    const auto id = Call(&dbt, Find(&dbt, "wa_native_worker_start"), {caller, accelerated});
    CHECK(id);
    const auto& thread = dbt.bionic->threads.at(id);
    const auto limit = Clock::now() + 5s;
    while (!thread.exited && Clock::now() < limit) {
        drive_pool();
        RunReadyWorker(dbt, WorkerSelection::Any, true, limit);
    }
    CHECK(thread.exited);
    OK(thread.status);
    CHECK(thread.result == 42);
    CHECK(NativeWorkerTelemetry(dbt).find("crypto:") == std::string::npos);
}

void TestGuestPbkdf2() {
    Mmu mmu(wa_softmmu_create(nullptr, nullptr), wa_softmmu_destroy);
    Dbt dbt(wa_dbt_create(WA_ARCH_ARM64, mmu.get()), wa_dbt_destroy);
    CHECK(mmu && dbt);
    constexpr uint64_t code = 0x00200000, original = code, digest_type = code + 8;
    constexpr uint64_t data = code + WA_PAGE_SIZE;
    OK(wa_softmmu_map_anon(mmu.get(), code, WA_PAGE_SIZE, WA_PROT_READ | WA_PROT_WRITE | WA_PROT_EXEC));
    OK(wa_softmmu_map_anon(mmu.get(), data, WA_PAGE_SIZE, WA_PROT_READ | WA_PROT_WRITE));
    // Native fallback returns a sentinel. The EVP getter reads the digest's NID.
    Write(mmu.get(), code, std::array{0x528000e0u, 0xd65f03c0u, 0xb9400000u, 0xd65f03c0u});
    auto& provider = dbt->images.emplace_back();
    provider.soname = "libttcrypto.so";
    provider.exports.emplace("PKCS5_PBKDF2_HMAC", original);
    provider.exports.emplace("EVP_MD_type", digest_type);
    const wa::dbt::ImportScope imports{{provider.soname, {&provider}}};
    const auto entry = wa::dbt::AcceleratePbkdf2Import(*dbt, imports, "PKCS5_PBKDF2_HMAC", original);
    CHECK(entry != original);

    constexpr uint64_t password = data, salt = data + 16, digest = data + 32, key = data + 64;
    OK(wa_softmmu_write(mmu.get(), password, "password", 8));
    OK(wa_softmmu_write(mmu.get(), salt, "salt", 4));
    Write(mmu.get(), digest, uint32_t{64}); // SHA-1 on the BoringSSL ABI.
    // RFC 6070, vector 1.
    using Key = std::array<uint8_t, 20>;
    constexpr Key expected{
        0x0c, 0x60, 0xc8, 0x0f, 0x96, 0x1f, 0x0e, 0x71, 0xf3, 0xa9,
        0xb5, 0x24, 0xaf, 0x60, 0x12, 0x06, 0x2f, 0xe0, 0x37, 0xa6,
    };
    const wa_guest_call_frame_t frame{.gpr = {password, 8, salt, 4, 1, digest, expected.size(), key}};
    wa_guest_call_result_t result{};
    OK(wa_dbt_call_abi(dbt.get(), entry, &frame, &result));
    CHECK(result.gpr[0] == 1 && Read<Key>(mmu.get(), key) == expected);

    Write(mmu.get(), digest, uint32_t{0});
    OK(wa_dbt_call_abi(dbt.get(), entry, &frame, &result));
    CHECK(result.gpr[0] == 7 && Read<Key>(mmu.get(), key) == expected);
}
#endif

void TestUrgentForegroundTurns(wa_dbt& dbt, const std::function<void()>& drive_pool) {
    using namespace wa::dbt;
    using namespace std::chrono_literals;
    const auto spawn = Find(&dbt, "wa_native_worker_start");
    const auto run = Find(&dbt, "wa_native_worker_run");
    const auto callback = +[](wa_host_call_ctx_t* ctx, void*) -> int32_t {
        ctx->ret0 = 1;
        return WA_OK;
    };
    uint64_t stub = 0;
    OK(RegisterHost(dbt, "", "wa_test_urgent_callback", callback, nullptr, false, &stub));
    const auto ordinary = Call(&dbt, spawn, {run, stub});
    std::array<uint64_t, 4> urgent{};
    for (auto& id : urgent) id = Call(&dbt, spawn, {run, stub});
    drive_pool();
    const auto foreground = [&](uint64_t id) {
        return dbt.bionic->threads.at(id).queue == GuestThread::Queue::Foreground;
    };
    CHECK(foreground(ordinary));
    CHECK(std::ranges::all_of(urgent, foreground));

    // An I/O-only turn must be able to service a fourth ready socket callback
    // even while a regular foreground callback is waiting for a general turn.
    for (size_t i = 0; i < urgent.size(); ++i) {
        const auto now = Clock::now();
        for (auto id : urgent) dbt.bionic->threads.at(id).last_socket_read = now;
        CHECK(dbt.native_workers->RunForeground(WorkerSelection::Io, true, now + 1s));
    }
    CHECK(std::ranges::none_of(urgent, foreground));
    CHECK(foreground(ordinary));

    const auto playback = Call(&dbt, spawn, {run, stub});
    const auto verifier = Call(&dbt, spawn, {run, stub});
    const auto checkpoint_verifier = Call(&dbt, spawn, {run, stub});
    drive_pool();
    CHECK(foreground(playback) && foreground(verifier) && foreground(checkpoint_verifier));

    // A playback handoff is already queued when a socket consumer starts
    // waiting for a certificate verification callback.
    auto& pool = *dbt.native_workers;
    const auto deadline = Clock::now() + 1200ms;
    const auto browser_network = dbt.bionic->browser_network;
    const auto epoll = wa_kern_fd_table_epoll_create(dbt.bionic->fds.get(), 0);
    CHECK(epoll >= 0);
    auto poller = wa::fd::get(dbt.bionic->fds.get(), epoll);
    CHECK(poller != nullptr);
    dbt.bionic->browser_network = true;
    {
        std::lock_guard lock(dbt.scheduler_mutex);
        auto& audio = dbt.bionic->threads.at(playback);
        audio.name = "AudioTrack";
        audio.notification_deadline = deadline;
        for (const auto id : {verifier, checkpoint_verifier}) {
            auto& reactor = dbt.bionic->threads.at(id);
            reactor.epoll_wait_set = poller;
            reactor.last_epoll_activity = Clock::now() - 2s;
        }
        GuestThread waiter;
        waiter.wait = {WaitKind::Cond, 0, deadline};
        waiter.socket_read_since_condition = true;
        pool.Arm(waiter);
        CHECK(dbt.bionic->threads.at(verifier).notification_deadline == deadline);
    }
    // The ordinary callback is due a turn after the I/O burst. An armed
    // verifier must still run first.
    const bool was_playing = dbt.bionic->media_playing.exchange(true);
    CHECK(pool.RunForeground(WorkerSelection::Any, true, deadline));
    CHECK(!foreground(verifier) && foreground(checkpoint_verifier));
    CHECK(foreground(ordinary) && foreground(playback));

    // A managed checkpoint may enter the verifier, even with playback queued.
    // Native-only turns still leave managed callbacks waiting.
    CHECK(!pool.RunForeground(WorkerSelection::Reactor, false, deadline));
    CHECK(foreground(checkpoint_verifier) && foreground(playback));
    CHECK(pool.RunForeground(WorkerSelection::Reactor, true, deadline));
    CHECK(!foreground(checkpoint_verifier) && foreground(playback));
    CHECK(!pool.RunForeground(WorkerSelection::Reactor, true, deadline));
    CHECK(pool.RunForeground(WorkerSelection::Any, true, deadline));
    CHECK(!foreground(ordinary) && foreground(playback));
    CHECK(pool.RunForeground(WorkerSelection::Io, true, deadline));
    CHECK(!foreground(playback));
    dbt.bionic->media_playing = was_playing;

    const auto early_wake = +[](wa_host_call_ctx_t* ctx, void* context) -> int32_t {
        auto& thread = *CurrentThread(*ctx->dbt);
        if (thread.wait.kind == WaitKind::Io) {
            CHECK(thread.wait.ready);
            thread.wait = {};
            thread.fd_wait.reset();
            ctx->ret0 = 1;
            return WA_OK;
        }
        auto& descriptor = *static_cast<wa::fd::DescriptorPtr*>(context);
        thread.fd_wait = descriptor;
        thread.fd_epoch = descriptor->epoch.load();
        ArmWait(*ctx->dbt, WaitKind::Io, 0, kNoDeadline);
        descriptor->epoch.signal();
        return kThreadParked;
    };
    uint64_t wake_stub = 0;
    OK(RegisterHost(dbt, "", "wa_test_early_socket_wake", early_wake, &poller, false, &wake_stub,
                    false, HostAffinity::WorkerSafe));
    const auto producer = Call(&dbt, spawn, {run, wake_stub});
    drive_pool();
    const auto& resumed = dbt.bionic->threads.at(producer);
    CHECK(resumed.exited && resumed.result == 1 && resumed.notification_deadline == deadline);
    OK(wa_kern_fd_table_close(dbt.bionic->fds.get(), epoll));
    dbt.bionic->browser_network = browser_network;
}

void TestNativeWorkerTimers(const char* fixture) {
    using namespace wa::dbt;
    using namespace std::chrono_literals;
    wa_kern_set_ui_thread(1);
    std::ifstream input(fixture, std::ios::binary);
    CHECK(input.good());
    BackingFile file{.bytes = {std::istreambuf_iterator<char>(input), {}}, .file_id = 42};
    Mmu mmu(wa_softmmu_create(BackingFile::Read, &file), wa_softmmu_destroy);
    Dbt dbt(wa_dbt_create(WA_ARCH_ARM64, mmu.get()), wa_dbt_destroy);
    CHECK(mmu && dbt);
    RoutedSymbol route{WA_ARCH_ARM64, dbt.get(), mmu.get()};
    OK(wa_dbt_register_symbol(dbt.get(), "libwa_virtual.so", "wa_fixture_route", RoutedSymbol::Call, &route));
    uint64_t base = 0;
    OK(wa_dbt_load_elf(dbt.get(), file.file_id, file.bytes.data(), file.bytes.size(), 0x12000000, &base));

    // Drive the turns explicitly so worker 0 initially owns the timer.
    struct ManualPool final : NativeWorkers {
        explicit ManualPool(wa_dbt& dbt) : NativeWorkers(dbt) {
            for (unsigned i = 0; i < 3; ++i) workers_.push_back(std::make_unique<NativeWorker>(*this, i));
        }
        void Shutdown() override { BeginStop(); }
        NativeWorker& Worker(unsigned i) { return *workers_[i]; }
        double Turn(unsigned i) {
            auto& worker = Worker(i);
            const auto limit = Clock::now() + 5s;
            do {
                wa::atomic(worker.work_signal).store(0);
                if (const auto delay = RunBurst(worker); delay != 0) return delay;
            } while (Clock::now() < limit);
            CHECK(false);
            return 0;
        }
    };
    auto workers = std::make_unique<ManualPool>(*dbt);
    auto& pool = *workers;
    dbt->native_workers_initialized = true;
    dbt->native_workers = std::move(workers);
    pool.ObserveKernel();

    const auto spawn = Find(dbt.get(), "wa_native_worker_start");
    const auto sleep = Find(dbt.get(), "wa_native_worker_sleep");
    CHECK(Call(dbt.get(), spawn, {sleep, 10'000}));
    CHECK(pool.Turn(0) > 0);
    CHECK(pool.Turn(1) == -1 && pool.Turn(2) == -1);
    pool.SignalKernelEvent();
    CHECK(wa::atomic(pool.Worker(0).work_signal).load() == 0);

    struct Compute {
        std::atomic<unsigned> worker{UINT32_MAX};
        std::atomic<bool> release{false};
        static int32_t Run(wa_host_call_ctx_t* ctx, void* arg) {
            auto& self = *static_cast<Compute*>(arg);
            const auto* worker = CurrentNativeWorker(*ctx->dbt);
            self.worker.store(worker ? worker->index : UINT32_MAX - 1);
            uint64_t value = 0x913;
            const auto limit = Clock::now() + 5s;
            while (!self.release.load() && Clock::now() < limit) {
                for (unsigned i = 0; i < 4096; ++i) {
                    value ^= value << 13;
                    value ^= value >> 7;
                    value ^= value << 17;
                }
            }
            ctx->ret0 = self.release.load() ? value : 0;
            return WA_OK;
        }
    } compute;
    uint64_t stub = 0;
    OK(RegisterHost(*dbt, "", "wa_test_timer_compute", Compute::Run, &compute, false, &stub,
                    false, HostAffinity::WorkerSafe));
    const auto run = Find(dbt.get(), "wa_native_worker_run");
    for (unsigned peer : {1, 2}) {
        const auto quick = Call(dbt.get(), spawn, {run, Find(dbt.get(), "wa_get_data")});
        CHECK(quick && wa::atomic(pool.Worker(peer).work_signal).load());
        if (peer == 1) CHECK(pool.Turn(2) == -1 && !dbt->bionic->threads.at(quick).exited);
        CHECK(pool.Turn(peer) == -1 && dbt->bionic->threads.at(quick).result == 19);
    }
    const auto busy = Call(dbt.get(), spawn, {run, stub});
    CHECK(busy);
    std::thread owner([&] { pool.Turn(0); });

    const auto limit = Clock::now() + 5s;
    while (compute.worker.load() == UINT32_MAX && Clock::now() < limit)
        emscripten_main_thread_process_queued_calls();
    CHECK(compute.worker.load() == 0);
    const auto peer_signal = wa::atomic(pool.Worker(1).work_signal);
    CHECK(peer_signal.load() == 1);
    CHECK(pool.Turn(1) > 1000);

    // Worker 2 installs a nearer deadline while the original owner is still
    // executing. The new owner must rearm and resume the sleeper on time.
    const auto sleeper = Call(dbt.get(), spawn, {sleep, 200});
    CHECK(sleeper && pool.Turn(2) == -1);
    CHECK(peer_signal.load() == 1);
    const auto delay = pool.Turn(1);
    CHECK(delay > 0 && delay <= 200);
    std::this_thread::sleep_for(std::chrono::duration<double, std::milli>(delay));
    CHECK(pool.Turn(1) == -1);
    CHECK(pool.Turn(2) > 0);
    {
        std::lock_guard lock(dbt->scheduler_mutex);
        const auto& threads = dbt->bionic->threads;
        CHECK(threads.at(busy).queue == GuestThread::Queue::Running);
        CHECK(threads.at(sleeper).exited && threads.at(sleeper).result == 0);
    }
    compute.release.store(true);
    owner.join();
    CHECK(dbt->bionic->threads.at(busy).result != 0);
    const auto drive_pool = [&] {
        for (unsigned index = 0; index < 3; ++index) pool.Turn(index);
    };
    TestResumableHostCalls(*dbt, drive_pool);
    TestUrgentForegroundTurns(*dbt, drive_pool);
#ifdef WA_GUEST_BORINGSSL
    TestGuestDigestFallback(*dbt, drive_pool);
#endif
    dbt.reset();
    wa_kern_set_ui_thread(0);
    std::cout << "Native worker timer handoff passed\n";
}

void TestNativeWorkers(const char* fixture, unsigned worker_count) {
    wa_dbt_configure_native_workers(worker_count);
    wa_kern_set_ui_thread(1);
    std::ifstream input(fixture, std::ios::binary);
    CHECK(input.good());
    BackingFile file{.bytes = {std::istreambuf_iterator<char>(input), {}}, .file_id = 42};
    Mmu mmu(wa_softmmu_create(BackingFile::Read, &file), wa_softmmu_destroy);
    Dbt dbt(wa_dbt_create(WA_ARCH_ARM64, mmu.get()), wa_dbt_destroy);
    CHECK(mmu && dbt);
    wa::dbt::InitializeNativeWorkers(*dbt);
    CHECK(bool(dbt->native_workers) == bool(worker_count));

    RoutedSymbol route{WA_ARCH_ARM64, dbt.get(), mmu.get()};
    OK(wa_dbt_register_symbol(dbt.get(), "libwa_virtual.so", "wa_fixture_route", RoutedSymbol::Call, &route));
    uint64_t base = 0;
    OK(wa_dbt_load_elf(dbt.get(), file.file_id, file.bytes.data(), file.bytes.size(), 0x12000000, &base));

    struct Callback {
        pthread_t owner;
        uint64_t nested_entry;
        unsigned calls = 0;
        static int32_t Invoke(wa_host_call_ctx_t* ctx, void* arg) {
            auto& self = *static_cast<Callback*>(arg);
            CHECK(pthread_equal(pthread_self(), self.owner));
            CHECK(!wa::dbt::ResumableHostCall::Current());
            CHECK(Call(ctx->dbt, self.nested_entry) == 19);
            ++self.calls;
            ctx->ret0 = ctx->args[0] ^ 0x4827;
            return WA_OK;
        }
    } callback{pthread_self(), Find(dbt.get(), "wa_get_data")};
    uint64_t stub = 0;
    OK(wa::dbt::RegisterHost(*dbt, "", "wa_test_pool_callback", Callback::Invoke, &callback, false, &stub));

    constexpr unsigned iterations = 8 * 1024 * 1024;
    const auto checksum = [](uint64_t seed, unsigned count) {
        for (unsigned i = 0; i < count; ++i) {
            seed ^= seed << 13;
            seed ^= seed >> 7;
            seed ^= seed << 17;
        }
        return seed;
    };
    uint64_t expected = 0;
    for (uint64_t i = 0; i < 16; ++i) expected ^= checksum(0x913 + i, iterations);
    CHECK(Call(dbt.get(), Find(dbt.get(), "wa_native_worker_compute"), {0x913, 8192}) == checksum(0x913, 8192));
    const auto entry = Find(dbt.get(), "wa_native_workers_check");
    const auto start = wa::dbt::Clock::now();
    const auto status = Call(dbt.get(), entry, {iterations, stub, expected});
    const auto ms = std::chrono::duration<double, std::milli>(wa::dbt::Clock::now() - start).count();
    if (status) std::cerr << "Guest pool fixture returned " << status << '\n';
    CHECK(status == 0 && callback.calls == 4);
    std::cout << "pool " << worker_count << ' ' << ms << ' ' << wa::dbt::NativeWorkerTelemetry(*dbt) << '\n';
    if (worker_count) {
        const auto relay = Find(dbt.get(), "wa_native_workers_relay");
        CHECK(Call(dbt.get(), relay) == 0);
        std::cout << "relay " << wa::dbt::NativeWorkerTelemetry(*dbt) << '\n';
        const auto nested = Find(dbt.get(), "wa_native_workers_nested");
        CHECK(Call(dbt.get(), nested, {stub}) == 0 && callback.calls == 5);
        std::cout << "nested " << wa::dbt::NativeWorkerTelemetry(*dbt) << '\n';

        uint64_t probe = 0;
        const auto on_pool = +[](wa_host_call_ctx_t* ctx, void*) -> int32_t {
            const auto* worker = wa::dbt::CurrentNativeWorker(*ctx->dbt);
            ctx->ret0 = worker ? worker->index + 1 : 0;
            return WA_OK;
        };
        OK(wa::dbt::RegisterHost(*dbt, "", "wa_test_pool_location", on_pool, nullptr, false, &probe,
                                 false, wa::dbt::HostAffinity::WorkerSafe));
        const auto affinity = Find(dbt.get(), "wa_native_workers_callback_affinity");
        const auto affinity_status = Call(dbt.get(), affinity, {stub, probe});
        if (affinity_status) std::cerr << "Guest callback affinity fixture returned " << affinity_status << '\n';
        CHECK(affinity_status == 0 && callback.calls == 17);
        std::cout << "callback-affinity " << wa::dbt::NativeWorkerTelemetry(*dbt) << '\n';

        dbt->bionic->find_guest_file = [dbt = dbt.get()](std::string_view path)
            -> std::optional<wa::dbt::GuestMountedFile> {
            if (path.starts_with("/proc/") && path.ends_with("/maps")) {
                CHECK(!wa::dbt::CurrentNativeWorker(*dbt));
                return wa::dbt::GuestMountedFile{};
            }
            if (path == "/system/etc") return wa::dbt::GuestMountedFile{.directory = true};
            if (path.ends_with("/wa-immutable") || path == "/data/app/example/base.apk" ||
                path == "/sys/devices/system/cpu/online" || path == "/proc/cpuinfo" || path == "/proc/self/status")
                return wa::dbt::GuestMountedFile{.size = 8};
            return std::nullopt;
        };
        const wa_kern_fd_backend_t mounted{
            .ops = {.pread = [](void*, void* bytes, size_t count, int64_t offset) -> int64_t {
                constexpr uint64_t data = 0x123456789abcdef0;
                if (offset >= sizeof(data)) return 0;
                const auto length = std::min(count, sizeof(data) - static_cast<size_t>(offset));
                std::memcpy(bytes, reinterpret_cast<const uint8_t*>(&data) + offset, length);
                return length;
            }},
            .stat = [](void*, wa_stat_t* info) -> int32_t {
                *info = {.size = 8, .mode = S_IFREG | 0444};
                return WA_OK;
            },
            .regular_file = 1,
        };
        const auto immutable = wa_kern_fd_table_register_external(dbt->bionic->fds.get(), &mounted, nullptr, WA_O_RDONLY);
        CHECK(immutable >= 0);
        dbt->bionic->media_playing = true;
        const auto io_status = Call(dbt.get(), Find(dbt.get(), "wa_native_workers_file_io"), {uint64_t(immutable)});
        if (io_status) std::cerr << "Guest worker file I/O fixture returned " << io_status << '\n';
        CHECK(io_status == 0);
        OK(wa_kern_fd_table_close(dbt->bionic->fds.get(), immutable));
        std::cout << "file-io " << wa::dbt::NativeWorkerTelemetry(*dbt) << '\n';

        const auto platform_status = Call(dbt.get(), Find(dbt.get(), "wa_native_workers_platform_io"));
        if (platform_status) std::cerr << "Guest platform file fixture returned " << platform_status << '\n';
        CHECK(platform_status == 0);
        std::cout << "platform-io " << wa::dbt::NativeWorkerTelemetry(*dbt) << '\n';

        const auto buffered_status = Call(dbt.get(), Find(dbt.get(), "wa_native_workers_buffered_io"), {probe});
        if (buffered_status) std::cerr << "Guest buffered file fixture returned " << buffered_status << '\n';
        CHECK(buffered_status == 0);
        std::cout << "buffered-io " << wa::dbt::NativeWorkerTelemetry(*dbt) << '\n';
        emscripten_proxy_execute_queue(emscripten_proxy_get_system_queue());
        // Inspect the raw nodes without an observing FS call to exercise async publication.
        CHECK(EM_ASM_INT({
            return FS.lookupPath('/tmp/wa-pool-append').node.usedBytes === 2048 &&
                   FS.lookupPath('/tmp/wa-pool-sequential').node.usedBytes === 2048;
        }));
        const auto barrier_status = Call(dbt.get(), Find(dbt.get(), "wa_native_workers_memfs_barriers"));
        if (barrier_status) std::cerr << "Guest MEMFS observer fixture returned " << barrier_status << '\n';
        CHECK(barrier_status == 0);
        std::cout << "memfs-observers " << wa::dbt::NativeWorkerTelemetry(*dbt) << '\n';

        const auto access = Find(dbt.get(), "wa_native_workers_cached_access");
        const auto mutate = Find(dbt.get(), "wa_native_workers_mutate_access");
        constexpr std::array<uint64_t, 10> access_results{0, 3, 0, 3, 3, 1, 4, 5, 0, 0};
        for (unsigned step = 0; step < access_results.size(); ++step) {
            if (step) CHECK(Call(dbt.get(), mutate, {step}) == 0);
            CHECK(Call(dbt.get(), access, {access_results[step], 1}) == 0);
            std::cout << "access-fill " << wa::dbt::NativeWorkerTelemetry(*dbt) << '\n';
            CHECK(Call(dbt.get(), access, {access_results[step], 8}) == 0);
            std::cout << "access-warm " << wa::dbt::NativeWorkerTelemetry(*dbt) << '\n';
        }
        CHECK(Call(dbt.get(), Find(dbt.get(), "wa_native_workers_console_write")) == 0);
        emscripten_proxy_execute_queue(emscripten_proxy_get_system_queue());
        std::cout << "console-io " << wa::dbt::NativeWorkerTelemetry(*dbt) << '\n';

        const auto bursts = Call(dbt.get(), Find(dbt.get(), "wa_native_workers_bursts"), {probe});
        std::array<unsigned, 4> turns;
        for (unsigned i = 0; i < turns.size(); ++i) turns[i] = (bursts >> (i * 8)) & 0xff;
        std::cout << "bursts [" << turns[0] << ',' << turns[1] << ',' << turns[2] << ',' << turns[3] << "]\n";
        const auto [min, max] = std::ranges::minmax(turns);
        CHECK(turns[0] + turns[1] + turns[2] + turns[3] == 72 && min * 4 >= max * 3);

        const auto metadata = Find(dbt.get(), "wa_memfs_metadata_check");
        const auto change_metadata = Find(dbt.get(), "wa_memfs_metadata_mutate");
        for (uint64_t step = 0; step < 5; ++step) {
            if (step == 3) {
                // Exercise the same owner-side node updates used by AppData restore.
                EM_ASM({
                    const { node } = FS.lookupPath('/tmp/wa-metadata/second');
                    node.usedBytes = 2;
                    node.mtime = 222000;
                    const parent = FS.lookupPath('/tmp/wa-metadata').node;
                    parent.node_ops.mknod(parent, 'child', 0o40700, 0);
                });
            } else {
                CHECK(Call(dbt.get(), change_metadata, {step}) == 0);
            }
            const auto status = Call(dbt.get(), metadata, {step, 0});
            if (status) std::cerr << "MEMFS metadata step " << step << " returned " << status << '\n';
            CHECK(status == 0);
            std::cout << "metadata-fill " << wa::dbt::NativeWorkerTelemetry(*dbt) << '\n';
            CHECK(Call(dbt.get(), metadata, {step, 8, probe}) == 0);
            std::cout << "metadata-warm " << wa::dbt::NativeWorkerTelemetry(*dbt) << '\n';
        }

        uint64_t jni_stub = 0;
        OK(wa::dbt::RegisterHost(*dbt, "JNIEnv", "CallIntMethodV", Callback::Invoke, &callback, false, &jni_stub));
        const auto playback_affinity = Find(dbt.get(), "wa_native_workers_playback_affinity");
        CHECK(Call(dbt.get(), playback_affinity, {jni_stub, probe}) == 0 && callback.calls == 20);
    }
    dbt.reset();
    wa_kern_set_ui_thread(0);
}

void TestNativeNetwork(const char* fixture, uint32_t ports) {
    using namespace wa::dbt;
    wa_kern_set_ui_thread(1);
    wa_dbt_configure_native_workers(4);
    std::ifstream input(fixture, std::ios::binary);
    CHECK(input.good());
    BackingFile file{.bytes = {std::istreambuf_iterator<char>(input), {}}, .file_id = 42};
    Mmu mmu(wa_softmmu_create(BackingFile::Read, &file), wa_softmmu_destroy);
    Dbt dbt(wa_dbt_create(WA_ARCH_ARM64, mmu.get()), wa_dbt_destroy);
    CHECK(mmu && dbt && dbt->bionic->browser_network);
    RoutedSymbol route{WA_ARCH_ARM64, dbt.get(), mmu.get()};
    OK(wa_dbt_register_symbol(dbt.get(), "libwa_virtual.so", "wa_fixture_route", RoutedSymbol::Call, &route));
    uint64_t base = 0;
    OK(wa_dbt_load_elf(dbt.get(), file.file_id, file.bytes.data(), file.bytes.size(), 0x12000000, &base));
    InitializeNativeWorkers(*dbt);
    CHECK(dbt->native_workers != nullptr);

    const auto entry = Find(dbt.get(), "wa_native_worker_tls_relay");
    for (unsigned i = 0; i < 4; ++i) {
        std::map<uint64_t, GuestThread> pending;
        const auto id = dbt->bionic->next_thread++;
        auto& thread = pending[id];
        thread.id = id;
        thread.name = "tls-relay-" + std::to_string(i);
        OK(StartThread(*dbt, thread, entry, ports));
        PublishThread(*dbt, pending.extract(id));
    }

    // Keep the foreground out of the guest scheduler and transport pump for
    // the whole exchange. All four relays must finish on native workers.
    const auto deadline = Clock::now() + std::chrono::seconds(40);
    for (;;) {
        {
            std::lock_guard lock(dbt->scheduler_mutex);
            const auto& threads = dbt->bionic->threads;
            if (std::ranges::all_of(threads, [](const auto& item) { return item.second.exited; })) {
                for (const auto& [id, thread] : threads) {
                    if (thread.status || thread.result)
                        std::cerr << thread.name << ' ' << thread.status << ' ' << thread.result << '\n';
                    CHECK(thread.status == WA_OK && !thread.result);
                }
                break;
            }
        }
        CHECK(Clock::now() < deadline);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    std::cout << "network " << NativeWorkerTelemetry(*dbt) << '\n';
    dbt.reset();
    wa_kern_set_ui_thread(0);
}
#endif

} // namespace

int main(int argc, char** argv) {
#ifdef WA_TEST_NATIVE_WORKERS
    if (argc == 4 && std::string_view(argv[1]) == "--native-network") {
        TestNativeNetwork(argv[2], static_cast<uint32_t>(std::stoul(argv[3])));
        return 0;
    }
    if (argc == 3 && std::string_view(argv[1]) == "--native-timers") {
        TestNativeWorkerTimers(argv[2]);
        return 0;
    }
    if (argc == 4 && std::string_view(argv[1]) == "--native-pool") {
        TestNativeWorkers(argv[2], static_cast<unsigned>(std::stoul(argv[3])));
        return 0;
    }
#endif
#ifdef __EMSCRIPTEN__
    if (argc == 2 && std::string_view(argv[1]) == "--region-only") {
        TestJitRegionDensity();
        return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "--chaining-only") {
        TestUnitChaining(false);
        TestUnitChaining(true);
        return 0;
    }
#endif
    CHECK(argc == 5 || argc == 6);
#ifdef WA_TEST_NATIVE_WORKERS
    TestMountedFileReopen();
#ifdef WA_GUEST_BORINGSSL
    TestGuestPbkdf2();
#endif
#endif
#ifdef __EMSCRIPTEN__
    TestDispatcherEntry(false);
    TestDispatcherEntry(true);
    TestUnitChaining(false);
    TestUnitChaining(true);
    TestThumbUnitChaining();
    TestUnitGrowthAndInvalidation();
    TestPersistentJitCache();
    TestJitRegionDensity();
    TestArm64ConditionalCompare();
    TestArm64HintsAndBitOperations();
    TestArm64ExclusiveLowering();
    TestArm64Crc32();
    TestArm64FloatLowering();
    TestArm64ByteScan();
    TestDeadlineJitHeat();
#endif
    TestSoftMMU();
    TestGraphicsImports();
    TestSharedMappingWriteback();
    TestGuestHeap(WA_ARCH_ARM32);
    TestGuestHeap(WA_ARCH_ARM64);
    TestArm64FusedMath();
    TestELF(WA_ARCH_ARM32, argv[1], argv[3]);
    TestELF(WA_ARCH_ARM64, argv[2], argv[4]);
    if (argc == 6) EmitArm64CryptoWasm(argv[5]);
#ifdef __EMSCRIPTEN__
    TestForegroundJitMemory();
    TestForegroundLse();
#endif
}
