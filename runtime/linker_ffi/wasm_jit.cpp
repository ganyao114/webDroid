#include "wasm_jit.h"

#include "runtime/arch/arm32/numeric.h"
#include "runtime/arch/arm32/numeric_registry.h"
#include "runtime/arch/arm64/numeric.h"
#include "runtime/ir/opcode.h"

namespace wa::dbt {

namespace rt = swift::runtime;
using Arm32State = rt::arm32::GuestState;
using Arm64State = rt::arm64::GuestState;

template <bool StableId>
static int32_t CallNumericLambda(wa_guest_arch_t arch, void* state, uint32_t opcode,
                                  uint64_t callback, uint64_t address, uint64_t a, uint64_t b,
                                  uint64_t& result) {
    if (opcode != uint32_t(rt::ir::OpCode::CallLambda) || callback > UINTPTR_MAX)
        return WA_ERR_NOTSUP;
    if (arch == WA_ARCH_ARM32) {
        auto& arm = *static_cast<Arm32State*>(state);
        if (address != reinterpret_cast<uintptr_t>(&arm.fpscr)) return WA_ERR_NOTSUP;
        auto pointer = static_cast<uintptr_t>(callback);
        if constexpr (StableId) {
            if (callback > UINT16_MAX) return WA_ERR_NOTSUP;
            pointer = rt::arm32::ResolveNumericCallbackIdentity(static_cast<uint16_t>(callback));
            if (!pointer) return WA_ERR_NOTSUP;
        } else if (!rt::arm32::NumericCallbackIdentity(pointer)) {
            return WA_ERR_NOTSUP;
        }
        const auto fn = reinterpret_cast<rt::arm32::NumericCallback>(pointer);
        result = fn(address, a, b);
    } else {
        auto& arm = *static_cast<Arm64State*>(state);
        const auto expected = StableId ? rt::backend::wasm::abi::ForegroundArm64NumericId :
                                         reinterpret_cast<uintptr_t>(&rt::arm64::ExecuteNumeric);
        if (address != reinterpret_cast<uintptr_t>(&arm) || callback != expected)
            return WA_ERR_NOTSUP;
        result = rt::arm64::ExecuteNumeric(address, a, b);
        if (arm.helper_status) return WA_ERR_NOTSUP;
    }
    return WA_OK;
}

int32_t CallWasmNumericLambda(wa_guest_arch_t arch, void* state, uint32_t opcode,
                              uint64_t callback, uint64_t address, uint64_t a, uint64_t b,
                              uint64_t& result) {
    return CallNumericLambda<false>(arch, state, opcode, callback, address, a, b, result);
}

} // namespace wa::dbt

#ifdef __EMSCRIPTEN__
#include "bionic_internal.h"
#include "boot_profile.h"
#include "native_workers.h"
#include "runtime/arch/x86/cpu.h"
#include "runtime/arch/x86/vector_crypto.h"
#include "runtime/exit.h"
#include "softmmu_internal.h"
#include "wasm_dispatcher.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <shared_mutex>
#include <string_view>
#include <utility>
#include <emscripten.h>

namespace wa::dbt {

struct ActiveJitAccess {
    wa_dbt& dbt;
    softmmu::CpuAccess& memory;
    softmmu::Iotlb& tlb;
    const GuestWait* caller_wait;
    JitExclusiveAccess exclusive;
    int32_t status = WA_OK;
};

uint8_t* FastHostCall::Resident(uint64_t address, uint64_t size, bool write) const noexcept {
    if (auto* bytes = tlb.Resident(address, size, write)) return bytes;
    if (address >= softmmu::kAddressLimit || size > WA_PAGE_SIZE - address % WA_PAGE_SIZE)
        return nullptr;
    const auto permission = write ? WA_PROT_WRITE : WA_PROT_READ;
    if (CheckMappedAccess(&dbt, address, size, permission) != WA_OK) return nullptr;
    // A page may be resident without having been accessed by generated code.
    // FillIotlb never faults a page in, breaks COW, or permits a code write.
    memory.FillIotlb(tlb, address, size, permission, true);
    return tlb.Resident(address, size, write);
}

const uint8_t* FastHostCall::ResidentRead(uint64_t address, uint64_t size) const noexcept {
    return Resident(address, size, false);
}

uint8_t* FastHostCall::ResidentWrite(uint64_t address, uint64_t size) const noexcept {
    return Resident(address, size, true);
}

bool FastHostCall::ReadU32(uint64_t address, uint32_t& word) const noexcept {
    if (auto* bytes = ResidentRead(address, sizeof(word))) {
        std::memcpy(&word, bytes, sizeof(word));
        return true;
    }
    if (CheckMappedAccess(&dbt, address, sizeof(word), WA_PROT_READ) != WA_OK) return false;
    const auto access = memory.Read(address, {reinterpret_cast<uint8_t*>(&word), sizeof(word)}, WA_PROT_READ);
    if (access.status != WA_OK) return false;
    memory.FillIotlb(tlb, address, sizeof(word), WA_PROT_READ, true);
    return true;
}

extern "C" EMSCRIPTEN_KEEPALIVE JitHostResult wa_dbt_jit_fast_host(GuestCpu* cpu, uint64_t pc) try {
    auto& active = *cpu->jit_access;
    auto& dbt = active.dbt;
    const bool arm32 = dbt.arch == WA_ARCH_ARM32;
    if (arm32) pc = static_cast<uint32_t>(pc);
    const auto offset = pc - WA_HOST_STUB_BASE;
    const auto slot = offset / WA_HOST_STUB_STRIDE;
    if (offset % WA_HOST_STUB_STRIDE || CurrentThread(dbt)->jump_buffer || CurrentThread(dbt)->jump_value)
        return JitHostResult::Slow;
    FastHostFn fast = nullptr;
    void* user = nullptr;
    std::string_view name;
    {
        std::shared_lock lock(dbt.hosts_mutex);
        if (slot >= dbt.hosts.size() || !dbt.hosts[slot].fast) return JitHostResult::Slow;
        if (dbt.native_workers && dbt.hosts[slot].name == "ALooper_pollOnce") return JitHostResult::Slow;
        const auto& symbol = dbt.hosts[slot];
        if (CurrentNativeWorker(dbt) && !symbol.builtin) return JitHostResult::Slow;
        fast = symbol.fast;
        user = symbol.user;
        name = symbol.name;
    }
    std::array<uint64_t, 4> arm32_args;
    if (arm32)
        std::copy_n(cpu->arm32.r, arm32_args.size(), arm32_args.begin());
    FastHostCall call{
        .dbt = dbt,
        .memory = active.memory,
        .tlb = active.tlb,
        .args = arm32 ? arm32_args.data() : cpu->arm64.gprs,
        .user = user,
        .fp_arg = arm32 ? nullptr : cpu->arm64.q[0],
        .fp_arg2 = arm32 ? nullptr : cpu->arm64.q[1],
    };
    BootProfile::HostCall profile(name);
    profile.counted = false;
    if (!fast(call)) return JitHostResult::Slow;
    profile.counted = true;
    ++Counters(dbt).stats.host_calls;
    if (arm32)
        SetJitHostReturn<true>(*cpu, call.result);
    else {
        SetJitHostReturn<false>(*cpu, call.result);
        if (call.fp_result) {
            std::memset(cpu->arm64.q[0], 0, sizeof(cpu->arm64.q[0]));
            std::memcpy(cpu->arm64.q[0], &*call.fp_result, sizeof(*call.fp_result));
        }
    }
    return active.caller_wait && active.caller_wait->ready ? JitHostResult::CallerReady :
                                                            JitHostResult::Continue;
} catch (const std::bad_alloc&) {
    return JitHostResult::Slow;
}

namespace {

using JitSymbol = rt::backend::HostSymbol;
using rt::ir::OpCode;
using rt::NativeExit;
using Block128 = rt::x86::crypto::Block128;

constexpr uint8_t kRejected = 255;
constexpr uint8_t kProbeCache = 0;
// Guest PCs and ARM32 location keys leave the high bit free. Remember a cold
// cache miss in the existing heat entry without growing the per-worker table.
constexpr uint64_t kProbedCache = uint64_t{1} << 63;
static_assert(WA_JIT_HOT_THRESHOLD > 0 && WA_JIT_HOT_THRESHOLD < kRejected);
constexpr uint8_t kHot = WA_JIT_HOT_THRESHOLD;
constexpr uint8_t kDeadlineHot = std::min<unsigned>(4 * kHot, kRejected - 1);
constexpr uint8_t kReactorHot = std::min<unsigned>(16 * kHot, kRejected - 1);
using Dispatcher = uint64_t (*)(GuestCpu*, uint64_t, int32_t);

constexpr uint8_t kUnsharedDispatcher[] = {
#include "wasm_dispatcher_unshared.wasm.inc"
};
constexpr uint8_t kSharedDispatcher[] = {
#include "wasm_dispatcher_shared.wasm.inc"
};
constexpr char kJitImportNames[] = "guest_mem unit_table mmu_read8 mmu_read16 mmu_read32 mmu_read64 mmu_read128 "
                                   "mmu_write8 mmu_write16 mmu_write32 mmu_write64 mmu_write128";
constexpr auto kJitHelperSymbols = std::to_array<uint32_t>({
    uint32_t(JitSymbol::GuestSystemQuery), uint32_t(JitSymbol::Crypto), uint32_t(JitSymbol::X64FusedMultiplyAdd),
    uint32_t(JitSymbol::ArmLambdaBridge), uint32_t(JitSymbol::ArmFPBinary), uint32_t(JitSymbol::ArmFPValues),
});

static_assert(offsetof(GuestCpu, run.exit_subcode) == 28 &&
              offsetof(GuestCpu, run.aux_return_hi) == 40 &&
              offsetof(GuestCpu, run.dispatches) == 8 &&
              offsetof(GuestCpu, run.slice_ticks) == 56);
static_assert(WA_PAGE_SHIFT == 12 && softmmu::Iotlb::kSlabBits == 10);

constexpr uint64_t MixJitHash(uint64_t hash, uint64_t word) noexcept {
    return std::rotl(hash ^ word, 27) * 0x9e3779b185ebca87ull;
}

uint64_t JitCodeHash(const wa_dbt& dbt, uint64_t abi, uint64_t pc,
                     const WasmCodeRegion& code) noexcept {
    uint64_t hash = abi;
    const auto mix = [&](uint64_t word) { hash = MixJitHash(hash, word); };
    mix(dbt.arch);
    mix(dbt.inline_ctype.first_pc);
    mix(dbt.inline_ctype.isspace_pc);
    for (const auto operation : dbt.inline_ctype.operations) mix(static_cast<uint8_t>(operation));
    // The Wasm embeds absolute guest PCs for branches, fault locations and resume points.
    mix(pc);
    // Every window is a full page. The decoder can follow branches past the
    // entry's first 32 bytes, so fingerprint all pinned code it can consume.
    static_assert(WA_PAGE_SIZE % sizeof(uint64_t) == 0);
    for (const auto& window : code.Windows()) {
        mix(window.pc);
        mix(window.bytes.size());
        for (size_t offset = 0; offset < window.bytes.size(); offset += sizeof(uint64_t)) {
            uint64_t word;
            std::memcpy(&word, window.bytes.data() + offset, sizeof(word));
            mix(word);
        }
    }
    return hash;
}

EM_JS(int, JitMemoryIsShared, (), {
    return typeof SharedArrayBuffer !== 'undefined' &&
           wasmMemory.buffer instanceof SharedArrayBuffer;
});

EM_JS_DEPS(wa_jit_dispatch_table, "$addFunction,$removeFunction");

EM_JS(int, InitJitUnits, (const wa_dbt* owner, const uint8_t* dispatcher, size_t dispatcher_size,
                          const char* import_names, size_t import_names_size,
                          const uint32_t* helper_ids, size_t helper_count), {
    try {
        const caches = Module['waDbtJit'] || (Module['waDbtJit'] = new Map());
        const table = new WebAssembly.Table({ initial: 512, element: 'anyfunc' });
        const names = String.fromCharCode(...HEAPU8.subarray(import_names, import_names + import_names_size)).split(' ');
        const bindings = [wasmMemory, table,
            _wa_dbt_jit_read8, _wa_dbt_jit_read16, _wa_dbt_jit_read32, _wa_dbt_jit_read64, _wa_dbt_jit_read128,
            _wa_dbt_jit_write8, _wa_dbt_jit_write16, _wa_dbt_jit_write32, _wa_dbt_jit_write64, _wa_dbt_jit_write128];
        const svm = Object.fromEntries(names.map((name, index) => [name, bindings[index]]));
        const helper_start = helper_ids >>> 2;
        for (const id of HEAPU32.subarray(helper_start, helper_start + helper_count)) {
            svm['sym_' + id] = (state, op, guestPc, a, b, c, d, e, f, g, h) => {
                const ctx = state - 64;
                try {
                    const low = _wa_dbt_jit_helper(ctx, id, op, guestPc, a, b, c, d, e, f, g, h);
                    return [low, HEAP64[(ctx + 40) >>> 3], 0n];
                } catch {
                    HEAPU32[(ctx + 28) >>> 2] = 0xffffffff;
                    return [0n, 0n, 0n];
                }
            };
        }
        const dispatchModule = Module['waJitDispatcher'] || (Module['waJitDispatcher'] =
            new WebAssembly.Module(HEAPU8.subarray(dispatcher, dispatcher + dispatcher_size)));
        const { exports } = new WebAssembly.Instance(dispatchModule, { env: {
            memory: wasmMemory,
            __indirect_function_table: table,
            fast_host: _wa_dbt_jit_fast_host,
        } });
        const dispatch = exports.wa_dbt_dispatch;
        let dispatchSlot = 0;
        try {
            dispatchSlot = addFunction(dispatch);
        } catch {
            // Keep the checked entry if the embedding cannot reserve a table slot.
        }
        caches.set(owner, { svm, table, dispatch, dispatchSlot });
        return dispatchSlot || -1;
    } catch {
        return 0;
    }
});

// The optional embedding hooks take unsigned BigInts. get is synchronous.
enum JitCacheCapability { LookupCache = 1, StoreLocalCache = 2, StoreOwnerCache = 4, UnindexedCache = 8 };

EM_JS(int, JitCacheCapabilities, (const wa_dbt* owner), {
    try {
        const hook = Module['waJitCache'];
        const bus = Module['waDbtNativeBuses']?.get(owner);
        const workerCache = bus && !bus.ownerThread && bus.units.has(-1n);
        const canLookup = typeof hook?.get === 'function';
        const unindexed = canLookup && Module['waDbtJitPcFilters']?.get(owner)?.observedHook !== hook;
        return (canLookup || workerCache ? 1 : 0) |
               (typeof hook?.put === 'function' ? 2 : workerCache ? 4 : 0) |
               (unindexed ? 8 : 0);
    } catch {
        return 0;
    }
});

// Each isolate records the PCs it can actually look up. These notifications
// run on the same isolate as Observe, between Wasm calls.
EM_JS(void, BindEarlyJitPcs, (const wa_dbt* owner, uint32_t* filter, unsigned mask), {
    const index = filter >>> 2;
    const add = (lo, hi) => {
        const first = Math.imul((lo >>> 1) ^ hi, 0x9e3779b1) & mask;
        const second = (Math.imul((lo >>> 9) ^ lo ^ hi, 0x85ebca6b) ^ (lo >>> 17)) & mask;
        HEAPU32[index + 1 + (first >>> 5)] |= 1 << (first & 31);
        HEAPU32[index + 1 + (second >>> 5)] |= 1 << (second & 31);
        HEAPU32[index] = 1;
    };
    const addPc = pc => add(Number(BigInt.asUintN(32, pc)), Number(pc >> 32n));
    const receive = unit => {
        if (unit.pc !== -1n) {
            addPc(unit.pc);
        } else if (unit.tableBuffer) {
            const table = unit.ranges ||= new Uint32Array(unit.tableBuffer);
            for (let i = 0; i < table.length; i += 6) {
                if (table[i + 5]) add(table[i], table[i + 1]);
            }
        }
    };
    const filters = Module['waDbtJitPcFilters'] ||= new Map();
    const state = { receive };
    filters.set(owner, state);
    Module['waDbtNativeBuses']?.get(owner)?.units.forEach(receive);
    try {
        const hook = Module['waJitCache'];
        if (typeof hook?.observePcs === 'function') {
            state.unsubscribe = hook.observePcs(addPc);
            state.observedHook = hook;
        }
    } catch {
        // The normal compilation threshold remains available to embedders.
    }
});

EM_JS(void, UnbindEarlyJitPcs, (const wa_dbt* owner), {
    const filters = Module['waDbtJitPcFilters'];
    const filter = filters?.get(owner);
    filters?.delete(owner);
    try { filter?.unsubscribe?.(); } catch {}
});

EM_JS(bool, HasSharedJitUnit, (const wa_dbt* owner, uint64_t generation, uint64_t pc), {
    return Module['waDbtNativeBuses']?.get(owner)?.units.get(pc)?.generation === generation;
});

EM_JS(int, LookupCachedJitUnit, (const wa_dbt* owner, uint64_t pc, uint64_t code_hash,
                                 uint64_t abi, unsigned slot), {
    try {
        const caches = Module['waDbtJit'];
        const cache = caches.get(owner);
        const address = BigInt.asUintN(64, pc), hash = BigInt.asUintN(64, code_hash);
        const hook = Module['waJitCache'];
        let cached;
        if (typeof hook?.get === 'function') cached = hook.get(address, hash);
        else {
            const snapshot = Module['waDbtNativeBuses']?.get(owner)?.units.get(-1n);
            if (!snapshot) return 0;
            if (snapshot.abi === BigInt.asUintN(64, abi) && snapshot.tableBuffer) {
                const keys = snapshot.keys ||= new BigUint64Array(snapshot.tableBuffer);
                const ranges = snapshot.ranges ||= new Uint32Array(snapshot.tableBuffer);
                const mask = snapshot.mask;
                // Match probeJitIndex in boot_cache.mjs: two u64 keys followed by offset and length.
                const mixed = hash ^ (hash >> 32n) ^ (address >> 2n) ^ (address >> 34n);
                let index = Number(BigInt.asUintN(32, mixed)) & mask;
                for (;;) {
                    const length = ranges[index * 6 + 5];
                    if (!length) break;
                    if (keys[index * 3] === address && keys[index * 3 + 1] === hash) {
                        cached = new Uint8Array(snapshot.bytesBuffer, ranges[index * 6 + 4], length);
                        break;
                    }
                    index = (index + 1) & mask;
                }
            }
            Atomics.add(snapshot.lookups, cached ? 0 : 1, 1);
        }
        if (caches.get(owner) !== cache) return 0;
        // Give the compiler private bytes for just the matched unit.
        if (cached instanceof Uint8Array && typeof SharedArrayBuffer === 'function' &&
            cached.buffer instanceof SharedArrayBuffer) cached = cached.slice();
        const module = cached instanceof WebAssembly.Module ? cached :
            cached instanceof Uint8Array ? new WebAssembly.Module(cached) : null;
        if (!module || !WebAssembly.Module.imports(module).some(
                entry => entry.module === 'svm' && entry.name === 'unit_table' && entry.kind === 'table'))
            return 0;
        const { run } = new WebAssembly.Instance(module, { svm: cache.svm }).exports;
        if (typeof run !== 'function') return 0;
        // Linking this import verifies the cached export's type without calling it.
        const signature = Module['waJitUnitSignature'] || (Module['waJitUnitSignature'] =
            new WebAssembly.Module(Uint8Array.of(
                0, 97, 115, 109, 1, 0, 0, 0,
                1, 6, 1, 0x60, 1, 0x7f, 1, 0x7e, // (i32) -> i64
                2, 9, 1, 1, 0x6d, 3, 0x72, 0x75, 0x6e, 0, 0 // import m.run
            )));
        new WebAssembly.Instance(signature, { m: { run } });
        const table = cache.table;
        if (slot >= table.length) table.grow(Math.max(table.length, slot + 1 - table.length));
        cache.table.set(slot, run);
        if (Module['waDbtNativeBuses']?.has(owner)) cache.compiledModule = module;
        return 1;
    } catch {
        return 0;
    }
});

EM_JS(int, InstallJitUnit, (const wa_dbt* owner, unsigned slot, const uint8_t* bytes,
                            size_t size, bool persist), {
    try {
        const cache = Module['waDbtJit'].get(owner);
        // Chrome restricts synchronous compilation of large modules on its
        // main thread. A rejected unit stays in the interpreter.
        const module = new WebAssembly.Module(HEAPU8.subarray(bytes, bytes + size));
        const instance = new WebAssembly.Instance(module, { svm: cache.svm });
        const table = cache.table;
        if (slot >= table.length) table.grow(Math.max(table.length, slot + 1 - table.length));
        table.set(slot, instance.exports.run);
        if (persist || Module['waDbtNativeBuses']?.has(owner)) cache.compiledModule = module;
        return 1;
    } catch {
        return 0;
    }
});

EM_JS(int, InstallSharedJitUnit, (const wa_dbt* owner, unsigned slot, uint64_t generation, uint64_t pc), {
    const bus = Module['waDbtNativeBuses']?.get(owner);
    const unit = bus?.units.get(pc);
    if (!unit || unit.generation !== generation) return 0;
    try {
        const { table, svm } = Module['waDbtJit'].get(owner);
        const { run } = new WebAssembly.Instance(unit.module, { svm }).exports;
        if (slot >= table.length) table.grow(Math.max(table.length, slot + 1 - table.length));
        table.set(slot, run);
        bus.units.delete(pc);
        return 1;
    } catch {
        return 0;
    }
});

EM_JS(void, PublishSharedJitUnit, (const wa_dbt* owner, uint64_t generation, uint64_t pc,
                                    uint64_t code_hash, uint64_t abi, const uint8_t* bytes, size_t size), {
    const bus = Module['waDbtNativeBuses']?.get(owner);
    const module = Module['waDbtJit'].get(owner).compiledModule;
    if (!bus || !module) return;
    const unit = { generation, pc, module };
    if (bus.ownerThread) {
        for (const port of bus.ports) port.postMessage([unit]);
        return;
    }
    const pending = bus.pending ||= [];
    pending.push(unit);
    const pendingOwner = bus.pendingOwner ||= [];
    const start = bytes >>> 0;
    pendingOwner.push(size ? { ...unit, codeHash: BigInt.asUintN(64, code_hash),
                               abi: BigInt.asUintN(64, abi), bytes: HEAPU8.slice(start, start + size) } : unit);
    if (pending.length === 1) queueMicrotask(() => {
        bus.pending = undefined;
        bus.pendingOwner = undefined;
        if (Module['waDbtNativeBuses']?.get(owner) !== bus) return;
        // The first worker port connects to the owner. Peers need only the compiled modules.
        const transfers = [];
        for (const item of pendingOwner) if (item.bytes) transfers.push(item.bytes.buffer);
        bus.ports[0]?.postMessage(pendingOwner, transfers);
        for (let i = 1; i < bus.ports.length; ++i) bus.ports[i].postMessage(pending);
    });
});

EM_JS(void, StoreCachedJitUnit, (const wa_dbt* owner, uint64_t pc, uint64_t code_hash,
                                 const uint8_t* bytes, size_t size), {
    try {
        const cache = Module['waDbtJit'].get(owner);
        const module = cache.compiledModule;
        cache.compiledModule = undefined;
        const hook = Module['waJitCache'];
        const start = bytes >>> 0;
        if (typeof hook?.put === 'function')
            hook.put(BigInt.asUintN(64, pc), BigInt.asUintN(64, code_hash),
                     HEAPU8.slice(start, start + size), module)?.catch?.(() => {});
    } catch {
        // Persistence is best effort.
    }
});

EM_JS(uint64_t, CallCheckedDispatcher, (const wa_dbt* owner, GuestCpu* cpu, uint64_t pc, int arm32), {
    try {
        return Module['waDbtJit'].get(owner).dispatch(cpu, pc, arm32);
    } catch {
        // A trapping unit might already have committed a guest store.
        return -1n;
    }
});

EM_JS(void, ClearJitUnits, (const wa_dbt* owner, unsigned next_slot), {
    const caches = Module['waDbtJit'];
    const cache = caches?.get(owner);
    if (!cache) return;
    for (let slot = 1; slot < next_slot; ++slot) cache.table.set(slot, null);
    if (cache.dispatchSlot) removeFunction(cache.dispatchSlot);
    caches.delete(owner);
});

void RecordFault(GuestCpu& cpu, int32_t status, uint64_t address, NativeExit reason) {
    cpu.jit_access->status = status;
    cpu.run.fault_address = address;
    cpu.run.exit_subcode = uint32_t(reason);
}

void Transfer(GuestCpu& cpu, uint64_t address, std::span<uint8_t> read,
              std::span<const uint8_t> write) {
    auto& active = *cpu.jit_access;
    const bool writing = !write.empty();
    const auto size = writing ? write.size() : read.size();
    const auto permission = writing ? WA_PROT_WRITE : WA_PROT_READ;
    auto& stats = Counters(active.dbt).stats;
    auto* profile = BootProfile::active;
    if (writing) {
        ++stats.iotlb_slow_writes;
        if (profile) ++profile->dbt_stats.iotlb_slow_writes;
    } else {
        ++stats.iotlb_slow_reads;
        if (profile) ++profile->dbt_stats.iotlb_slow_reads;
    }
    const auto allowed = CheckMappedAccess(&active.dbt, address, size, permission);
    const auto access = allowed != WA_OK ? softmmu::Access{allowed, address} :
        writing ? active.memory.Write(address, write) : active.memory.Read(address, read, permission);
    if (access.status != WA_OK) {
        RecordFault(cpu, access.status, access.fault_address, NativeExit::MemoryFault);
        return;
    }
    // Check the other direction independently. Bionic may lay stricter
    // permissions over a SoftMMU allocation (for example, a file mapping).
    const auto other = writing ? WA_PROT_READ : WA_PROT_WRITE;
    const auto permissions = permission |
        (CheckMappedAccess(&active.dbt, address, size, other) == WA_OK ? other : 0);
    active.memory.FillIotlb(active.tlb, address, size, permissions, true);
}

template <typename T> T ReadMmu(GuestCpu& cpu, uint64_t address) {
    T value{};
    Transfer(cpu, address, {reinterpret_cast<uint8_t*>(&value), sizeof(T)}, {});
    return value;
}

template <typename T> void WriteMmu(GuestCpu& cpu, uint64_t address, const T& value) {
    Transfer(cpu, address, {}, {reinterpret_cast<const uint8_t*>(&value), sizeof(T)});
}

Block128 Crypto(OpCode op, const uint64_t* w) {
    using namespace rt::x86::crypto;
    const Block128 a{w[0], w[1]}, b{w[2], w[3]}, c{w[4], w[5]};
    switch (op) {
    case OpCode::VecAesEnc: return Execute(Operation::AesEncrypt, a, b);
    case OpCode::VecAesEncLast: return Execute(Operation::AesEncryptLast, a, b);
    case OpCode::VecAesDec: return Execute(Operation::AesDecrypt, a, b);
    case OpCode::VecAesDecLast: return Execute(Operation::AesDecryptLast, a, b);
    case OpCode::VecAesImc: return Execute(Operation::AesInverseMixColumns, a);
    case OpCode::VecPclMul: return Execute(Operation::PolynomialMultiply, a, b, {}, w[4]);
    case OpCode::VecSha256Msg1: return Execute(Operation::Sha256Message1, a, b);
    case OpCode::VecSha256Msg2: return Execute(Operation::Sha256Message2, a, b);
    case OpCode::VecSha256Rnds2: return Execute(Operation::Sha256Rounds2, a, b, c);
    default: throw WA_ERR_NOTSUP;
    }
}

Block128 Arm64FP(Arm64State& state, OpCode op, const uint64_t* w) {
    using namespace rt::arm64;
    Block128 result{};
    const Block128 input[]{{w[0], w[1]}, {w[2], w[3]}, {w[4], w[5]}};
    if (!IsSupportedFPCR(state.fpcr)) throw WA_ERR_NOTSUP;
    switch (op) {
    case OpCode::ArmFPBinary:
        EvaluateVectorBinaryFP(&result, &input[0], &input[1], w[6], state.fpcr, &state.fpsr);
        return result;
    case OpCode::ArmFPBitUnary:
        return {EvaluateFPBitUnary(w[0], w[3], state.fpcr)};
    case OpCode::ArmScalarFP: {
        constexpr uint32_t operations[]{2, 3, 0, 1};
        const auto value = EvaluateBinaryFP(w[0], w[2], w[5], operations[w[4]], state.fpcr);
        state.fpsr |= value.exceptions;
        return {value.value};
    }
    case OpCode::ArmScalarFMA: {
        const auto mode = w[6] & 3;
        const auto value = EvaluateFusedFP(w[0], w[2], w[4], (w[6] & 4) ? 64 : 32,
            (mode == 1 || mode == 2 ? 1u : 0u) | (mode & 2 ? 2u : 0u), state.fpcr);
        state.fpsr |= value.exceptions;
        return {value.value};
    }
    case OpCode::ArmFPTernary: case OpCode::ArmFPUnary:
    case OpCode::ArmFPConvert: case OpCode::ArmFPCompare: {
        const auto index = op == OpCode::ArmFPTernary ? 7 : op == OpCode::ArmFPCompare ? 5 : 3;
        if (EvaluateFPValues(&result, input, w[index], state.fpcr, &state.fpsr))
            throw WA_ERR_NOTSUP;
        return result;
    }
    default: throw WA_ERR_NOTSUP;
    }
}

} // namespace

extern "C" {

#define WA_JIT_MMU(bits, word, carrier)                                                      \
    EMSCRIPTEN_KEEPALIVE carrier wa_dbt_jit_read##bits(GuestCpu* cpu, uint64_t address,        \
                                                       uint64_t) {                           \
        return ReadMmu<word>(*cpu, address);                                                  \
    }                                                                                       \
    EMSCRIPTEN_KEEPALIVE void wa_dbt_jit_write##bits(GuestCpu* cpu, uint64_t address,          \
                                                     carrier value, uint64_t) {              \
        WriteMmu(*cpu, address, static_cast<word>(value));                                     \
    }
WA_JIT_MMU(8, uint8_t, uint32_t)
WA_JIT_MMU(16, uint16_t, uint32_t)
WA_JIT_MMU(32, uint32_t, uint32_t)
WA_JIT_MMU(64, uint64_t, uint64_t)
#undef WA_JIT_MMU

EMSCRIPTEN_KEEPALIVE uint64_t wa_dbt_jit_read128(GuestCpu* cpu, uint64_t address, uint64_t) {
    const auto value = ReadMmu<Block128>(*cpu, address);
    cpu->run.aux_return_hi = value.high;
    return value.low;
}

EMSCRIPTEN_KEEPALIVE void wa_dbt_jit_write128(GuestCpu* cpu, uint64_t address, uint64_t low,
                                             uint64_t high, uint64_t) {
    WriteMmu(*cpu, address, Block128{low, high});
}

EMSCRIPTEN_KEEPALIVE uint64_t wa_dbt_jit_helper(GuestCpu* cpu, uint32_t id, uint32_t opcode,
                                               uint64_t pc, uint64_t a, uint64_t b, uint64_t c,
                                               uint64_t d, uint64_t e, uint64_t f, uint64_t g,
                                               uint64_t h) {
    auto& active = *cpu->jit_access;
    const auto arch = active.dbt.arch;
    const auto op = static_cast<OpCode>(opcode);
    if (id == static_cast<uint32_t>(JitSymbol::ArmLambdaBridge) && arch == WA_ARCH_ARM64 &&
        b == rt::backend::wasm::abi::ForegroundArm64ExclusiveId) {
        const auto access = active.exclusive;
        if (a || op != OpCode::CallLambda || !access.call || c > UINT32_MAX) {
            RecordFault(*cpu, WA_ERR_NOTSUP, pc, NativeExit::FPEnvironment);
            return 0;
        }
        uint64_t value = 0;
        const FastHostCall host{active.dbt, active.memory, active.tlb, nullptr};
        const auto status = access.call(access.context, host, static_cast<uint32_t>(c), d, e, value);
        if (status != WA_OK) RecordFault(*cpu, status, Counters(active.dbt).last_fault_address, NativeExit::MemoryFault);
        return value;
    }
    const uint64_t words[]{a, b, c, d, e, f, g, h};
    Block128 result{};
    try {
        switch (static_cast<JitSymbol>(id)) {
        case JitSymbol::ArmLambdaBridge: {
            void* state = arch == WA_ARCH_ARM32 ? static_cast<void*>(&cpu->arm32) : &cpu->arm64;
            if (a || CallNumericLambda<true>(arch, state, opcode, b, c, d, e, result.low) != WA_OK)
                throw WA_ERR_NOTSUP;
            break;
        }
        case JitSymbol::GuestSystemQuery: {
            const auto query = rt::x86::QueryGuestSystem(a, 0);
            result = {query.lower, query.upper};
            break;
        }
        case JitSymbol::Crypto:
            result = Crypto(op, words);
            break;
        case JitSymbol::ArmFPBinary: case JitSymbol::ArmFPValues:
        case JitSymbol::X64FusedMultiplyAdd:
            if (arch != WA_ARCH_ARM64) throw WA_ERR_NOTSUP;
            result = Arm64FP(cpu->arm64, op, words);
            break;
        default:
            throw WA_ERR_NOTSUP;
        }
    } catch (...) {
        RecordFault(*cpu, WA_ERR_NOTSUP, pc, NativeExit::FPEnvironment);
    }
    cpu->run.aux_return_hi = result.high;
    return result.low;
}

} // extern "C"

namespace {

template <class... Imports>
consteval std::string_view JitImportSignatures() {
    return __PRETTY_FUNCTION__;
}

consteval uint64_t BuildJitCacheAbi(bool shared_memory, std::span<const uint8_t> dispatcher) {
    // Generated units access the run context, guest registers and SoftMMU directly.
    constexpr auto layout = std::to_array<uint64_t>({
        WA_ABI_VERSION, WA_PAGE_SHIFT, softmmu::Iotlb::kSlabBits, softmmu::kAddressLimit,
        WA_HOST_STUB_BASE, WA_HOST_STUB_STRIDE, WA_HOST_STUB_LIMIT,
        sizeof(GuestCpu::run), offsetof(GuestCpu, run.l1_offset), offsetof(GuestCpu, run.dispatches),
        offsetof(GuestCpu, run.iotlb_read_offset), offsetof(GuestCpu, run.iotlb_write_offset),
        offsetof(GuestCpu, run.exit_subcode), offsetof(GuestCpu, run.fault_address),
        offsetof(GuestCpu, run.aux_return_hi), offsetof(GuestCpu, run.slice_ticks),
        sizeof(Arm32State), offsetof(Arm32State, r), offsetof(Arm32State, pc), offsetof(Arm32State, fpscr),
        sizeof(Arm64State), offsetof(Arm64State, gprs), offsetof(Arm64State, pc), offsetof(Arm64State, q),
        offsetof(Arm64State, packed_flags), offsetof(Arm64State, fpcr), offsetof(Arm64State, fpsr),
        offsetof(Arm64State, reservation_valid),
        rt::ExitValue(NativeExit::UnsupportedAtomic), rt::ExitValue(NativeExit::StateService),
        rt::ExitValue(NativeExit::Syscall), rt::ExitValue(NativeExit::GuestEvents),
        uint32_t(NativeExit::MemoryFault), uint32_t(NativeExit::FPEnvironment),
        rt::backend::wasm::abi::ForegroundArm64NumericId, rt::backend::wasm::abi::ForegroundArm64ExclusiveId,
        uint32_t(OpCode::CallLambda), uint32_t(OpCode::VecAesEnc), uint32_t(OpCode::VecAesEncLast),
        uint32_t(OpCode::VecAesDec), uint32_t(OpCode::VecAesDecLast), uint32_t(OpCode::VecAesImc),
        uint32_t(OpCode::VecPclMul), uint32_t(OpCode::VecSha256Msg1), uint32_t(OpCode::VecSha256Msg2),
        uint32_t(OpCode::VecSha256Rnds2), uint32_t(OpCode::ArmFPBinary), uint32_t(OpCode::ArmFPBitUnary),
        uint32_t(OpCode::ArmScalarFP), uint32_t(OpCode::ArmScalarFMA), uint32_t(OpCode::ArmFPTernary),
        uint32_t(OpCode::ArmFPUnary), uint32_t(OpCode::ArmFPConvert), uint32_t(OpCode::ArmFPCompare),
    });
    constexpr auto imports = JitImportSignatures<
        decltype(wa_dbt_jit_read8), decltype(wa_dbt_jit_read16), decltype(wa_dbt_jit_read32),
        decltype(wa_dbt_jit_read64), decltype(wa_dbt_jit_read128), decltype(wa_dbt_jit_write8),
        decltype(wa_dbt_jit_write16), decltype(wa_dbt_jit_write32), decltype(wa_dbt_jit_write64),
        decltype(wa_dbt_jit_write128), decltype(wa_dbt_jit_helper)>();
    auto hash = MixJitHash(0xcbf29ce484222325ull, shared_memory);
    for (const auto value : layout) hash = MixJitHash(hash, value);
    for (const auto value : dispatcher) hash = MixJitHash(hash, value);
    for (const auto value : kAsciiCtype) hash = MixJitHash(hash, value);
    for (const auto value : kJitImportNames) hash = MixJitHash(hash, static_cast<uint8_t>(value));
    for (const auto value : kJitHelperSymbols) hash = MixJitHash(hash, value);
    for (const auto value : imports) hash = MixJitHash(hash, static_cast<uint8_t>(value));
    for (const auto value : __clang_version__) hash = MixJitHash(hash, static_cast<uint8_t>(value));
    return hash;
}

} // namespace

uint64_t NativeJitCacheAbi(bool shared_memory) noexcept {
    constexpr auto shared = BuildJitCacheAbi(true, kSharedDispatcher);
    constexpr auto unshared = BuildJitCacheAbi(false, kUnsharedDispatcher);
    return shared_memory ? shared : unshared;
}

extern "C" EMSCRIPTEN_KEEPALIVE uint64_t wa_dbt_jit_cache_abi() {
    return NativeJitCacheAbi(JitMemoryIsShared());
}

struct WasmJit::DispatchCache {
    std::vector<JitDispatchEntry> entries;
    unsigned next = 1;
    Dispatcher dispatch = nullptr;
    bool initialized = false;

    void ReserveSlot() {
        // Keep linear probes short and start small for the 256 MiB module.
        const auto capacity = entries.empty() ? 0 : entries.size() - 1;
        if (next <= capacity / 2) return;
        const auto grown = capacity ? capacity * 2 : 1024;
        std::vector<JitDispatchEntry> table(grown + 1);
        table.front().slot = (grown - 1) << kJitDispatchEntryShift;
        for (size_t index = 1; index < entries.size(); ++index) {
            const auto& entry = entries[index];
            if (entry.slot) FindJitDispatchEntry(table.data(), entry.pc) = entry;
        }
        entries.swap(table);
    }

    void Clear() {
        std::fill(entries.begin() + 1, entries.end(), JitDispatchEntry{});
        next = 1;
        dispatch = nullptr;
        initialized = false;
    }
};

WasmJit::WasmJit(wa_dbt& dbt)
    : dbt_(dbt), shared_memory_(JitMemoryIsShared()) {
    softmmu::CpuAccess memory(dbt_.mmu);
    code_generation_ = memory.CodeGeneration();
    BindEarlyJitPcs(&dbt_, early_pcs_.data(), kEarlyPcBits - 1);
}

WasmJit::~WasmJit() {
    UnbindEarlyJitPcs(&dbt_);
    if (cache_) ClearJitUnits(&dbt_, cache_->next);
}

std::span<const WasmJit::Heat, 4> WasmJit::Bucket(uint64_t pc) const noexcept {
    return std::span<const Heat, 4>{heat_.data() + (JitDispatchHash(pc) & (heat_.size() - 4)), 4};
}

std::span<WasmJit::Heat, 4> WasmJit::Bucket(uint64_t pc) noexcept {
    return std::span<Heat, 4>{const_cast<Heat*>(std::as_const(*this).Bucket(pc).data()), 4};
}

bool WasmJit::MayHaveCachedUnit(uint64_t pc) const noexcept {
    if (!early_pcs_[0]) return false;
    // Match BindEarlyJitPcs. A hit still requires the generation or code hash.
    const auto lo = uint32_t(pc), hi = uint32_t(pc >> 32);
    const auto first = ((lo >> 1) ^ hi) * 0x9e3779b1u & (kEarlyPcBits - 1);
    const auto second = ((((lo >> 9) ^ lo ^ hi) * 0x85ebca6bu) ^ (lo >> 17)) & (kEarlyPcBits - 1);
    const auto contains = [&](uint32_t bit) {
        return early_pcs_[1 + (bit >> 5)] & (uint32_t{1} << (bit & 31));
    };
    return contains(first) && contains(second);
}

bool WasmJit::Observe(uint64_t pc, bool deadline_worker, bool reactor_worker) noexcept {
    if (disabled_) return false;
    const auto address = dbt_.arch == WA_ARCH_ARM32 ? uint64_t(uint32_t(pc)) : pc;
    if (address < kMinJitCodeAddress || address >= WA_HOST_STUB_BASE || (pc & kProbedCache)) return false;
    if (Ready(pc)) return true;
    // A burst can heat many short-lived entries. Spend synchronous compilation
    // time on tight loops, especially when a TLS reactor needs to make progress.
    const auto threshold = reactor_worker ? kReactorHot : deadline_worker ? kDeadlineHot : kHot;
    Heat* coolest = nullptr;
    for (auto& entry : Bucket(pc)) {
        if ((entry.pc & ~kProbedCache) == pc) {
            if (entry.hits == kRejected) return false;
            if (entry.hits == kProbeCache) return true;
            if (entry.hits < threshold) ++entry.hits;
            return entry.hits >= threshold;
        }
        if (!coolest || (entry.hits != kRejected && entry.hits < coolest->hits)) coolest = &entry;
    }
    const bool probe = MayHaveCachedUnit(pc);
    *coolest = {pc, probe ? kProbeCache : uint8_t{1}};
    return probe || threshold == 1;
}

bool WasmJit::Ready(uint64_t pc) const noexcept {
    return cache_ && !cache_->entries.empty() && FindJitDispatchEntry(cache_->entries.data(), pc).slot;
}

void WasmJit::WarmAtomicPage(softmmu::CpuAccess& memory, uint64_t address, size_t size) noexcept {
    if (tlb_) memory.FillIotlb(*tlb_, address, size, WA_PROT_READ | WA_PROT_WRITE);
}

bool WasmJit::Prepare(uint64_t pc, bool shared_only) {
    if (Ready(pc)) return true;
    auto bucket = Bucket(pc);
    auto entry = std::ranges::find_if(bucket, [pc](const Heat& heat) { return (heat.pc & ~kProbedCache) == pc; });
    if (entry == bucket.end()) return false;
    const bool probe_only = entry->hits == kProbeCache;
    if ((!probe_only && entry->hits < kHot) || entry->hits == kRejected || preparing_) return false;
    struct Preparing {
        bool& active;
        ~Preparing() { active = false; }
    } guard{preparing_};
    preparing_ = true;
    const auto generation = softmmu::CpuAccess(dbt_.mmu).CodeGeneration();
    if (code_generation_ != generation) {
        if (cache_ && cache_->initialized) {
            ClearJitUnits(&dbt_, cache_->next);
            cache_->Clear();
        }
        code_generation_ = generation;
        const auto heat = entry->hits;
        heat_.fill({});
        *entry = {pc, heat};
    }
    if (probe_only) entry->hits = 1;
    const auto start = Clock::now();
    Clock::duration emit_time{};
    auto* profile = BootProfile::active;
    bool installed = false;
    std::span<const uint8_t> bytes;
    const auto record = [&] {
        using Milliseconds = std::chrono::duration<double, std::milli>;
        const auto elapsed = Clock::now() - start;
        const auto update = [&](auto& stats) {
            stats.jit_compile_ms += Milliseconds(elapsed).count();
            stats.jit_compile_failures += !installed;
            stats.wasm_units_compiled += installed && !bytes.empty();
            if (installed) stats.wasm_bytes_emitted += bytes.size();
        };
        update(Counters(dbt_).stats);
        if (profile) {
            update(profile->dbt_stats);
            profile->dbt_stats.jit_emit_ms += Milliseconds(emit_time).count();
            profile->dbt_stats.jit_install_ms += Milliseconds(elapsed - emit_time).count();
        }
    };
    try {
        unsigned slot = 0;
        const auto select_slot = [&]() {
            if (!tlb_) tlb_ = std::make_unique<softmmu::Iotlb>(dbt_.mmu);
            if (!cache_) cache_ = std::make_unique<DispatchCache>();
            cache_->ReserveSlot();
            if (!cache_->initialized) {
                slot = 0;
                const auto dispatcher = shared_memory_ ? std::span<const uint8_t>(kSharedDispatcher) :
                                                         std::span<const uint8_t>(kUnsharedDispatcher);
                const auto dispatch_slot = InitJitUnits(&dbt_, dispatcher.data(), dispatcher.size(),
                    kJitImportNames, sizeof(kJitImportNames) - 1, kJitHelperSymbols.data(), kJitHelperSymbols.size());
                if (!dispatch_slot) return false;
                if (dispatch_slot > 0) cache_->dispatch = reinterpret_cast<Dispatcher>(dispatch_slot);
                cache_->initialized = true;
            }
            slot = cache_->next;
            return true;
        };
        auto* pool = dbt_.native_workers.get();
        const auto install_entry = [&] {
            FindJitDispatchEntry(cache_->entries.data(), pc) = {pc, slot};
            ++cache_->next;
            ++Counters(dbt_).jit_units_installed;
            *entry = {};
        };
        const bool possibly_cached = probe_only || MayHaveCachedUnit(pc);
        if (pool && possibly_cached && HasSharedJitUnit(&dbt_, generation, pc) && select_slot() &&
            InstallSharedJitUnit(&dbt_, slot, generation, pc)) {
            install_entry();
            return true;
        }
        if (shared_only) {
            if (!probe_only) entry->hits = 1;
            return false;
        }
        const auto capabilities = JitCacheCapabilities(&dbt_);
        if (probe_only && kHot != 1 && !(capabilities & LookupCache)) return false;
        const bool can_store = capabilities & (StoreLocalCache | StoreOwnerCache);
        WasmCodeRegion code;
        const auto abi = NativeJitCacheAbi(shared_memory_);
        std::optional<bool> pinned;
        uint64_t hash = 0;
        const auto pin = [&] {
            if (!pinned) {
                pinned = PinForegroundWasmCode(dbt_, pc, code) == WA_OK;
                if (*pinned && capabilities) hash = JitCodeHash(dbt_, abi, pc, code);
            }
            return *pinned;
        };
        if ((capabilities & LookupCache) && (possibly_cached || (capabilities & UnindexedCache)) &&
            !(entry->pc & kProbedCache) && pin() && select_slot()) {
            if (LookupCachedJitUnit(&dbt_, pc, hash, abi, slot)) {
                installed = true;
                install_entry();
                if (pool && pool->ClaimJit(pc, generation)) PublishSharedJitUnit(&dbt_, generation, pc, hash, abi, nullptr, 0);
                record();
                return true;
            }
            entry->pc |= kProbedCache;
        }
        // A cache miss leaves the entry at its normal compilation threshold.
        if (probe_only && kHot != 1) return false;
        if (pool && !pool->ClaimJit(pc, generation)) return false;
        struct Compilation {
            NativeWorkers* pool;
            uint64_t pc, generation;
            bool& installed;
            ~Compilation() {
                if (pool) pool->FinishJit(pc, generation, installed);
            }
        } claim{pool, pc, generation, installed};
        if (pin()) {
            const auto emit_start = profile ? Clock::now() : Clock::time_point{};
            bytes = CompileForegroundWasm(dbt_, pc, code, shared_memory_, scratch_);
            if (profile) emit_time = Clock::now() - emit_start;
            if (!bytes.empty() && select_slot())
                installed = InstallJitUnit(&dbt_, slot, bytes.data(), bytes.size(), can_store);
            if (installed) {
                install_entry();
                const bool persist = can_store && generation == softmmu::CpuAccess(dbt_.mmu).CodeGeneration();
                if (pool) {
                    const auto published = persist && (capabilities & StoreOwnerCache) ? bytes : std::span<const uint8_t>{};
                    PublishSharedJitUnit(&dbt_, code_generation_, pc, hash, abi, published.data(), published.size());
                }
                if (persist && (capabilities & StoreLocalCache))
                    StoreCachedJitUnit(&dbt_, pc, hash, bytes.data(), bytes.size());
            }
        }
    } catch (const std::bad_alloc&) {
        if (!tlb_ || !cache_) disabled_ = true;
        if (probe_only && !installed) return false;
    }
    if (!installed) *entry = {pc, kRejected};
    record();
    return installed;
}

JitRunResult WasmJit::Run(GuestCpu& cpu, uint64_t pc, uint32_t budget, softmmu::CpuAccess& memory,
                           const GuestWait* caller_wait, JitExclusiveAccess exclusive) {
    const auto generation = memory.CodeGeneration();
    if (code_generation_ != generation) {
        const auto next_slot = cache_->next;
        cache_->Clear();
        ClearJitUnits(&dbt_, next_slot);
        code_generation_ = generation;
        heat_.fill({});
        return {};
    }

    ActiveJitAccess active{dbt_, memory, *tlb_, caller_wait, exclusive};
    cpu.jit_access = &active;
    cpu.jit_fast_calls = 0;
    cpu.jit_inline_host_calls = 0;
    auto* profile = BootProfile::active;
    const auto& thread = *CurrentThread(dbt_);
    std::optional<InlineCtypeStubs> ctype_snapshot;
    cpu.jit_ctype = ((profile && profile->collect_hotspots) || thread.jump_buffer || thread.jump_value ||
                     (caller_wait && caller_wait->ready)) ? nullptr : &dbt_.InlineCtypeForDispatch(ctype_snapshot);
    cpu.run = {
        .l1_offset = reinterpret_cast<uintptr_t>(cache_->entries.data()),
        .iotlb_read_offset = reinterpret_cast<uintptr_t>(tlb_->ReadDirectory()),
        .iotlb_write_offset = reinterpret_cast<uintptr_t>(tlb_->WriteDirectory()),
        .slice_ticks = budget,
    };
    constexpr uint32_t kSamplePeriod = 128;
    // Sample chains to keep the host clock out of normal dispatch.
    profile_sequence_ = profile_sequence_ * 1664525u + 1013904223u;
    const bool sample = profile_sequence_ / (UINT32_MAX / kSamplePeriod + 1) == 0;
    const auto start = sample ? Clock::now() : Clock::time_point{};
    const int32_t arm32 = dbt_.arch == WA_ARCH_ARM32;
    uint64_t exit = UINT64_MAX;
    try {
        exit = cache_->dispatch ? cache_->dispatch(&cpu, pc, arm32) :
                                  CallCheckedDispatcher(&dbt_, &cpu, pc, arm32);
    } catch (...) {
        // A host callback can fail after a JIT store has committed.
    }
    cpu.jit_access = nullptr;
    cpu.jit_ctype = nullptr;

    const auto elapsed = sample ? std::chrono::duration<double, std::milli>(Clock::now() - start).count() : 0;
    const auto estimated = elapsed * kSamplePeriod;
    Counters(dbt_).stats.jit_entries += cpu.run.dispatches;
    Counters(dbt_).stats.jit_exec_ms += estimated;
    Counters(dbt_).stats.host_calls += cpu.jit_inline_host_calls;
    if (profile) {
        auto& stats = profile->dbt_stats;
        stats.jit_entries += cpu.run.dispatches;
        stats.jit_fast_host_calls += cpu.jit_fast_calls;
        stats.jit_inline_host_calls += cpu.jit_inline_host_calls;
        ++stats.jit_chains;
        stats.jit_direct_chains += cache_->dispatch != nullptr;
        stats.jit_atomic_fallbacks += exit == rt::ExitValue(NativeExit::UnsupportedAtomic);
        stats.jit_exec_samples += sample;
        stats.jit_exec_ms += estimated;
    }

    const uint32_t steps = budget - std::clamp<int64_t>(cpu.run.slice_ticks, 0, budget);
    if (exit == UINT64_MAX || cpu.run.exit_subcode == UINT32_MAX) active.status = WA_ERR_INTERNAL;
    if (cpu.run.exit_subcode && active.status == WA_OK) active.status = WA_ERR_FAULT;
    return {exit, steps, static_cast<uint32_t>(cpu.run.dispatches), cpu.jit_fast_calls, active.status};
}

} // namespace wa::dbt
#endif
