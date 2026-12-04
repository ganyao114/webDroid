#include "bionic_internal.h"
#include "elf_image.h"
#include "boot_profile.h"
#include "guest_callback.h"
#include "native_workers.h"
#include "resumable_host_call.h"
#include "wasm_jit.h"

#include "runtime/arch/arm32/numeric.h"
#include "runtime/arch/arm32/service.h"
#include "runtime/arch/arm64/service.h"
#include "runtime/arch/x86/flags.h"
#include "runtime/atomic_ops.h"
#include "runtime/backend/wasm/compile.h"
#include "runtime/exit.h"
#include "runtime/frontend/arm32/build_ir.h"
#include "runtime/frontend/arm32/interpreter.h"
#include "runtime/frontend/arm64/build_ir.h"
#include "runtime/frontend/arm64/instruction.h"
#include "runtime/frontend/arm64/interpreter.h"
#include "runtime/ir/optimize.h"
#include "softmmu_internal.h"

#ifdef __EMSCRIPTEN__
#include "runtime/arch/x86/vector_crypto.h"
#include <wasm_simd128.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <shared_mutex>
#include <type_traits>
#include <thread>
#include <utility>

#ifdef __EMSCRIPTEN__
namespace wa::dbt {

struct NativeCallbackFrame {
    std::shared_ptr<NativeCallbackFrame> parent;
    GuestCpu cpu;
    GuestCallback callback;
    GuestCallback::Call* call = nullptr;
    unsigned caller_depth = 0;
    bool returned = false;
};

} // namespace wa::dbt
#endif

namespace {

constinit std::atomic<uint32_t> next_sync_domain{1};
constinit std::array<std::atomic<bool>, UINT16_MAX + 1> sync_domains{};
thread_local const wa_dbt* current_dbt = nullptr;
thread_local wa::dbt::GuestThread* current_thread = nullptr;
thread_local std::optional<wa::dbt::Deadline> resumable_callback_turn;
#ifdef __EMSCRIPTEN__
thread_local wa::dbt::GuestThread* native_slice_thread = nullptr;
#endif

uint16_t AcquireSyncDomain() {
    auto start = next_sync_domain.load(std::memory_order_relaxed);
    const auto next = [](uint32_t domain) { return domain == UINT16_MAX ? 1u : domain + 1; };
    while (!next_sync_domain.compare_exchange_weak(start, next(start), std::memory_order_relaxed)) {}
    auto candidate = start;
    do {
        bool free = false;
        if (sync_domains[candidate].compare_exchange_strong(free, true, std::memory_order_acquire))
            return static_cast<uint16_t>(candidate);
        candidate = next(candidate);
    } while (candidate != start);
    throw std::bad_alloc();
}

} // namespace

wa::dbt::GuestThread* wa::dbt::CurrentThread(const wa_dbt& dbt) noexcept {
    return current_dbt == &dbt ? current_thread : &dbt.bionic->main;
}

wa::dbt::ScopedCurrentThread::ScopedCurrentThread(const wa_dbt& dbt, GuestThread& thread) noexcept
    : previous_dbt_(std::exchange(current_dbt, &dbt)),
      previous_thread_(std::exchange(current_thread, &thread)) {}

wa::dbt::ScopedCurrentThread::~ScopedCurrentThread() {
    current_dbt = previous_dbt_;
    current_thread = previous_thread_;
}

wa::dbt::ExecutionCounters& wa::dbt::Counters(wa_dbt& dbt) noexcept {
#ifdef __EMSCRIPTEN__
    if (auto* worker = CurrentNativeWorker(dbt)) return worker->counters;
#endif
    return dbt.foreground;
}

const wa::dbt::ExecutionCounters& wa::dbt::Counters(const wa_dbt& dbt) noexcept {
#ifdef __EMSCRIPTEN__
    if (auto* worker = CurrentNativeWorker(dbt)) return worker->counters;
#endif
    return dbt.foreground;
}

#ifdef __EMSCRIPTEN__
wa::dbt::WasmJit* wa::dbt::CurrentJit(wa_dbt& dbt) noexcept {
    if (auto* worker = CurrentNativeWorker(dbt)) return worker->jit.get();
    return dbt.wasm_jit.get();
}
#endif

wa_dbt::wa_dbt(wa_guest_arch_t arch, wa_softmmu_t* mmu)
    : arch(arch), mmu(mmu), bionic(std::make_unique<wa::dbt::BionicState>()),
      sync_domain(AcquireSyncDomain()) {
#ifdef __EMSCRIPTEN__
    bionic->browser_network = wa::dbt::BrowserSocketsEnabled();
#endif
}
wa_dbt::~wa_dbt() {
#ifdef __EMSCRIPTEN__
    wa::dbt::StopNativeWorkers(*this);
    wa::fd::posix_access_cache().invalidate();
#endif
    while (wa_kern_sync_destroy_namespace(wa::dbt::kSyncDomainMask, wa::dbt::SyncKey(*this, 0)) == WA_ERR_AGAIN) {}
    sync_domains[sync_domain].store(false, std::memory_order_release);
    heap.UnmapAll(*this);
    const auto unmap_stack = [&](const wa::dbt::GuestThread& thread) {
        if (thread.owns_stack && thread.stack_base)
            wa::softmmu::Unmap(mmu, thread.stack_base - WA_PAGE_SIZE, thread.stack_size + WA_PAGE_SIZE);
    };
    unmap_stack(bionic->main);
    for (const auto& [id, thread] : bionic->threads) unmap_stack(thread);
}

namespace {

using namespace wa::dbt;
using wa::BootProfile;
namespace rt = swift::runtime;
namespace ir = rt::ir;
namespace wasm = rt::backend::wasm;
using Arm32State = rt::arm32::GuestState;
using Arm64State = rt::arm64::GuestState;
using rt::frontend::StepKind;
using rt::ir::direct::AccessResult;
using rt::ir::direct::AccessStatus;

constexpr uint64_t kStackSearchTop = 0xfff00000;
constexpr uint64_t kTimeSlice = 8192;
#ifdef __EMSCRIPTEN__
constexpr uint64_t kWakeTimeSlice = 131072;
constexpr uint64_t kTimedWakeTimeSlice = 262144;
constexpr uint64_t kBrowserReactorTimeSlice = 1048576;
constexpr unsigned kIoBurstSlices = 64;
constexpr uint64_t kBrowserTimeSlice = 65536;
constexpr unsigned kBrowserIoBurstSlices = 32;
constexpr uint64_t kBrowserJitCheckInterval = 16384;
constexpr auto kBrowserWorkerSliceTime = std::chrono::microseconds(350);
constexpr auto kBrowserPlaybackSliceTime = std::chrono::milliseconds(1);
constexpr auto kBrowserIoSliceTime = std::chrono::milliseconds(2);
constexpr auto kBrowserDeadlineSliceTime = std::chrono::milliseconds(4);
constexpr auto kBrowserCheckpointInterval = std::chrono::milliseconds(8);
constexpr auto kBrowserCheckpointTurn = std::chrono::milliseconds(4);
constexpr auto kRecentEpollActivity = std::chrono::seconds(1);
constexpr auto kRecentSocketRead = std::chrono::milliseconds(32);
constexpr auto kRecentWorkerWake = std::chrono::milliseconds(250);
constexpr unsigned kConsecutivePlaybackSlices = 4;
#else
constexpr uint64_t kWakeTimeSlice = kTimeSlice;
constexpr unsigned kIoBurstSlices = 32;
#endif
constexpr unsigned kConsecutiveBoosts = 8;
constexpr auto kIoPollInterval = std::chrono::milliseconds(2);
constexpr auto kShortConditionWait = std::chrono::seconds(2);
constexpr uint64_t kCallBudget = 10'000'000;
constexpr uint64_t kInitializerBudget = 50'000'000;
// Keep the JNI watchdog finite while allowing a complete pass over large
// compressed libraries. Browser scheduling still checks its slice deadline.
constexpr uint64_t kJniMethodBudget = 2'000'000'000;
constexpr unsigned kMaxCallDepth = 64;

enum class JitCompilation { Enabled, ReadyOnly, SharedOnly, Reactor };

struct CallDepth {
    explicit CallDepth(unsigned& depth) : depth(depth) { ++depth; }
    ~CallDepth() { --depth; }
    unsigned& depth;
};

struct ScopedCallBudget {
    GuestThread& thread;
    uint64_t remaining;
    ScopedCallBudget(GuestThread& thread, uint64_t budget)
        : thread(thread), remaining(std::exchange(thread.steps_left, budget)) {}
    ~ScopedCallBudget() { thread.steps_left = remaining; }
};

uint64_t AlignDown(uint64_t address, uint64_t align) {
    return address & ~(align - 1);
}

uint64_t Arm32PC(uint64_t entry, uint32_t fpscr = 0) {
    return rt::arm32::Location::Make(static_cast<uint32_t>(entry & ~uint64_t{1}), entry & 1, 0,
                                     fpscr)
        .Key();
}

bool ValidEntry(wa_guest_arch_t arch, uint64_t entry) {
    if (entry >= wa::softmmu::AddressLimit(arch) || entry == WA_EXIT_SENTINEL_PC)
        return false;
    return (entry & 3) == 0 || (arch == WA_ARCH_ARM32 && (entry & 1));
}

bool IsSyntheticPc(uint64_t address) {
    return address >= WA_HOST_STUB_BASE && address < wa::softmmu::kAddressLimit;
}

int32_t EnsureStack(wa_dbt& dbt, GuestThread& thread) {
    if (thread.stack_base)
        return WA_OK;
    const auto span = thread.stack_size + WA_PAGE_SIZE;
    for (auto base = kStackSearchTop - span; base >= kHeapLimit; base -= span) {
        auto status = wa_softmmu_map_guard(dbt.mmu, base, WA_PAGE_SIZE);
        if (status == WA_ERR_EXIST)
            continue;
        if (status != WA_OK)
            return status;
        status = wa_softmmu_map_anon(dbt.mmu, base + WA_PAGE_SIZE, thread.stack_size,
                                     WA_PROT_READ | WA_PROT_WRITE);
        if (status == WA_OK) {
            thread.stack_base = base + WA_PAGE_SIZE;
            return WA_OK;
        }
        wa::softmmu::Unmap(dbt.mmu, base, WA_PAGE_SIZE);
        if (status != WA_ERR_EXIST)
            return status;
    }
    return WA_ERR_NOMEM;
}

// Scalar fallbacks and generated shared-memory Wasm use the same host atomics.
template <typename Function>
void WithAtomicWord(uint8_t* bytes, unsigned size, Function&& function) {
    switch (size) {
    case 1: function(reinterpret_cast<uint8_t*>(bytes)); break;
    case 2: function(reinterpret_cast<uint16_t*>(bytes)); break;
    case 4: function(reinterpret_cast<uint32_t*>(bytes)); break;
    default: function(reinterpret_cast<uint64_t*>(bytes)); break;
    }
}

wa::FutexMutex& WideAtomicLock(const void* address) {
    static std::array<wa::FutexMutex, wa::kStripeCount> stripes;
    return stripes[wa::hash_address(reinterpret_cast<uintptr_t>(address) / 16) % stripes.size()];
}

struct ExecutionMemory {
    wa_dbt& dbt;
    int32_t status = WA_OK;
    uint64_t fault_address = 0;
    wa::softmmu::CpuAccess* batch = nullptr;
    const wa::softmmu::PageBytes* code_page = nullptr;
    uint64_t code_base = 0;
    uint64_t code_epoch = 0;
    uint64_t fast_instructions = 0;
    size_t blocks_executed = 0;
#ifdef __EMSCRIPTEN__
    WasmJit* observe_jit = nullptr;
    bool deadline_jit = false;
    bool reactor_jit = false;
#endif

    AccessResult Record(wa::softmmu::Access access) {
        if (access.status != WA_OK) {
            status = access.status;
            fault_address = access.fault_address;
        }
        return {access.status == WA_OK ? AccessStatus::Completed : AccessStatus::Fault,
                access.fault_address, access.code_changed};
    }

    static rt::frontend::CodeReadResult Fetch(void* opaque, uint64_t address,
                                              std::span<uint8_t> bytes) noexcept {
        auto& memory = *static_cast<ExecutionMemory*>(opaque);
        const auto status = CheckMappedAccess(&memory.dbt, address, bytes.size(), WA_PROT_EXEC);
        const auto access = status != WA_OK ? wa::softmmu::Access{status, address} :
            memory.batch ? memory.batch->Read(address, bytes, WA_PROT_EXEC) :
                           wa::softmmu::Read(memory.dbt.mmu, address, bytes, WA_PROT_EXEC);
        return {memory.Record(access), access.status == WA_OK ? bytes.size() : 0};
    }

    static AccessResult Read(void* opaque, uint64_t address, std::span<uint8_t> bytes,
                             bool) noexcept {
        auto& memory = *static_cast<ExecutionMemory*>(opaque);
        const auto status = CheckMappedAccess(&memory.dbt, address, bytes.size(), WA_PROT_READ);
        if (status != WA_OK) return memory.Record({status, address});
        return memory.Record(memory.batch ? memory.batch->Read(address, bytes, WA_PROT_READ) :
            wa::softmmu::Read(memory.dbt.mmu, address, bytes));
    }

    static AccessResult Write(void* opaque, uint64_t address, std::span<const uint8_t> bytes,
                              bool) noexcept {
        auto& memory = *static_cast<ExecutionMemory*>(opaque);
        const auto status = CheckMappedAccess(&memory.dbt, address, bytes.size(), WA_PROT_WRITE);
        if (status != WA_OK) return memory.Record({status, address});
        return memory.Record(memory.batch ? memory.batch->Write(address, bytes) :
            wa::softmmu::Write(memory.dbt.mmu, address, bytes));
    }

    static AccessResult Atomic(void* opaque, const rt::AtomicRequest& request,
                               rt::AtomicValue& observed) noexcept {
        if (!rt::atomic::ValidRequest(request)) return {AccessStatus::UnsupportedBeforeAccess};
        auto& memory = *static_cast<ExecutionMemory*>(opaque);
        const auto address = request.address;
        const auto size = request.bits / 8;
        constexpr auto permissions = WA_PROT_READ | WA_PROT_WRITE;
        const auto status = CheckMappedAccess(&memory.dbt, address, size, permissions);
        if (status != WA_OK) return memory.Record({status, address});
        if (address & (size - 1)) return memory.Record({WA_ERR_FAULT, address});

        std::optional<wa::softmmu::CpuAccess> lock;
        if (!memory.batch) lock.emplace(memory.dbt.mmu);
        auto& batch = memory.batch ? *memory.batch : *lock;
        struct Operation {
            const rt::AtomicRequest& request;
            rt::AtomicValue& observed;
        } operation{request, observed};
        const auto written = batch.AtomicBytes(address, size, true, &operation, [](void* context, uint8_t* bytes) {
            auto& [request, observed] = *static_cast<Operation*>(context);
            const auto size = request.bits / 8;
            observed = {};
            const auto replacement = [&](auto old) {
                return rt::atomic::Pair(rt::atomic::Replacement(request, rt::atomic::Bits(old)));
            };
            if (size == 16) {
                std::lock_guard lock(WideAtomicLock(bytes));
                std::memcpy(&observed, bytes, size);
                const auto next = replacement(observed);
                std::memcpy(bytes, &next, size);
                return;
            }
            WithAtomicWord(bytes, size, [&]<typename Word>(Word* word) {
                auto old = __atomic_load_n(word, __ATOMIC_SEQ_CST);
                do {
                    observed.low = old;
                } while (!__atomic_compare_exchange_n(word, &old, static_cast<Word>(replacement(observed).low),
                                                        false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST));
            });
        });
#ifdef __EMSCRIPTEN__
        if (written.status == WA_OK && CurrentJit(memory.dbt))
            CurrentJit(memory.dbt)->WarmAtomicPage(batch, address, size);
#endif
        return memory.Record(written);
    }

    bool FetchArm64(uint64_t pc, uint32_t& word) {
        const auto base = AlignDown(pc, WA_PAGE_SIZE);
        if (!code_page || code_base != base || code_epoch != batch->MappingEpoch()) {
            const auto status = CheckMappedAccess(&dbt, pc, sizeof(word), WA_PROT_EXEC);
            const auto access = status == WA_OK ? batch->ExecutablePage(pc, code_page) :
                wa::softmmu::Access{status, pc};
            if (access.status != WA_OK) {
                Record(access);
                return false;
            }
            code_base = base;
            code_epoch = batch->MappingEpoch();
        }
        std::memcpy(&word, code_page->data() + (pc - base), sizeof(word));
        return true;
    }

    template <typename Services> Services Callbacks() {
        return {.opaque = this, .fetch = Fetch, .read = Read, .write = Write, .atomic = Atomic};
    }
};

uint64_t MaskBits(unsigned bits) { return bits == 64 ? UINT64_MAX : (uint64_t{1} << bits) - 1; }

uint64_t SignExtend(uint64_t value, unsigned bits) {
    const uint64_t sign = uint64_t{1} << (bits - 1);
    return ((value & MaskBits(bits)) ^ sign) - sign;
}

template <typename Word> Word ShiftArm64(Word value, unsigned kind, unsigned count) {
    switch (kind) {
    case 0: return value << count;
    case 1: return value >> count;
    case 2: return static_cast<std::make_signed_t<Word>>(value) >> count;
    default: return std::rotr(value, count);
    }
}

namespace Flags = rt::x86::flags;
constexpr uint64_t kNzcv = Flags::Sign | Flags::Zero | Flags::Carry | Flags::Overflow;

void SetArm64Flags(Arm64State& state, uint64_t result, uint64_t sign, bool carry, bool overflow) {
    state.packed_flags = (state.packed_flags & ~kNzcv) | (result & sign ? Flags::Sign : 0) |
        (result == 0 ? Flags::Zero : 0) | (carry ? Flags::Carry : 0) | (overflow ? Flags::Overflow : 0);
}

bool Arm64Condition(uint64_t flags, unsigned condition) {
    bool passes;
    switch (condition >> 1) {
    case 0: passes = Flags::GetZF(flags); break;
    case 1: passes = Flags::GetCF(flags); break;
    case 2: passes = Flags::GetSF(flags); break;
    case 3: passes = Flags::GetOF(flags); break;
    case 4: passes = Flags::GetCF(flags) && !Flags::GetZF(flags); break;
    case 5: passes = Flags::GetSF(flags) == Flags::GetOF(flags); break;
    case 6: passes = !Flags::GetZF(flags) && Flags::GetSF(flags) == Flags::GetOF(flags); break;
    default: return true;
    }
    return passes != bool(condition & 1);
}

using Arm64Family = swift::arm64::detail::Family;

struct Arm64Decoded {
    swift::arm64::Instruction instruction;
    uint64_t logical_immediate = 0;
    bool valid = false;
};

uint64_t Arm64LogicalImmediate(uint32_t word) {
    const unsigned width = word >> 31 ? 64 : 32;
    const unsigned length = std::bit_width(((word >> 16) & 64) | (~(word >> 10) & 63));
    if (length < 2) return 0;
    const unsigned size = 1u << (length - 1);
    const unsigned count = ((word >> 10) & (size - 1)) + 1;
    if (size > width || count == size) return 0;
    const unsigned rotation = (word >> 16) & (size - 1);
    auto bits = MaskBits(count);
    if (rotation) bits = ((bits >> rotation) | (bits << (size - rotation))) & MaskBits(size);
    for (unsigned filled = size; filled < width; filled *= 2) bits |= bits << filled;
    return bits;
}

#ifdef __EMSCRIPTEN__
v128_t AesMixColumns(v128_t value) {
    const auto next = wasm_i8x16_shuffle(value, value, 1, 2, 3, 0, 5, 6, 7, 4,
                                       9, 10, 11, 8, 13, 14, 15, 12);
    const auto pairs = wasm_v128_xor(value, next);
    const auto opposite = wasm_i8x16_shuffle(pairs, pairs, 2, 3, 0, 1, 6, 7, 4, 5,
                                           10, 11, 8, 9, 14, 15, 12, 13);
    const auto reduction = wasm_v128_and(wasm_i8x16_lt(pairs, wasm_i8x16_splat(0)),
                                        wasm_i8x16_splat(0x1b));
    // For each row, combine the other pair and twice the adjacent pair.
    return wasm_v128_xor(wasm_v128_xor(next, opposite),
                        wasm_v128_xor(wasm_i8x16_add(pairs, pairs), reduction));
}

bool ExecuteArm64Aes(uint32_t word, Arm64State& state) {
    using namespace rt::x86::crypto;
    const auto output = word & 31;
    const auto source = wasm_v128_load(state.q[(word >> 5) & 31]);
    v128_t result;
    switch (word & 0xfffffc00u) {
    case 0x4e284800u: // AESE
    case 0x4e285800u: { // AESD
        const auto keyed = wasm_v128_xor(wasm_v128_load(state.q[output]), source);
        const auto op = word & 0x1000 ? Operation::AesDecryptLast : Operation::AesEncryptLast;
        result = std::bit_cast<v128_t>(Execute(op, std::bit_cast<Block128>(keyed)));
        break;
    }
    case 0x4e286800u: // AESMC
        result = AesMixColumns(source);
        break;
    case 0x4e287800u: // AESIMC
        result = std::bit_cast<v128_t>(Execute(Operation::AesInverseMixColumns, std::bit_cast<Block128>(source)));
        break;
    default:
        return false;
    }
    wasm_v128_store(state.q[output], result);
    return true;
}

bool ExecuteArm64Vector(uint32_t word, Arm64State& state, ExecutionMemory& memory,
                        rt::frontend::StepResult& step) {
    const unsigned dest = word & 31, source = (word >> 5) & 31;
    const unsigned operand = (word >> 16) & 31;
    switch (word & 0xffe0fc00u) {
    case 0x0ee0e000u: // PMULL Vd.1Q, Vn.1D, Vm.1D
    case 0x4ee0e000u: { // PMULL2 Vd.1Q, Vn.2D, Vm.2D
        using namespace rt::x86::crypto;
        const auto a = std::bit_cast<Block128>(wasm_v128_load(state.q[source]));
        const auto b = std::bit_cast<Block128>(wasm_v128_load(state.q[operand]));
        const auto product = Execute(Operation::PolynomialMultiply, a, b, {}, word & (1u << 30) ? 0x11 : 0);
        wasm_v128_store(state.q[dest], std::bit_cast<v128_t>(product));
        return true;
    }
    case 0x4ea01c00u: // ORR Vd.16B, Vn.16B, Vm.16B
        wasm_v128_store(state.q[dest],
                        wasm_v128_or(wasm_v128_load(state.q[source]), wasm_v128_load(state.q[operand])));
        return true;
    case 0x6e201c00u: // EOR Vd.16B, Vn.16B, Vm.16B
        wasm_v128_store(state.q[dest],
                        wasm_v128_xor(wasm_v128_load(state.q[source]), wasm_v128_load(state.q[operand])));
        return true;
    case 0x4e001c00u: { // INS Vd.S[lane], Wn
        if ((operand & 7) != 4) return false;
        const uint32_t value = source == 31 ? 0 : static_cast<uint32_t>(state.gprs[source]);
        std::memcpy(reinterpret_cast<uint8_t*>(state.q[dest]) + (operand >> 3) * sizeof(value),
                    &value, sizeof(value));
        return true;
    }
    default:
        break;
    }

    if ((word & 0xffe08400u) == 0x6e000000u) { // EXT Vd.16B, Vn.16B, Vm.16B, #index
        const auto lanes = wasm_i8x16_const(0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15);
        const auto indices = wasm_i8x16_add(lanes, wasm_i8x16_splat((word >> 11) & 15));
        const auto upper = wasm_i8x16_sub(indices, wasm_i8x16_splat(16));
        const auto left = wasm_i8x16_swizzle(wasm_v128_load(state.q[source]), indices);
        const auto right = wasm_i8x16_swizzle(wasm_v128_load(state.q[operand]), upper);
        wasm_v128_store(state.q[dest], wasm_v128_or(left, right));
        return true;
    }

    // LD1/ST1 for a single 16-byte vector with an immediate post-increment.
    if ((word & 0xffbff000u) != 0x4c9f7000u) return false;
    const bool load = word & (1u << 22);
    const auto address = state.gprs[source];
    std::array<uint8_t, 16> data;
    if (!load) std::memcpy(data.data(), state.q[dest], data.size());
    const auto access = load ? ExecutionMemory::Read(&memory, address, data, false) :
        ExecutionMemory::Write(&memory, address, data, false);
    if (access.status != AccessStatus::Completed) {
        state.reservation_valid = 0;
        step.kind = StepKind::Fault;
        step.fault_address = access.fault_address;
        return true;
    }
    if (load) std::memcpy(state.q[dest], data.data(), data.size());
    else state.reservation_valid = 0;
    state.gprs[source] += data.size();
    step.code_changed = access.code_changed;
    return true;
}
#endif

// These instructions are already validated by SwiftVM's decoder.
// Unhandled forms use the same decoded instruction in the general interpreter.
bool ExecuteArm64Fast(const Arm64Decoded& decoded, Arm64State& state, ExecutionMemory& memory,
                      rt::frontend::StepResult& step) {
    const auto& instruction = decoded.instruction;
    const auto family = static_cast<Arm64Family>(instruction.FamilyCode());
    const uint32_t word = instruction.Word();
    const bool wide = word >> 31;
    const unsigned width = wide ? 64 : 32;
    const unsigned rd = word & 31, rn = (word >> 5) & 31, rm = (word >> 16) & 31;
    const auto read = [&](unsigned reg) { return reg == 31 ? uint64_t{0} : state.gprs[reg]; };
    const auto narrow = [](uint64_t value, bool wide) { return wide ? value : uint64_t(uint32_t(value)); };
    const auto shifted = [&](uint64_t value, unsigned kind, unsigned shift) -> uint64_t {
        return wide ? ShiftArm64(value, kind, shift) : ShiftArm64(uint32_t(value), kind, shift);
    };
    const auto pc = state.pc;
    uint64_t next = pc + 4;
    switch (family) {
#ifdef __EMSCRIPTEN__
    case Arm64Family::CryptoAES:
        if (!ExecuteArm64Aes(word, state)) return false;
        break;
#endif
    case Arm64Family::AddSubWithCarry: {
        const auto lhs = narrow(read(rn), wide);
        const auto operand = narrow(read(rm), wide);
        const auto rhs = word & (1u << 30) ? narrow(~operand, wide) : operand;
        const auto sum = narrow(lhs + rhs, wide);
        const bool carry_in = Flags::GetCF(state.packed_flags);
        const auto value = narrow(sum + carry_in, wide);
        if (word & (1u << 29)) {
            const auto sign = uint64_t{1} << (width - 1);
            const bool overflow = ((lhs ^ value) & (rhs ^ value) & sign) != 0;
            SetArm64Flags(state, value, sign, sum < lhs || value < sum, overflow);
        }
        if (rd != 31) state.gprs[rd] = value;
        break;
    }
    case Arm64Family::AddSubImmediate:
    case Arm64Family::AddSubShifted: {
        const bool immediate = family == Arm64Family::AddSubImmediate;
        const bool subtract = word & (1u << 30), flags = word & (1u << 29);
        const unsigned shift = immediate ? ((word >> 22) & 1) * 12 : (word >> 10) & 63;
        const unsigned kind = (word >> 22) & 3;
        if (!immediate && (shift >= width || kind == 3)) return false;
        const auto lhs = narrow(immediate ? state.gprs[rn] : read(rn), wide);
        const auto rhs = immediate ? uint64_t((word >> 10) & 4095) << shift : shifted(read(rm), kind, shift);
        const auto value = narrow(subtract ? lhs - rhs : lhs + rhs, wide);
        if (flags) {
            const uint64_t sign = uint64_t{1} << (width - 1);
            const auto overflow = (lhs ^ value) & (subtract ? lhs ^ rhs : ~(lhs ^ rhs)) & sign;
            SetArm64Flags(state, value, sign, subtract ? lhs >= rhs : value < lhs, overflow != 0);
        }
        if (rd != 31 || (immediate && !flags)) state.gprs[rd] = value;
        break;
    }
    case Arm64Family::LogicalImmediate:
    case Arm64Family::LogicalShifted: {
        const bool immediate = family == Arm64Family::LogicalImmediate;
        const unsigned op = (word >> 29) & 3, shift = (word >> 10) & 63;
        if (immediate ? decoded.logical_immediate == 0 : shift >= width) return false;
        auto rhs = immediate ? decoded.logical_immediate : shifted(read(rm), (word >> 22) & 3, shift);
        if (!immediate && (word & (1u << 21))) rhs = ~rhs;
        const auto lhs = read(rn);
        const auto value = narrow(op == 1 ? lhs | rhs : op == 2 ? lhs ^ rhs : lhs & rhs, wide);
        if (op == 3) SetArm64Flags(state, value, uint64_t{1} << (width - 1), false, false);
        if (rd != 31 || (immediate && op != 3)) state.gprs[rd] = value;
        break;
    }
    case Arm64Family::MoveWideImmediate: {
        const unsigned op = (word >> 29) & 3, shift = ((word >> 21) & 3) * 16;
        if (op == 1 || shift >= width) return false;
        const uint64_t immediate = uint64_t((word >> 5) & 65535) << shift;
        if (rd != 31) {
            const auto value = op == 0 ? ~immediate : op == 2 ? immediate :
                (state.gprs[rd] & ~(uint64_t{65535} << shift)) | immediate;
            state.gprs[rd] = narrow(value, wide);
        }
        break;
    }
    case Arm64Family::Bitfield: {
        const unsigned op = (word >> 29) & 3, start = rm | ((word >> 16) & 32), end = (word >> 10) & 63;
        if ((op != 0 && op != 2) || ((word >> 22) & 1) != wide || start >= width || end >= width) return false;
        const bool extract = end >= start;
        const unsigned bits = extract ? end - start + 1 : end + 1;
        const auto source = extract ? read(rn) >> start : read(rn);
        auto value = op == 0 ? SignExtend(source, bits) : source & MaskBits(bits);
        if (!extract) value <<= width - start;
        if (rd != 31) state.gprs[rd] = narrow(value, wide);
        break;
    }
    case Arm64Family::ConditionalSelect: {
        if (word & (1u << 11)) return false;
        const bool alternative = word & (1u << 30), increment = word & (1u << 10);
        const auto rhs = read(rm);
        const auto miss = alternative ? (increment ? -rhs : ~rhs) : rhs + increment;
        if (rd != 31) state.gprs[rd] = narrow(
            Arm64Condition(state.packed_flags, (word >> 12) & 15) ? read(rn) : miss, wide);
        break;
    }
    case Arm64Family::DataProcessing3Source: {
        const auto ra = (word >> 10) & 31;
        uint64_t value;
        switch (word & 0x7fe08000u) {
        case 0x1b000000: value = read(ra) + read(rn) * read(rm); break; // MADD
        case 0x1b008000: value = read(ra) - read(rn) * read(rm); break; // MSUB
        case 0x1b400000: // SMULH
            if (!wide || ra != 31) return false;
            value = uint64_t((__int128(int64_t(read(rn))) * int64_t(read(rm))) >> 64);
            break;
        case 0x1bc00000: // UMULH
            if (!wide || ra != 31) return false;
            value = uint64_t((__uint128_t(read(rn)) * read(rm)) >> 64);
            break;
        default: return false;
        }
        if (rd != 31) state.gprs[rd] = narrow(value, wide);
        break;
    }
    case Arm64Family::UnconditionalBranch:
        if (wide) state.gprs[30] = next;
        next = pc + SignExtend(word, 26) * 4;
        break;
    case Arm64Family::ConditionalBranch:
        if (word & (1u << 4)) return false;
        if (Arm64Condition(state.packed_flags, word & 15)) next = pc + SignExtend(word >> 5, 19) * 4;
        break;
    case Arm64Family::CompareBranch:
        if (bool(narrow(read(rd), wide)) == bool(word & (1u << 24))) next = pc + SignExtend(word >> 5, 19) * 4;
        break;
    case Arm64Family::TestBranch: {
        const unsigned bit = ((word >> 19) & 31) + 32 * wide;
        if (((read(rd) >> bit) & 1) == ((word >> 24) & 1)) next = pc + SignExtend(word >> 5, 14) * 4;
        break;
    }
    case Arm64Family::UnconditionalBranchToRegister: {
        constexpr uint32_t br = 0xd61f0000, blr = 0xd63f0000, ret = 0xd65f0000;
        const auto op = word & ~uint32_t(31 << 5);
        if (op != br && op != blr && op != ret) return false;
        const auto target = read(rn);
        if (op == blr) state.gprs[30] = next;
        next = target;
        break;
    }
    case Arm64Family::LoadStoreUnsignedOffset:
    case Arm64Family::LoadStoreUnscaledOffset:
    case Arm64Family::LoadStoreRegisterOffset:
    case Arm64Family::LoadStorePreIndex:
    case Arm64Family::LoadStorePostIndex: {
        if (word & (1u << 26)) return false; // SIMD and floating-point registers.
        const unsigned size = word >> 30, op = (word >> 22) & 3;
        if ((op >= 2 && size == 3) || (op == 3 && size == 2)) return false;
        const bool pre = family == Arm64Family::LoadStorePreIndex;
        const bool post = family == Arm64Family::LoadStorePostIndex;
        if ((pre || post) && rn == rd && rn != 31) return false;
        uint64_t offset;
        if (family == Arm64Family::LoadStoreUnsignedOffset) offset = uint64_t((word >> 10) & 4095) << size;
        else if (family == Arm64Family::LoadStoreRegisterOffset) {
            const unsigned extend = (word >> 13) & 7;
            const auto index = read(rm);
            if (extend == 2) offset = uint32_t(index);
            else if (extend == 6) offset = SignExtend(index, 32);
            else if (extend == 3 || extend == 7) offset = index;
            else return false;
            offset <<= (word & (1u << 12)) ? size : 0;
        } else offset = SignExtend(word >> 12, 9);
        const auto base = state.gprs[rn];
        const auto address = post ? base : base + offset;
        uint64_t data = op ? 0 : read(rd);
        auto bytes = std::span(reinterpret_cast<uint8_t*>(&data), size_t{1} << size);
        const auto access = op ? ExecutionMemory::Read(&memory, address, bytes, false) :
            ExecutionMemory::Write(&memory, address, bytes, false);
        if (access.status != AccessStatus::Completed) {
            state.reservation_valid = 0;
            step.kind = StepKind::Fault;
            step.fault_address = access.fault_address;
            return true;
        }
        if (op && rd != 31) {
            if (op >= 2) data = SignExtend(data, 8u << size);
            state.gprs[rd] = op == 3 ? uint32_t(data) : data;
        }
        if (!op) state.reservation_valid = 0;
        if (pre || post) state.gprs[rn] = base + offset;
        step.code_changed = access.code_changed;
        break;
    }
    case Arm64Family::LoadStorePairOffset:
    case Arm64Family::LoadStorePairNonTemporal:
    case Arm64Family::LoadStorePairPreIndex:
    case Arm64Family::LoadStorePairPostIndex: {
        const bool load = word & (1u << 22), vector = word & (1u << 26);
        const unsigned opc = word >> 30, second = (word >> 10) & 31;
        const bool pre = family == Arm64Family::LoadStorePairPreIndex;
        const bool post = family == Arm64Family::LoadStorePairPostIndex;
        if (opc == 3 || (!vector && opc == 1 && !load) || (load && rd == second) ||
            (!vector && (pre || post) && rn != 31 && (rn == rd || rn == second))) return false;
        const size_t element = vector ? size_t{4} << opc : opc == 2 ? 8 : 4;
        const auto base = state.gprs[rn];
        const auto offset = SignExtend(word >> 15, 7) * element;
        const auto address = post ? base : base + offset;
        // Retain the interpreter's element-by-element fault behavior across pages.
        if ((address & (WA_PAGE_SIZE - 1)) > WA_PAGE_SIZE - 2 * element) return false;
        std::array<uint8_t, 32> data{};
        const auto bytes = std::span(data).first(element * 2);
        if (!load) {
            if (vector) {
                std::memcpy(data.data(), state.q[rd], element);
                std::memcpy(data.data() + element, state.q[second], element);
            } else {
                const uint64_t first = read(rd), last = read(second);
                std::memcpy(data.data(), &first, element);
                std::memcpy(data.data() + element, &last, element);
            }
        }
        const auto access = load ? ExecutionMemory::Read(&memory, address, bytes, false) :
            ExecutionMemory::Write(&memory, address, bytes, false);
        if (access.status != AccessStatus::Completed) {
            state.reservation_valid = 0;
            step.kind = StepKind::Fault;
            step.fault_address = access.fault_address;
            return true;
        }
        if (!load) state.reservation_valid = 0;
        else if (vector) {
            std::memset(state.q[rd], 0, sizeof(state.q[rd]));
            std::memset(state.q[second], 0, sizeof(state.q[second]));
            std::memcpy(state.q[rd], data.data(), element);
            std::memcpy(state.q[second], data.data() + element, element);
        } else {
            const auto assign = [&](unsigned reg, size_t index) {
                if (reg == 31) return;
                uint64_t value = 0;
                std::memcpy(&value, data.data() + index, element);
                state.gprs[reg] = opc == 1 ? SignExtend(value, 32) : value;
            };
            assign(rd, 0);
            assign(second, element);
        }
        if (pre || post) state.gprs[rn] = base + offset;
        step.code_changed = access.code_changed;
        break;
    }
    default:
#ifdef __EMSCRIPTEN__
        if (!ExecuteArm64Vector(word, state, memory, step)) return false;
        if (step.kind == StepKind::Fault) return true;
        break;
#else
        return false;
#endif
    }
    step.instructions = 1;
    step.decoded_bytes = 4;
    step.next_pc = state.pc = next;
    return true;
}

rt::frontend::StepResult InterpretArm64Batch(Arm64State& state, ExecutionMemory& memory, size_t budget) {
    // Both the PC and the current instruction word must match. A cache entry can
    // be reused after remapping only if it decodes the same instruction.
    using DecodeCache = std::array<Arm64Decoded, 4096>;
#ifdef __EMSCRIPTEN__
    // The launcher has its own Wasm instance and does not need a native decode
    // cache until it actually executes an ARM64 guest.
    static thread_local std::unique_ptr<DecodeCache> lazy_cache;
    if (!lazy_cache) lazy_cache = std::make_unique<DecodeCache>();
    auto& cache = *lazy_cache;
#else
    static thread_local DecodeCache cache;
#endif
    const auto services = memory.Callbacks<swift::arm64::DirectServices>();
    rt::frontend::StepResult out;
    out.pc = out.next_pc = state.pc;
    size_t block_start = 0;
    for (size_t i = 0; i < budget; ++i) {
        const auto pc = state.pc;
        if (i && IsSyntheticPc(pc)) break;
#ifdef __EMSCRIPTEN__
        if (i && out.instructions == block_start && memory.observe_jit &&
            memory.observe_jit->Observe(pc, memory.deadline_jit, memory.reactor_jit))
            break;
#endif
        out.pc = out.next_pc = pc;
        if ((pc & 3) || pc > UINT64_MAX - 4) {
            out.kind = StepKind::InvalidEncoding;
            break;
        }
        uint32_t word;
        if (!memory.FetchArm64(pc, word)) {
            out.kind = StepKind::Fault;
            out.fault_address = memory.fault_address;
            break;
        }
        const auto bytes = std::bit_cast<std::array<uint8_t, 4>>(word);
        auto& entry = cache[((pc >> 2) ^ (pc >> 14)) & (cache.size() - 1)];
        if (!entry.valid || entry.instruction.PC() != pc || entry.instruction.Word() != word) {
            const auto decoded = swift::arm64::DecodeOne(bytes, pc);
            if (!decoded) {
                out.kind = StepKind::InvalidEncoding;
                break;
            }
            const auto family = static_cast<Arm64Family>(decoded.instruction.FamilyCode());
            entry = {decoded.instruction, family == Arm64Family::LogicalImmediate ? Arm64LogicalImmediate(word) : 0,
                     true};
        }
        rt::frontend::StepResult step{.pc = pc, .next_pc = pc};
        if (std::endian::native == std::endian::little && ExecuteArm64Fast(entry, state, memory, step)) {
            memory.fast_instructions += step.instructions;
        } else {
            step = swift::arm64::InterpretDecoded(entry.instruction, bytes, state, services);
        }
        out.instructions += step.instructions;
        out.decoded_bytes += step.decoded_bytes;
        out.next_pc = step.next_pc;
        out.code_changed |= step.code_changed;
        if (step.kind != StepKind::Completed) {
            out.kind = step.kind;
            out.service = step.service;
            out.fault_address = step.fault_address;
            break;
        }
        if (entry.instruction.Boundary()) {
            ++memory.blocks_executed;
            block_start = out.instructions;
        }
        if (step.code_changed) break;
    }
    memory.blocks_executed += out.instructions != block_start;
    return out;
}

#ifdef __EMSCRIPTEN__
bool IsResidencyCall(std::string_view reason) {
    return reason == "callback" || reason == "network" || reason == "graphics/media";
}

std::string_view ForegroundReason(const wa_dbt& dbt, bool builtin, std::string_view library,
                                  std::string_view name, const wa_host_call_ctx_t& call, bool on_pool) {
    if (library == "libdl.so") return "loader";
    if (library.starts_with("libEGL") || library.starts_with("libGLES") ||
        library == "libmediandk.so" || name.starts_with("ANativeWindow_")) return "graphics/media";
    if (!builtin) return "callback";

    constexpr std::string_view network[] = {
        "socket", "socketpair", "connect", "bind", "listen", "shutdown", "accept", "accept4",
        "getsockname", "getpeername", "send", "recv", "sendto", "recvfrom", "sendmsg", "recvmsg",
        "sendmmsg", "recvmmsg", "setsockopt", "getsockopt", "getaddrinfo", "android_getaddrinfofornet",
        "gethostbyname", "getnameinfo", "getifaddrs", "res_query", "res_search",
    };
    if (std::ranges::find(network, name) != std::end(network)) return "network";

    constexpr std::string_view paths[] = {
        "statfs", "statvfs", "opendir", "fdopendir", "closedir", "readdir", "readdir64",
        "rewinddir", "seekdir", "telldir", "getdents64", "mkdir", "mkdirat", "rmdir", "link",
        "linkat", "unlink", "unlinkat", "remove", "rename", "renameat", "renameat2", "readlink",
        "readlinkat", "__readlink_chk", "realpath", "truncate", "truncate64", "chmod", "fchmodat",
        "symlink", "symlinkat", "utime", "utimes", "utimensat", "chdir", "getcwd", "mkstemp",
        "mkstemp64", "mkstemps", "mkdtemp", "nftw", "scandir", "scandir64", "scandirat", "scandirat64",
        "fts_open", "fts_read", "fts_set", "fts_close", "tempnam", "tmpnam", "ttyname_r",
        "fopen", "fopen64", "freopen", "freopen64", "fdopen", "fclose", "tmpfile", "tmpfile64",
        "setmntent", "getmntent_r", "endmntent", "futimens", "fchmod",
        "fchown", "chown", "lchown", "fallocate", "fallocate64", "posix_fallocate", "posix_fallocate64",
        "sendfile", "sendfile64",
    };
    if (std::ranges::find(paths, name) != std::end(paths)) return "filesystem";
    if (!on_pool) {
        // These thunks check the mounted namespace or a pinned descriptor
        // before handing off. Account for their calls on a foreground slice.
        constexpr std::string_view file_paths[] = {
            "open", "open64", "creat", "creat64", "__open_2", "openat", "openat64", "__openat_2",
            "access", "faccessat", "faccessat2", "stat", "stat64", "lstat", "lstat64", "fstatat", "fstatat64",
        };
        if (std::ranges::find(file_paths, name) != std::end(file_paths)) return "filesystem";
        constexpr std::string_view files[] = {
            "read", "write", "readv", "writev", "__read_chk", "__write_chk", "pread", "pread64", "pwrite", "pwrite64",
            "__pread_chk", "__pread64_chk", "__pwrite_chk", "__pwrite64_chk", "lseek", "lseek64", "ftruncate",
            "ftruncate64", "fstat", "fstat64", "ioctl", "fsync", "fdatasync",
        };
        if (std::ranges::find(files, name) != std::end(files) ||
            ((name == "fcntl" || name == "fcntl64") && static_cast<int32_t>(call.args[1]) == WA_F_SETFL)) {
            const auto& wait = CurrentThread(dbt)->fd_wait;
            const auto descriptor = wait ? wait : wa::fd::get(dbt.bionic->fds.get(), call.args[0]);
            if ((name == "lseek" || name == "lseek64" || name == "fstat" || name == "fstat64") &&
                wa::fd::has_memfs_file(descriptor)) return {};
            const bool console_write = name == "write" || name == "writev" || name == "__write_chk";
            return DescriptorHandoffReason(descriptor, console_write);
        }
    }
    if ((name == "mmap" || name == "mmap64") && !(call.args[3] & 0x20)) return "filesystem";
    if (name == "msync" || name == "munmap") {
        const auto start = call.args[0], length = call.args[1];
        std::lock_guard lock(dbt.bionic->mmap_mutex);
        const auto& pages = dbt.bionic->map_pages;
        for (auto page = pages.lower_bound(start); page != pages.end() && page->first - start < length; ++page)
            if (page->second.shared) return "filesystem";
    }
    constexpr std::string_view descriptor_calls[] = {"fstatfs", "isatty", "tcgetattr", "tcsetattr", "flock"};
    if (std::ranges::find(descriptor_calls, name) != std::end(descriptor_calls))
        return DescriptorHandoffReason(wa::fd::get(dbt.bionic->fds.get(), call.args[0]));
    if (name == "raise" || name == "kill" || name == "sigsuspend" ||
        name == "__system_property_foreach" || name == "__system_property_read_callback")
        return "nested-callback";
    if (library == "liblog.so") return "console";
    constexpr std::string_view streams[] = {
        "fread", "fread_unlocked", "__fread_chk", "fwrite", "fwrite_unlocked", "fgetc", "fgetc_unlocked",
        "getc", "getc_unlocked", "__srget", "getchar", "fputc", "putc", "putc_unlocked",
        "__swbuf", "putchar", "ungetc", "getwc", "fgetwc", "fputwc", "ungetwc", "puts",
        "fputs", "fgets", "__fgets_chk", "getline", "fseek", "fseeko", "fseeko64", "ftell", "ftello",
        "ftello64", "fgetpos", "fgetpos64", "fsetpos", "fsetpos64", "rewind", "fflush", "feof",
        "ferror", "clearerr", "fileno", "setvbuf", "setbuf", "flockfile", "funlockfile", "ftrylockfile",
        "fprintf", "vfprintf", "printf", "vprintf", "fscanf", "vfscanf", "perror",
    };
    if (std::ranges::find(streams, name) != std::end(streams)) return "platform-stdio";
    if (name == "qsort_r" || name == "__cxa_finalize" ||
        name == "exit" || name == "__pthread_cleanup_pop") return "nested-callback";
    return {};
}
#endif

struct ForegroundSlice {
#ifdef __EMSCRIPTEN__
    bool allow_callbacks;
    uint64_t initial_steps;
    Deadline start;
    Deadline end;

    void Charge(GuestThread& thread, Deadline now) const noexcept {
        thread.foreground_residency.Charge(initial_steps - thread.steps_left, now - start);
    }

    bool ComputeLimitReached(const GuestThread& thread, Deadline now) const noexcept {
        return thread.foreground_residency.ComputeLimitReached(initial_steps - thread.steps_left, now - start);
    }

    void Restart(const GuestThread& thread, Deadline now) noexcept {
        initial_steps = thread.steps_left;
        start = now;
    }
#endif
};

int32_t InvokeHost(wa_dbt& dbt, uint64_t pc, uint64_t sp, wa_host_call_ctx_t& context,
                   [[maybe_unused]] ForegroundSlice* slice = nullptr) {
    const auto offset = pc - WA_HOST_STUB_BASE;
    const auto index = offset / WA_HOST_STUB_STRIDE;
    wa_host_symbol_fn function = nullptr;
    void* user = nullptr;
    std::string_view name, library;
    bool builtin, defer;
    bool worker_safe;
    {
        std::shared_lock lock(dbt.hosts_mutex);
        if (offset % WA_HOST_STUB_STRIDE || index >= dbt.hosts.size() || !dbt.hosts[index].function)
            return WA_ERR_FAULT;
        const auto& symbol = dbt.hosts[index];
        function = symbol.function;
        user = symbol.user;
        name = symbol.name;
        library = symbol.soname;
        builtin = symbol.builtin;
        defer = symbol.defer_with_callbacks;
        worker_safe = symbol.affinity == HostAffinity::WorkerSafe;
    }
    auto& thread = *CurrentThread(dbt);
#ifdef __EMSCRIPTEN__
    const bool on_pool = CurrentNativeWorker(dbt) != nullptr;
    const bool requires_callbacks = !builtin && defer && !worker_safe;
    const auto reason = !worker_safe && (on_pool || slice)
        ? ForegroundReason(dbt, builtin, library, name, context, on_pool) : std::string_view{};
    if (!reason.empty() && (on_pool || (slice && !slice->allow_callbacks && requires_callbacks))) {
        thread.defer_handoff = requires_callbacks;
        thread.handoff_symbol = std::string(reason) + ':' + std::string(name);
        return kThreadForeground;
    }
    if (!on_pool && !builtin && !worker_safe && dbt.on_thread_exit) {
        thread.needs_exit_hook = true;
    }
#endif
    if (!builtin && defer && !worker_safe && thread.resumable && dbt.defer_callbacks) {
        thread.callback_deferred = true;
        return kThreadParked;
    }
    struct RestoreStack {
        GuestThread& thread;
        uint64_t saved;
        ~RestoreStack() { thread.active_sp = saved; }
    } restore{thread, thread.active_sp};
    thread.active_sp = sp;
    ++Counters(dbt).stats.host_calls;
    context.sp = sp;
    const BootProfile::HostCall profile(name);
#ifdef __EMSCRIPTEN__
    const bool foreground_owner = !on_pool;
#else
    constexpr bool foreground_owner = true;
#endif
    const bool retry_managed = thread.wait.kind == WaitKind::ManagedCallback;
    const bool resumable_callback = foreground_owner && !builtin && defer && !worker_safe && thread.resumable &&
        thread.cpu && &thread != &dbt.bionic->main &&
        (retry_managed || (resumable_callback_turn && thread.wait.kind == WaitKind::None));
    const ResumableHostCall call{
        {&dbt, thread.id, [](void* owner, uint64_t id) {
            Wake(*static_cast<wa_dbt*>(owner), WaitKind::ManagedCallback, id, false);
        }},
        [](void* owner, Deadline until) {
            auto& dbt = *static_cast<wa_dbt*>(owner);
            ArmWait(dbt, WaitKind::ManagedCallback, CurrentThread(dbt)->id, until);
        },
#ifdef __EMSCRIPTEN__
        slice && resumable_callback_turn ? slice->end : resumable_callback_turn.value_or(kNoDeadline),
#else
        kNoDeadline,
#endif
        resumable_callback_turn.has_value(),
    };
    const ResumableHostCall::Scope resumable(resumable_callback ? &call : nullptr);
#ifdef __EMSCRIPTEN__
    const bool foreground_call = slice && !reason.empty();
    const bool playback_jni = foreground_call && library == "JNIEnv" && dbt.bionic->media_playing;
    const bool retry = thread.wait.kind != WaitKind::None;
    if (foreground_call) slice->Charge(thread, Clock::now());
#endif
    if (resumable_callback && retry_managed) {
        thread.wait = {};
#ifdef __EMSCRIPTEN__
        if (dbt.native_workers) dbt.native_workers->Disarm(thread);
#endif
    }
    int32_t status;
    try {
        status = function(&context, user);
#ifdef __EMSCRIPTEN__
        // A retried descriptor or guard operation can complete before it
        // calls Park again. Remove the registration for the previous wait.
        if (dbt.native_workers && thread.wait.kind == WaitKind::None && thread.wake_kind != WaitKind::None)
            dbt.native_workers->Disarm(thread);
#endif
#ifdef __EMSCRIPTEN__
    } catch (const FileHandoff& handoff) {
        thread.defer_handoff = false;
        thread.handoff_symbol = std::string(handoff.reason) + ':' + std::string(name);
        if (handoff.syscall) thread.handoff_symbol += '(' + std::to_string(handoff.syscall) + ')';
        return kThreadForeground;
#endif
    } catch (const ResumableHostCall::Parked&) {
        thread.callback_deferred = true;
        status = kThreadParked;
    } catch (const GuestFault& fault) {
        status = fault.status;
    }
#ifdef __EMSCRIPTEN__
    if (status == kThreadParked && native_slice_thread == &thread && thread.resumable && !on_pool) {
        // This trap still owns its wait. Retry it on the required worker.
        const bool managed_callback = thread.wait.kind == WaitKind::ManagedCallback;
        thread.foreground_wait = managed_callback || !reason.empty() || wa::fd::posix_fd(thread.fd_wait);
        thread.defer_handoff = thread.foreground_wait && (requires_callbacks || managed_callback);
    }
    if (foreground_call) {
        const auto now = Clock::now();
        // Keep nearby JNI calls on the VM owner. During playback, give the pool
        // back a thread as soon as its JNI calls are too far apart to promote.
        if (IsResidencyCall(reason)) thread.foreground_residency.NoteCall(now, retry, playback_jni);
        slice->Restart(thread, now);
    }
#endif
    return status;
}

struct JumpBuffer {
    uint64_t thread, depth, pc, signal_mask;
    uint64_t registers[13], vectors[8];
    uint32_t fp_control;
    bool save_mask;
};
static_assert(sizeof(JumpBuffer) <= 256);

template<class State> int32_t RestoreJump(wa_dbt& dbt, State& state) {
    auto& thread = *CurrentThread(dbt);
    const GuestMemory mem(dbt.mmu, dbt.arch);
    const auto saved = mem.Read<JumpBuffer>(thread.jump_buffer);
    if (saved.thread != thread.id || !saved.depth || saved.depth > thread.depth)
        return WA_ERR_FAULT;
    if (saved.depth < thread.depth) return kThreadJumped;
    const auto value = thread.jump_value;
    thread.jump_buffer = 0;
    thread.jump_value = 0;
    if (saved.save_mask) thread.signal_mask = saved.signal_mask;
    if constexpr (std::is_same_v<State, Arm32State>) {
        std::copy_n(saved.registers, 11, state.r + 4);
        for (size_t i = 0; i < 8; ++i)
            std::memcpy(state.q[4 + i / 2] + (i % 2) * 8, saved.vectors + i, 8);
        state.r[0] = value;
        state.fpscr = saved.fp_control;
    } else {
        std::copy_n(saved.registers, 13, state.gprs + 19);
        for (size_t i = 0; i < 8; ++i) std::memcpy(state.q[8 + i], saved.vectors + i, 8);
        state.gprs[0] = value;
        state.fpcr = saved.fp_control;
    }
    state.pc = saved.pc;
    state.reservation_valid = 0;
    return WA_OK;
}

template<class State> void SaveJump(wa_dbt& dbt, const State& state) {
    auto& thread = *CurrentThread(dbt);
    JumpBuffer saved{};
    saved.thread = thread.id;
    saved.depth = thread.depth;
    saved.pc = state.pc;
    saved.save_mask = thread.jump_save_mask;
    saved.signal_mask = thread.signal_mask;
    if constexpr (std::is_same_v<State, Arm32State>) {
        std::copy_n(state.r + 4, 11, saved.registers);
        for (size_t i = 0; i < 8; ++i)
            std::memcpy(saved.vectors + i, state.q[4 + i / 2] + (i % 2) * 8, 8);
        saved.fp_control = state.fpscr;
    } else {
        std::copy_n(state.gprs + 19, 13, saved.registers);
        for (size_t i = 0; i < 8; ++i) std::memcpy(saved.vectors + i, state.q[8 + i], 8);
        saved.fp_control = state.fpcr;
    }
    GuestMemory(dbt.mmu, dbt.arch).Write(std::exchange(thread.jump_buffer, 0), saved);
}

template<int SaveMask> void SetJump(wa_host_call_ctx_t& ctx) {
    auto& thread = *CurrentThread(*ctx.dbt);
    thread.jump_buffer = ctx.args[0];
    if (!thread.jump_buffer) throw GuestFault{WA_ERR_FAULT};
    thread.jump_save_mask = SaveMask == -1 ? ctx.args[1] != 0 : SaveMask != 0;
}

void LongJump(wa_host_call_ctx_t& ctx) {
    auto& thread = *CurrentThread(*ctx.dbt);
    thread.jump_buffer = ctx.args[0];
    thread.jump_value = uint32_t(ctx.args[1]);
    if (!thread.jump_value) thread.jump_value = 1;
    throw GuestFault{kThreadJumped};
}

int32_t RunHost(wa_dbt& dbt, uint64_t pc, Arm32State& state, ForegroundSlice* policy = nullptr) {
    wa_host_call_ctx_t context{};
    context.dbt = &dbt;
    context.mmu = dbt.mmu;
    context.arch = WA_ARCH_ARM32;
    context.fp_control = state.fpscr;
    // Android AAPCS32 passes single-precision scalar arguments in core registers.
    for (size_t i = 0; i < 4; ++i) {
        const auto bits = static_cast<uint32_t>(state.r[i]);
        context.args[i] = bits;
        context.fargs[i] = std::bit_cast<float>(bits);
    }
    const auto status = InvokeHost(dbt, pc, state.r[13], context, policy);
    if (CurrentThread(dbt)->jump_value) return RestoreJump(dbt, state);
    if (status != WA_OK && status != kThreadYielded)
        return status;
    state.fpscr = context.fp_control;
    state.r[0] = static_cast<uint32_t>(context.ret0);
    state.r[1] = static_cast<uint32_t>(context.ret1);
    if (context.has_float_ret)
        state.r[0] = std::bit_cast<uint32_t>(static_cast<float>(context.fret0));
    state.pc = Arm32PC(state.r[14], state.fpscr);
    state.reservation_valid = 0;
    if (CurrentThread(dbt)->jump_buffer) SaveJump(dbt, state);
#ifdef __EMSCRIPTEN__
    if (CurrentThread(dbt)->wait.resume_after_call) return kThreadParked;
#endif
    return status;
}

int32_t RunHost(wa_dbt& dbt, uint64_t pc, Arm64State& state, ForegroundSlice* policy = nullptr) {
    wa_host_call_ctx_t context{};
    context.dbt = &dbt;
    context.mmu = dbt.mmu;
    context.arch = WA_ARCH_ARM64;
    context.fp_control = state.fpcr;
    for (size_t i = 0; i < 8; ++i) {
        float scalar;
        std::memcpy(&scalar, state.q[i], sizeof(scalar));
        std::memcpy(&context.fp_bits[i], state.q[i], sizeof(context.fp_bits[i]));
        std::memcpy(&context.fp_high[i], state.q[i] + 8, sizeof(context.fp_high[i]));
        context.args[i] = state.gprs[i];
        context.fargs[i] = scalar;
    }
    const auto status = InvokeHost(dbt, pc, state.gprs[31], context, policy);
    if (CurrentThread(dbt)->jump_value) return RestoreJump(dbt, state);
    if (status != WA_OK && status != kThreadYielded)
        return status;
    state.fpcr = context.fp_control;
    state.gprs[0] = context.ret0;
    state.gprs[1] = context.ret1;
    if (context.has_fp_ret_bits) {
        std::memset(state.q[0], 0, sizeof(state.q[0]));
        std::memcpy(state.q[0], &context.fp_ret_bits, sizeof(context.fp_ret_bits));
        std::memcpy(state.q[0] + 8, &context.fp_ret_high, sizeof(context.fp_ret_high));
    } else if (context.has_float_ret) {
        const auto scalar = static_cast<float>(context.fret0);
        std::memset(state.q[0], 0, sizeof(state.q[0]));
        std::memcpy(state.q[0], &scalar, sizeof(scalar));
    }
    state.pc = state.gprs[30];
    state.reservation_valid = 0;
    if (CurrentThread(dbt)->jump_buffer) SaveJump(dbt, state);
#ifdef __EMSCRIPTEN__
    if (CurrentThread(dbt)->wait.resume_after_call) return kThreadParked;
#endif
    return status;
}

// The monitor is local to a run slice. Store-exclusive compares and updates
// the pinned host bytes atomically, including when another CPU ran in parallel.
struct Exclusive {
    uint64_t address = 0;
    unsigned size = 0;
    std::array<uint8_t, 16> observed{};

    template<class State, class ReadReg, class WriteReg>
    int32_t Access(ExecutionMemory& memory, State& state, bool load, uint64_t target,
                   unsigned element_size, bool pair, unsigned first, unsigned second,
                   unsigned status_reg, ReadReg read_reg, WriteReg write_reg) {
        const auto bytes = pair ? 2 * element_size : element_size;
        const bool valid = std::exchange(state.reservation_valid, 0) &&
            address == target && size == bytes;
        if (!load && !valid) {
            write_reg(status_reg, 1);
            return WA_OK;
        }
        if (target & (bytes - 1)) {
            Counters(memory.dbt).last_fault_address = target;
            return WA_ERR_FAULT;
        }
        struct Operation {
            Exclusive& monitor;
            std::array<uint8_t, 16> desired{};
            unsigned bytes;
            bool load;
            bool stored = false;
        } operation{*this, {}, bytes, load};
        if (!load) {
            const auto value = read_reg(first);
            std::memcpy(operation.desired.data(), &value, element_size);
            if (pair) {
                const auto high = read_reg(second);
                std::memcpy(operation.desired.data() + element_size, &high, element_size);
            }
        }
        std::optional<wa::softmmu::CpuAccess> lock;
        if (!memory.batch) lock.emplace(memory.dbt.mmu);
        auto& batch = memory.batch ? *memory.batch : *lock;
        const auto access = batch.AtomicBytes(target, bytes, !load, &operation, [](void* context, uint8_t* data) {
            auto& op = *static_cast<Operation*>(context);
            if (op.bytes == 16) {
                std::lock_guard lock(WideAtomicLock(data));
                if (op.load) std::memcpy(op.monitor.observed.data(), data, op.bytes);
                else if ((op.stored = !std::memcmp(data, op.monitor.observed.data(), op.bytes)))
                    std::memcpy(data, op.desired.data(), op.bytes);
                return;
            }
            WithAtomicWord(data, op.bytes, [&]<typename Word>(Word* word) {
                if (op.load) {
                    const auto value = __atomic_load_n(word, __ATOMIC_SEQ_CST);
                    std::memcpy(op.monitor.observed.data(), &value, sizeof(value));
                } else {
                    Word expected, desired;
                    std::memcpy(&expected, op.monitor.observed.data(), sizeof(expected));
                    std::memcpy(&desired, op.desired.data(), sizeof(desired));
                    op.stored = __atomic_compare_exchange_n(word, &expected, desired, false,
                                                            __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
                }
            });
        });
        if (access.status != WA_OK) {
            Counters(memory.dbt).last_fault_address = access.fault_address;
            return access.status;
        }
        if (load) {
            uint64_t value = 0;
            std::memcpy(&value, observed.data(), element_size);
            write_reg(first, value);
            if (pair) {
                value = 0;
                std::memcpy(&value, observed.data() + element_size, element_size);
                write_reg(second, value);
            }
            address = target;
            size = bytes;
            state.reservation_valid = 1;
        } else {
            write_reg(status_reg, !operation.stored);
        }
        return WA_OK;
    }
};

#ifdef __EMSCRIPTEN__
struct Arm64JitExclusive {
    ExecutionMemory& memory;
    Exclusive& monitor;
    GuestCpu& cpu;

    template<class Word>
    bool ResidentAccess(const FastHostCall& host, bool load, uint64_t address, uint64_t value, uint64_t& result) {
        auto& state = cpu.arm64;
        if (!load && (!state.reservation_valid || monitor.address != address || monitor.size != sizeof(Word))) {
            state.reservation_valid = 0;
            result = 1;
            return true;
        }
        if (address & (sizeof(Word) - 1)) return false;
        const auto* bytes = host.ResidentRead(address, sizeof(Word));
        if (!bytes) return false;
        if (load) {
            const auto current = __atomic_load_n(reinterpret_cast<const Word*>(bytes), __ATOMIC_SEQ_CST);
            monitor.address = address;
            monitor.size = sizeof(Word);
            monitor.observed = {};
            std::memcpy(monitor.observed.data(), &current, sizeof(current));
            state.reservation_valid = 1;
            result = current;
            return true;
        }
        Word expected;
        std::memcpy(&expected, monitor.observed.data(), sizeof(expected));
        auto* writable = host.ResidentWrite(address, sizeof(Word));
        if (!writable) return false;
        const bool stored = __atomic_compare_exchange_n(reinterpret_cast<Word*>(writable), &expected,
            static_cast<Word>(value), false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
        state.reservation_valid = 0;
        result = !stored;
        return true;
    }

    static int32_t Access(void* opaque, const FastHostCall& host, uint32_t command,
                          uint64_t address, uint64_t value, uint64_t& result) {
        using Kind = rt::arm64::StateServiceKind;
        const auto request = rt::arm64::DecodeStateService(command);
        if (request.pair || (request.kind != Kind::LoadExclusive && request.kind != Kind::StoreExclusive))
            return WA_ERR_NOTSUP;
        auto& access = *static_cast<Arm64JitExclusive*>(opaque);
        const bool load = request.kind == Kind::LoadExclusive;
        const auto resident = [&]<class Word>() {
            return access.ResidentAccess<Word>(host, load, address, value, result);
        };
        switch (request.size_log2) {
        case 0: if (resident.template operator()<uint8_t>()) return WA_OK; break;
        case 1: if (resident.template operator()<uint16_t>()) return WA_OK; break;
        case 2: if (resident.template operator()<uint32_t>()) return WA_OK; break;
        case 3: if (resident.template operator()<uint64_t>()) return WA_OK; break;
        default: return WA_ERR_NOTSUP;
        }
        // Build the register result in Wasm IR. Share the locked memory and
        // reservation with Tier 0 for dispatches that split the pair.
        return access.monitor.Access(access.memory, access.cpu.arm64, load,
            address, 1u << request.size_log2, false, 0, 0, 0, [value](unsigned) { return value; },
            [&](unsigned, uint64_t output) { result = output; });
    }
};
#endif

int32_t StateService(ExecutionMemory& memory, Exclusive& exclusive, Arm64State& state) {
    using Kind = rt::arm64::StateServiceKind;
    const auto request = rt::arm64::DecodeStateService(state.service_word);
    const auto read = [&state](unsigned reg) { return reg == 31 ? uint64_t(0) : state.gprs[reg]; };
    const auto write = [&state](unsigned reg, uint64_t value) {
        if (reg != 31) state.gprs[reg] = value;
    };
    switch (request.kind) {
    case Kind::LoadExclusive: case Kind::StoreExclusive: {
        const auto status = exclusive.Access(memory, state, request.kind == Kind::LoadExclusive,
            state.gprs[request.address_register], 1u << request.size_log2, request.pair,
            request.first_register, request.second_register, request.status_register, read, write);
        if (status != WA_OK) return status;
        break;
    }
    case Kind::ClearExclusive: state.reservation_valid = 0; break;
    case Kind::ReadVirtualCounter: case Kind::ReadPhysicalCounter:
        write(request.first_register, std::chrono::duration_cast<std::chrono::nanoseconds>(
            Clock::now().time_since_epoch()).count());
        break;
    case Kind::ReadCounterFrequency: write(request.first_register, 1'000'000'000); break;
    case Kind::ReadCacheType:
        // SoftMMU invalidates translated code on writes, so guests have coherent
        // instruction and data views. Advertise CTR_EL0.DIC and IDC accordingly.
        write(request.first_register, 0x8444c004 | (1u << 29) | (1u << 28));
        break;
    default: return WA_ERR_NOSYS;
    }
    state.pc += 4;
    return WA_OK;
}

int32_t StateService(ExecutionMemory& memory, Exclusive& exclusive, Arm32State& state) {
    using Kind = rt::arm32::StateServiceKind;
    const auto request = rt::arm32::DecodeStateService(state.service_word);
    const auto read = [&state](unsigned reg) { return uint64_t(uint32_t(state.r[reg])); };
    const auto write = [&state](unsigned reg, uint64_t value) { state.r[reg] = uint32_t(value); };
    switch (request.kind) {
    case Kind::LoadExclusive: case Kind::StoreExclusive: {
        const bool pair = request.size_log2 == 3;
        const auto address = uint32_t(read(request.address_register) + 4u * request.offset_words);
        const auto status = exclusive.Access(memory, state, request.kind == Kind::LoadExclusive,
            address, pair ? 4 : 1u << request.size_log2, pair,
            request.first_register, request.second_register, request.status_register, read, write);
        if (status != WA_OK) return status;
        break;
    }
    case Kind::ClearExclusive: state.reservation_valid = 0; break;
    case Kind::ReadTLS:
        write(request.first_register, request.offset_words ? state.tpidruro : state.tpidrurw);
        break;
    case Kind::WriteTLS: state.tpidrurw = read(request.first_register); break;
    case Kind::WriteFPSCR:
        if (!rt::arm32::IsSupportedFPSCR(read(request.first_register))) return WA_ERR_NOTSUP;
        state.fpscr = read(request.first_register);
        break;
    case Kind::WriteCPSR: {
        const auto fields = request.offset_words;
        const auto mask = ((fields & 8) ? 0xf8000000u : 0u) |
                          ((fields & 4) ? 0x000f0000u : 0u) | ((fields & 2) ? 0x200u : 0u);
        const auto cpsr = (state.Cpsr() & ~mask) | (read(request.first_register) & mask);
        if (cpsr & 0x200u) return WA_ERR_NOTSUP;
        const auto next = rt::arm32::Location{state.service_pc}.Advance(request.instruction_bytes)
                                                            .AdvanceIT().Key();
        state.pc = next;
        const auto location_flags = state.Cpsr() & ~mask;
        state.SetCpsr(location_flags | (cpsr & mask));
        return WA_OK;
    }
    default: return WA_ERR_NOSYS;
    }
    state.pc = rt::arm32::Location{state.service_pc}.Advance(request.instruction_bytes)
                                                    .AdvanceIT().SetFPSCR(state.fpscr).Key();
    return WA_OK;
}

int32_t Arm64Syscall(wa_dbt& dbt, Arm64State& state, uint64_t pc, ForegroundSlice* policy = nullptr) {
    // Linux ARM64 exposes these calls with the same arguments as their Bionic thunks.
    using Call = std::pair<uint64_t, std::string_view>;
    constexpr Call calls[] = {
        {57, "close"}, {62, "lseek"}, {63, "read"}, {64, "write"}, {80, "fstat"},
#ifdef __EMSCRIPTEN__
        {24, "dup3"}, {25, "fcntl"}, {29, "ioctl"}, {48, "faccessat"}, {56, "openat"},
        {65, "readv"}, {66, "writev"}, {67, "pread64"}, {68, "pwrite64"}, {79, "fstatat"}, {439, "faccessat2"},
#endif
        {85, "timerfd_create"}, {86, "timerfd_settime"}, {87, "timerfd_gettime"}, {113, "clock_gettime"},
        {132, "sigaltstack"}, {167, "prctl"}, {172, "getpid"}, {174, "getuid"}, {178, "gettid"},
        {215, "munmap"}, {216, "mremap"}, {222, "mmap"}, {226, "mprotect"},
        {227, "msync"}, {233, "madvise"},
    };
    const auto call = std::ranges::find(calls, state.gprs[8], &Call::first);
    if (call == std::end(calls)) {
        state.gprs[0] = WA_ERR_NOSYS; // Linux returns -ENOSYS in x0.
        state.pc = pc + 4;
        state.reservation_valid = 0;
        return WA_OK;
    }
    const auto stub = FindVirtualSymbol(dbt, "libc.so", call->second);
    if (!stub) return WA_ERR_NOSYS;

    wa_host_call_ctx_t context{.dbt = &dbt, .mmu = dbt.mmu, .arch = WA_ARCH_ARM64};
    std::copy_n(std::begin(state.gprs), 6, context.args);
#ifdef __EMSCRIPTEN__
    if (call->first == 48) context.args[3] = 0;
#endif
    const GuestMemory memory(context);
    const auto errno_address = CurrentThread(dbt)->errno_address;
    const int previous_errno = errno_address ? memory.Read<int32_t>(errno_address) : 0;
    const auto status = InvokeHost(dbt, stub, state.gprs[31], context, policy);
    if (status != WA_OK) {
        state.pc = pc;
        return status;
    }
    if (context.ret0 == UINT64_MAX) {
        context.ret0 = -int64_t(memory.Read<int32_t>(ErrnoAddress(dbt)));
        SetErrno(dbt, previous_errno);
    }
    state.gprs[0] = context.ret0;
    state.pc = pc + 4;
    state.reservation_valid = 0;
    return WA_OK;
}

template <typename State> uint64_t GuestAddress(uint64_t pc) {
    if constexpr (std::is_same_v<State, Arm32State>)
        return rt::arm32::Location{pc}.Address();
    else
        return pc;
}

template <typename State> int32_t Run(wa_dbt& dbt, GuestCpu& cpu, State& state, uint64_t slice,
                                     const GuestWait* caller_wait, [[maybe_unused]] Deadline deadline,
                                     [[maybe_unused]] JitCompilation compilation,
                                     ForegroundSlice* foreground) {
    auto& thread = *CurrentThread(dbt);
    auto& counters = Counters(dbt);
    auto* profile = BootProfile::active;
    ExecutionMemory memory{dbt};
    Exclusive exclusive;
    const rt::frontend::ReadyEntryLookup synthetic_pc{.ready = [](void*, uint64_t pc) noexcept {
        return IsSyntheticPc(GuestAddress<State>(pc));
    }};
#ifdef __EMSCRIPTEN__
    if (!CurrentNativeWorker(dbt) && !dbt.wasm_jit && !dbt.wasm_jit_unavailable) {
        dbt.wasm_jit.reset(new (std::nothrow) WasmJit(dbt));
        dbt.wasm_jit_unavailable = !dbt.wasm_jit;
    }
    auto* jit = CurrentJit(dbt);
    Arm64JitExclusive jit_exclusive{memory, exclusive, cpu};
    JitExclusiveAccess jit_exclusive_access;
    if constexpr (std::is_same_v<State, Arm64State>)
        jit_exclusive_access = {&jit_exclusive, Arm64JitExclusive::Access};
    memory.deadline_jit = thread.notification_deadline != kNoDeadline &&
                          thread.notification_deadline > Clock::now();
    memory.reactor_jit = compilation == JitCompilation::Reactor;
    const bool shared_only = compilation == JitCompilation::SharedOnly;
    const bool compile_jit = compilation != JitCompilation::ReadyOnly && !shared_only;
    constexpr uint64_t kChainBudget = 65536;
    std::optional<wa::softmmu::CpuAccess> batch;
    uint64_t release_at = 0;
    const auto release = [&] {
        memory.batch = nullptr;
        batch.reset();
    };
    const auto access = [&]() -> wa::softmmu::CpuAccess& {
        if (!batch || thread.steps_left <= release_at) {
            batch.reset();
            batch.emplace(dbt.mmu);
            memory.batch = &*batch;
            release_at = thread.steps_left - std::min(thread.steps_left, kChainBudget);
        }
        return *batch;
    };
    const auto prepare_jit = [&] {
        if (!jit) return false;
        if (!compile_jit && !shared_only) return jit->Ready(state.pc);
        if (!jit->Observe(state.pc, memory.deadline_jit, memory.reactor_jit)) return false;
        if (jit->Ready(state.pc)) return true;
        release();
        return jit->Prepare(state.pc, shared_only);
    };
    uint64_t next_deadline_check = slice;
#endif
    while (true) {
        const auto pc = GuestAddress<State>(state.pc);
        if (pc == WA_EXIT_SENTINEL_PC)
            return WA_OK;
        counters.last_pc = pc;
        if (thread.steps_left == 0)
            return WA_ERR_TIMEDOUT;
#ifdef __EMSCRIPTEN__
        if (deadline != kNoDeadline && slice <= next_deadline_check) {
            const auto now = Clock::now();
            if (now >= deadline || (foreground && foreground->ComputeLimitReached(thread, now))) {
                slice = 0;
            }
            next_deadline_check = slice - std::min<uint64_t>(slice, 1024);
        }
#endif
        if (!slice) {
            state.reservation_valid = 0;
            return kThreadYielded;
        }
        if (IsSyntheticPc(pc)) {
            if (pc >= WA_HOST_STUB_LIMIT)
                return WA_ERR_FAULT;
#ifdef __EMSCRIPTEN__
            release();
#endif
            --thread.steps_left;
            --slice;
            const auto status = RunHost(dbt, pc, state, foreground);
            if (status != WA_OK)
                return status;
            // Resume a synchronous caller as soon as its worker wakes it.
            // The host call has completed, so the worker resumes at its return PC.
            if (caller_wait && caller_wait->ready) slice = 0;
            continue;
        }

        uint64_t interpreter_budget = 256;
#ifdef __EMSCRIPTEN__
        memory.observe_jit = compile_jit ? jit : nullptr;
        if (prepare_jit()) {
            auto& locked = access();
            auto allowance = std::min(slice, thread.steps_left - release_at);
            if (deadline != kNoDeadline) allowance = std::min(allowance, kBrowserJitCheckInterval);
            auto result = jit->Run(cpu, state.pc, static_cast<uint32_t>(allowance), locked, caller_wait,
                                   jit_exclusive_access);
            if (result.status != WA_OK) {
                counters.last_pc = GuestAddress<State>(state.pc);
                counters.last_fault_address = cpu.run.fault_address;
                state.reservation_valid = 0;
                return result.status;
            }
            if (result.entries) {
                const auto exit = result.exit;
                const bool service = exit == rt::ExitValue(rt::NativeExit::StateService) &&
                                     exit != state.pc;
                if (service && result.ticks > result.host_calls) --result.ticks;
                const auto instructions = result.ticks - result.host_calls;
                thread.steps_left -= result.ticks;
                slice -= result.ticks;
                if (caller_wait && caller_wait->ready) slice = 0;
                counters.stats.blocks_executed += result.entries;
                counters.stats.insns_executed += instructions;
                if constexpr (std::is_same_v<State, Arm64State>) {
                    if (profile) profile->arm64_instructions += instructions;
                    if (exit == rt::ExitValue(rt::NativeExit::Syscall)) {
                        counters.last_pc = state.pc - 4;
                        release();
                        const auto status = Arm64Syscall(dbt, state, counters.last_pc, foreground);
                        if (status != WA_OK) return status;
                        if (caller_wait && caller_wait->ready) slice = 0;
                        continue;
                    }
                }
                if (service || exit == rt::ExitValue(rt::NativeExit::UnsupportedAtomic)) {
                    ++counters.jit_tier0_exits;
                    interpreter_budget = 1;
                } else if (exit == rt::ExitValue(rt::NativeExit::GuestEvents)) {
                    if (!slice || !thread.steps_left || !cpu.run.slice_ticks) continue;
                    interpreter_budget = std::min(interpreter_budget, uint64_t(cpu.run.slice_ticks));
                } else if (exit && exit != state.pc) {
                    counters.last_pc = GuestAddress<State>(state.pc);
                    return WA_ERR_NOSYS;
                } else {
                    continue;
                }
                memory.observe_jit = nullptr;
            }
        }
#endif
        const auto budget = static_cast<size_t>(std::min({thread.steps_left, slice, interpreter_budget}));
        const auto step = [&] {
#ifdef __EMSCRIPTEN__
            access();
#endif
            if constexpr (std::is_same_v<State, Arm32State>)
                return swift::arm32::InterpretBlock(
                    state, memory.Callbacks<swift::arm32::DirectServices>(), budget, nullptr,
                    synthetic_pc);
            else {
#ifndef __EMSCRIPTEN__
                wa::softmmu::CpuAccess batch(dbt.mmu);
                memory.batch = &batch;
#endif
                memory.code_page = nullptr;
                const auto next = InterpretArm64Batch(state, memory, budget);
#ifndef __EMSCRIPTEN__
                memory.batch = nullptr;
#endif
                return next;
            }
        }();
        ++counters.tier0_dispatches;
        thread.steps_left -= step.instructions;
        slice -= step.instructions;
        counters.stats.insns_executed += step.instructions;
        counters.stats.tier0_insns += step.instructions;
        if (profile) profile->dbt_stats.tier0_insns += step.instructions;
        if constexpr (std::is_same_v<State, Arm64State>) {
            counters.stats.blocks_executed += std::exchange(memory.blocks_executed, 0);
            if (profile) {
                profile->arm64_instructions += step.instructions;
                profile->arm64_fast_instructions += memory.fast_instructions;
            }
            memory.fast_instructions = 0;
        } else {
            counters.stats.blocks_executed += step.instructions != 0;
        }
        switch (step.kind) {
        case StepKind::Completed:
            if (step.instructions == 0)
                return WA_ERR_INTERNAL;
            break;
        case StepKind::Fault:
            counters.last_pc = GuestAddress<State>(step.pc);
            counters.last_fault_address = step.fault_address ? step.fault_address : memory.fault_address;
            return memory.status == WA_OK ? WA_ERR_FAULT : memory.status;
        case StepKind::Service:
            counters.last_pc = GuestAddress<State>(step.pc);
            if constexpr (std::is_same_v<State, Arm64State>) {
                if (step.service == rt::ExitValue(rt::NativeExit::Syscall)) {
#ifdef __EMSCRIPTEN__
                    release();
#endif
                    if (const auto status = Arm64Syscall(dbt, state, step.pc, foreground); status != WA_OK) return status;
                    break;
                }
            }
            if (step.service != rt::ExitValue(rt::NativeExit::StateService)) return WA_ERR_NOSYS;
            if (const auto status = StateService(memory, exclusive, state); status != WA_OK) return status;
            break;
        default:
            counters.last_pc = GuestAddress<State>(step.pc);
            return WA_ERR_NOTSUP;
        }
    }
}

int32_t InitCpu(wa_dbt& dbt, GuestThread& thread, GuestCpu& cpu, uint64_t entry,
                const wa_guest_call_frame_t& args) {
    auto status = EnsureStack(dbt, thread);
    if (status != WA_OK) return status;
    const auto low = thread.stack_base;
    const auto top = low + thread.stack_size;
    const auto caller_sp = thread.depth ? thread.active_sp : top;
    if (caller_sp > top || caller_sp < low || args.stack_size > caller_sp - low)
        return WA_ERR_FAULT;
    const auto sp = AlignDown(caller_sp - args.stack_size, 16);
    if (sp < low) return WA_ERR_FAULT;
    if (args.stack_size) {
        status = wa_softmmu_write(dbt.mmu, sp, args.stack, args.stack_size);
        if (status != WA_OK) return status;
    }

    if (dbt.arch == WA_ARCH_ARM32) {
        auto& state = *std::construct_at(&cpu.arm32);
        std::copy_n(args.gpr, 4, state.r);
        state.r[13] = sp;
        state.r[14] = WA_EXIT_SENTINEL_PC;
        state.pc = Arm32PC(entry);
        state.tpidruro = state.tpidrurw = thread.thread_pointer;
    } else {
        auto& state = *std::construct_at(&cpu.arm64);
        std::copy_n(args.gpr, 8, state.gprs);
        for (size_t i = 0; i < 8; ++i)
            std::memcpy(state.q[i], &args.fp_bits[i], sizeof(args.fp_bits[i]));
        state.gprs[31] = sp;
        state.gprs[30] = WA_EXIT_SENTINEL_PC;
        state.pc = entry;
        state.tpidr_el0 = thread.thread_pointer;
    }
    return WA_OK;
}

void ReadResult(wa_guest_arch_t arch, const GuestCpu& cpu, wa_guest_call_result_t& result) {
    if (arch == WA_ARCH_ARM32) {
        result.gpr[0] = cpu.arm32.r[0];
        result.gpr[1] = cpu.arm32.r[1];
    } else {
        const auto& arm64 = cpu.arm64;
        result.gpr[0] = arm64.gprs[0];
        result.gpr[1] = arm64.gprs[1];
        std::memcpy(&result.fp_bits, arm64.q[0], sizeof(result.fp_bits));
    }
}

struct ActiveThread {
    ScopedCurrentThread current;
    GuestThread& thread;
    bool was_running;
    explicit ActiveThread(wa_dbt& dbt, GuestThread& thread)
        : current(dbt, thread), thread(thread),
          was_running(std::exchange(thread.running, true)) {}
    ~ActiveThread() { thread.running = was_running; }
};

bool Runnable(const GuestThread& thread) {
    return thread.cpu && !thread.running && !thread.exited &&
           (thread.wait.kind == WaitKind::None || thread.wait.ready);
}

bool IsPollWait(WaitKind kind) {
    return kind == WaitKind::Io || kind == WaitKind::Epoll || kind == WaitKind::Connect;
}

bool ExpireWaits(wa_dbt& dbt) {
    const auto now = Clock::now();
    bool timed_condition = false;
    auto& state = *dbt.bionic;
#ifdef __EMSCRIPTEN__
    bool probe = false;
    if (state.browser_network) {
        const auto signal = BrowserNetworkSignal();
        probe = signal != state.poll_signal || now >= state.next_poll_probe;
        if (probe) {
            state.poll_signal = signal;
            state.next_poll_probe = now + kIoPollInterval;
        }
    }
#else
    const bool probe = now >= state.next_poll_probe;
    if (probe) state.next_poll_probe = now + kIoPollInterval;
#endif
#ifdef __EMSCRIPTEN__
    if (probe) PumpBrowserSocketReadiness();
    RefreshEpollNotifications(dbt);
#endif
    const auto fd_epoch = wa::fd::table_epoch(state.fds.get());
    const auto saved_errno = errno;
    const auto expire = [&](GuestThread& thread) {
        auto& wait = thread.wait;
#ifdef __EMSCRIPTEN__
        if (wait.short_condition && (wait.ready || wait.deadline > now))
            timed_condition = true;
#endif
        if (wait.ready) return;
        if (thread.kern_wait._state) {
            RefreshKernWait(dbt, thread, false, !wait.reacquire_mutex && wait.deadline <= now);
            if (!wait.ready && wait.deadline > now && wait.deadline != kNoDeadline &&
#ifdef __EMSCRIPTEN__
                !state.browser_network &&
#endif
                wait.kind == WaitKind::Cond && wait.deadline - now <= kShortConditionWait)
                timed_condition = true;
            return;
        }
#ifdef __EMSCRIPTEN__
        if (probe && wait.kind == WaitKind::Dns && BrowserDnsReady(thread.dns_request)) {
            wait.ready = true;
            wait.error = 0;
            state.signaled_pending = true;
            return;
        }
#endif
        const bool local_io = wait.kind == WaitKind::EventRead || wait.kind == WaitKind::EventWrite;
        if (IsPollWait(wait.kind) || local_io) {
            bool fd_ready = false;
            if (thread.fd_wait) {
                const auto observed = thread.fd_wait->epoch.load();
                if (thread.fd_epoch != observed || thread.fd_probe <= now) {
                    if (wait.kind == WaitKind::Epoll) {
                        int64_t next = -1;
                        const auto ready = wa::fd::epoll_scan(thread.fd_wait, {}, next);
                        fd_ready = ready != 0 && ready != WA_ERR_AGAIN;
                        thread.fd_epoch = observed;
                        thread.fd_probe = FdDeadline(next);
                    } else {
                        fd_ready = true;
                    }
                }
            } else if (!thread.poll_wait.empty() && (thread.fd_epoch != fd_epoch || thread.fd_probe <= now)) {
                int64_t next = -1;
                fd_ready = wa::fd::poll(state.fds.get(), thread.poll_wait, next) != 0;
                thread.fd_epoch = fd_epoch;
                thread.fd_probe = FdDeadline(next);
            }
            if (fd_ready) {
                wait.ready = true;
                state.signaled_pending = true;
#ifdef __EMSCRIPTEN__
                if (wait.kind == WaitKind::EventRead) NoteWorkerWake(dbt, thread);
#endif
                return;
            }
        }
        if (wait.deadline == kNoDeadline) return;
        if (wait.deadline <= now) {
            wait.ready = true;
            wait.error = GuestErrno(ETIMEDOUT);
        } else if (
#ifdef __EMSCRIPTEN__
            !state.browser_network &&
#endif
            wait.kind == WaitKind::Cond && wait.deadline - now <= kShortConditionWait) {
            timed_condition = true;
        }
    };
    expire(state.main);
    for (auto& [id, thread] : state.threads) expire(thread);
    errno = saved_errno;
    return timed_condition;
}

Deadline NextWaitCheck(const GuestThread& thread, Deadline now) {
    const auto& wait = thread.wait;
    if (wait.reacquire_mutex) return kNoDeadline;
    if (wait.kind == WaitKind::ManagedCallback) return wait.deadline;
    const auto deadline = std::min(wait.deadline, thread.fd_probe);
    return IsPollWait(wait.kind) || wait.kind == WaitKind::Dns
        ? std::min(deadline, now + kIoPollInterval) : deadline;
}

bool IsIoWait(WaitKind kind) {
    return IsPollWait(kind) || kind == WaitKind::Dns || kind == WaitKind::EventRead ||
           kind == WaitKind::EventWrite;
}

#ifdef __EMSCRIPTEN__
bool ReadyPoll(const GuestThread& thread) {
    const auto& wait = thread.wait;
    return wait.ready && !wait.error && IsPollWait(wait.kind) &&
           (thread.fd_wait || (!wait.address && !thread.poll_wait.empty()));
}

bool RecentlyPolledEpoll(const GuestThread& thread, Deadline now) {
    return thread.last_epoll_activity != Deadline{} && now - thread.last_epoll_activity < kRecentEpollActivity;
}

bool IsPlaybackWorker(const GuestThread& thread) {
    if (thread.audio_queue_worker || thread.nice <= -16) return true;
    const std::string_view name = thread.name;
    return name.starts_with("AOutle") || name.starts_with("ADecod") ||
           name.starts_with("VOutle") || name.starts_with("VDecod") || name.starts_with("Reade");
}

bool IsPlaybackPipelineWorker(const GuestThread& thread) {
    return IsPlaybackWorker(thread) || thread.name.starts_with("AGrap") || thread.name.starts_with("Playe");
}

bool IsReactorBackgroundWorker(const GuestThread& thread) {
    return IsPlaybackWorker(thread) || thread.name == "Looper-V2" || thread.name.starts_with("alog");
}
#endif

bool SleepUntilProgress(wa_dbt& dbt) {
    auto& state = *dbt.bionic;
#ifdef __EMSCRIPTEN__
    if (dbt.native_workers) return dbt.native_workers->WaitForProgress(*CurrentThread(dbt));
    const auto observed = state.browser_network ? BrowserNetworkSignal() : 0;
    if (state.browser_network) {
        ExpireWaits(dbt);
        if (CurrentThread(dbt)->wait.ready) return true;
    }
#endif
    const auto now = Clock::now();
    auto deadline = kNoDeadline;
    const auto check = [&](const GuestThread& thread) {
        if (Runnable(thread) && (!dbt.defer_callbacks || !thread.callback_deferred)) deadline = now;
        else if (!thread.wait.ready) deadline = std::min(deadline, NextWaitCheck(thread, now));
    };
    check(state.main);
    for (const auto& [id, thread] : state.threads) check(thread);
    if (deadline == kNoDeadline) return false;
#ifdef __EMSCRIPTEN__
    if (state.browser_network) WaitForBrowserNetwork(dbt, observed, deadline);
    else if (wa_kern_is_ui_thread()) YieldToBrowserIfNeeded();
    else
#endif
    if (deadline > now) std::this_thread::sleep_until(deadline);
    ExpireWaits(dbt);
    return true;
}

int32_t RunSlice(wa_dbt& dbt, GuestThread& thread, GuestCpu& cpu, bool resumable,
                 const GuestWait* caller_wait = nullptr, uint64_t quantum = kTimeSlice,
                 Deadline deadline = kNoDeadline, JitCompilation compilation = JitCompilation::Enabled,
                 ForegroundSlice* foreground = nullptr) {
    const CallDepth frame{thread.depth};
    thread.resumable = resumable;
    return dbt.arch == WA_ARCH_ARM32 ? Run(dbt, cpu, cpu.arm32, quantum, caller_wait, deadline, compilation, nullptr)
        : Run(dbt, cpu, cpu.arm64, quantum, caller_wait, deadline, compilation, foreground);
}

int32_t Call(wa_dbt& dbt, uint64_t entry, const wa_guest_call_frame_t& args,
             wa_guest_call_result_t& result, uint64_t budget) {
    auto& thread = *CurrentThread(dbt);
    if (thread.depth == kMaxCallDepth) return WA_ERR_OVERFLOW;
    if (!thread.depth) Counters(dbt).last_fault_address = 0;
    ThreadPointer(dbt);
    GuestCpu cpu;
    auto status = InitCpu(dbt, thread, cpu, entry, args);
    if (status != WA_OK) return status;
#ifdef __EMSCRIPTEN__
    const auto browser_compilation = [&thread](bool reactor, Deadline now) {
        if (!reactor) return JitCompilation::Enabled;
        return thread.notification_deadline != kNoDeadline && thread.notification_deadline > now
            ? JitCompilation::Reactor : JitCompilation::ReadyOnly;
    };
#endif
    if (thread.depth) {
        ++Counters(dbt).stats.reverse_callbacks;
        const bool resumable = thread.resumable;
        struct RestoreFlag {
            bool& flag;
            bool saved;
            ~RestoreFlag() { flag = saved; }
        } restore{thread.resumable, resumable};
#ifdef __EMSCRIPTEN__
        if (dbt.bionic->browser_network) {
            // A nested call can keep its caller live for many native slices.
            while (true) {
                const auto now = Clock::now();
                const bool reactor = HasReactorDeadline(dbt, now);
                const auto interval = reactor ? kIoPollInterval : kBrowserCheckpointInterval;
                status = RunSlice(dbt, thread, cpu, false, nullptr, UINT64_MAX, now + interval,
                                  browser_compilation(reactor, now));
                if (status != kThreadYielded) break;
                PumpBrowserCriticalWorkers(dbt, false, Clock::now() + kBrowserCheckpointTurn);
            }
        } else {
            status = RunSlice(dbt, thread, cpu, false, nullptr, UINT64_MAX);
        }
#else
        // A reverse JNI call can spin while a native producer is runnable.
        // Keep the call synchronous and give other native threads slices.
        do {
            status = RunSlice(dbt, thread, cpu, false, nullptr, 8 * kTimeSlice);
            if (status == kThreadYielded) RunReadyWorker(dbt, WorkerSelection::Any, false);
        } while (status == kThreadYielded);
#endif
    } else {
        ActiveThread active(dbt, thread);
        thread.steps_left = budget;
#ifdef __EMSCRIPTEN__
        auto next_background_slice = Clock::now();
#endif
        while (true) {
            if (thread.wait.kind == WaitKind::None || thread.wait.ready) {
                auto deadline = kNoDeadline;
                auto compilation = JitCompilation::Enabled;
#ifdef __EMSCRIPTEN__
                if (dbt.bionic->browser_network) {
                    const auto now = Clock::now();
                    const bool reactor = HasReactorDeadline(dbt, now);
                    deadline = now + (reactor ? kIoPollInterval : kBrowserCheckpointInterval);
                    compilation = browser_compilation(reactor, now);
                }
#endif
                status = RunSlice(dbt, thread, cpu, true, nullptr, kTimeSlice, deadline, compilation);
                if (status != kThreadParked && status != kThreadYielded) break;
            }
            // Let runnable synchronous calls release their guest mutexes
            // before dispatching an unrelated callback.
            const bool waiting = thread.wait.kind != WaitKind::None && !thread.wait.ready;
            bool allow_callbacks = waiting || !thread.owned_mutexes;
#ifdef __EMSCRIPTEN__
            if (dbt.bionic->browser_network) {
                allow_callbacks = waiting;
                if (Clock::now() >= next_background_slice) {
                    if (waiting && dbt.bionic->pump_wait_media) dbt.bionic->pump_wait_media();
                    const auto now = Clock::now();
                    const bool reactor = HasReactorDeadline(dbt, now);
                    const bool serviced = PumpBrowserCriticalWorkers(dbt, allow_callbacks, now + kBrowserCheckpointTurn);
                    if (!waiting && !serviced)
                        RunReadyWorker(dbt, WorkerSelection::Any, false, now + kBrowserWorkerSliceTime);
                    next_background_slice = Clock::now() + (waiting || reactor
                        ? kIoPollInterval : kBrowserCheckpointInterval);
                }
                // A runnable JNI caller can continue without entering an
                // unrelated callback on its Java stack.
                if (!waiting || thread.wait.ready) continue;
            }
#endif
            if (!RunReadyWorker(dbt, WorkerSelection::Any, allow_callbacks) && waiting &&
                !thread.wait.ready && !SleepUntilProgress(dbt)) {
                thread.wait.ready = true;
                thread.wait.error = GuestErrno(EDEADLK);
            }
        }
        thread.resumable = false;
        ResetKernWait(dbt, thread);
        thread.wait = {};
        if (status == kThreadExited) {
            result.gpr[0] = thread.result;
            return WA_OK;
        }
    }
    if (status == WA_OK) ReadResult(dbt.arch, cpu, result);
    return status;
}

int32_t PinWasmCode(wa_dbt& dbt, uint64_t key, WasmCodeRegion& code, bool foreground) noexcept {
    const rt::arm32::Location location{key};
    const auto address = dbt.arch == WA_ARCH_ARM32 ? location.Address() : key;
    const auto start = AlignDown(address, WA_PAGE_SIZE);
    using wa::softmmu::UnitWindow;
    const auto pin = [&](uint64_t page, UnitWindow mode) {
        if (foreground && CheckMappedAccess(&dbt, page, 1, WA_PROT_EXEC) != WA_OK)
            return wa::softmmu::Access{WA_ERR_FAULT, page};
        const bool writable = !foreground || CheckMappedAccess(&dbt, page, 1, WA_PROT_WRITE) == WA_OK;
        wa::softmmu::PageWindow window;
        const auto access = wa::softmmu::GetUnitWindow(dbt.mmu, page, window, mode, writable);
        if (access.status == WA_OK) {
            code.backing[code.count] = std::move(window.backing);
            code.windows[code.count++] = {page, window.bytes};
        }
        return access;
    };
    if (foreground && start >= WA_PAGE_SIZE)
        pin(start - WA_PAGE_SIZE, UnitWindow::JitAdjacent);
    auto access = pin(start, foreground ? UnitWindow::JitEntry : UnitWindow::Standalone);
    if (access.status != WA_OK)
        return access.status;
    if (foreground) {
        for (auto page = start + WA_PAGE_SIZE; code.count < code.windows.size(); page += WA_PAGE_SIZE) {
            if (page >= WA_HOST_STUB_BASE || pin(page, UnitWindow::JitAdjacent).status != WA_OK)
                break;
        }
    } else if (dbt.arch == WA_ARCH_ARM32 && location.Thumb() &&
               start + WA_PAGE_SIZE - address == 2) {
        const auto first = swift::arm32::DecodeOne(code.windows[0].bytes.last(2), key);
        if (first.error == swift::arm32::DecodeError::Truncated) {
            access = pin(start + WA_PAGE_SIZE, UnitWindow::Standalone);
            if (access.status != WA_OK)
                return access.status;
        }
    }
    return WA_OK;
}

int32_t CompileUnit(wa_dbt& dbt, const WasmCodeRegion& code, wasm::CompileOptions options,
                    WasmCompileScratch& scratch, bool single_block = false) {
    const auto key = options.entry_pc;
    const bool foreground = options.wide_softmmu_callbacks;
    options.module_mode = wasm::ModuleMode::Standalone;
    options.address_mode = wasm::AddressMode::SoftMMU32;
    options.single_memory = true;
    options.alignment_fault = !foreground && dbt.arch == WA_ARCH_ARM64;
    options.gpr_stride = sizeof(uint64_t);
    options.vector_stride = 16;
    const auto region = code.Windows();
    auto target = wasm::KnownTargetInfo();
    if (dbt.arch == WA_ARCH_ARM64) target.features |= uint64_t(ir::TargetFeature::VectorByteTableLookup);
    if (foreground) {
        target.features |= uint64_t(ir::TargetFeature::FaultLocations);
        options.check_slice_ticks = true;
        if (options.shared_memory) options.max_memory_pages = wa::softmmu::kAddressLimit / 65536;
    }
    const auto build_region = [&]<typename Layout, typename Decode, typename Build>(
        Layout layout, Decode decode, Build build) -> rt::frontend::BuildResult {
        const rt::frontend::DecodeLimits limits = single_block
            ? rt::frontend::DecodeLimits{.max_instructions = 64, .max_blocks = 1}
            : rt::frontend::DecodeLimits{.max_instructions = 512, .max_blocks = 64};
        const auto decoded = decode(region, key, limits);
        if (!decoded || decoded.instructions.empty()) return {};
        auto built = build(decoded, region, layout, target);
        if (!built) return built;
        options.block_ticks.resize(built.program.Blocks().size());
        options.block_pcs.resize(decoded.blocks.size());
        for (size_t i = 0; i < decoded.blocks.size(); ++i) {
            options.block_ticks[i] = decoded.blocks[i].instruction_count;
            options.block_pcs[i] = decoded.blocks[i].pc;
        }
        return built;
    };
#ifdef __EMSCRIPTEN__
    const rt::frontend::ReadyEntryLookup ready{&dbt, [](void* ptr, uint64_t pc) noexcept {
        const auto& owner = *static_cast<wa_dbt*>(ptr);
        return IsSyntheticPc(owner.arch == WA_ARCH_ARM32 ? uint64_t(rt::arm32::Location{pc}.Address()) : pc) ||
               CurrentJit(*static_cast<wa_dbt*>(ptr))->Ready(pc);
    }};
#endif
    auto built = [&] {
        if (dbt.arch == WA_ARCH_ARM32) {
            const swift::arm32::StateLayout layout;
            options.guest_isa = rt::GuestISA::Arm32;
            options.pc_offset = layout.pc_offset;
            options.flags_offset = layout.flags_offset;
            options.stack_offset = offsetof(Arm32State, r[13]);
            options.gprs_offset = layout.gprs_offset;
            options.gpr_count = 15;
            options.vectors_offset = layout.fprs_offset;
            options.vector_count = 16;
            options.numeric_control_offset = layout.numeric_control_offset;
#ifdef __EMSCRIPTEN__
            if (foreground) {
                return build_region(layout, [&](auto pages, auto pc, auto limits) {
                    return swift::arm32::DecodeFunction(pages, pc, limits, nullptr, ready);
                }, [](const auto& decoded, auto pages, auto layout, auto target) {
                    return swift::arm32::BuildDecodedIR(decoded.instructions, decoded.blocks, pages,
                        ir::Scope::Function, layout, target, nullptr, decoded.entry_block);
                });
            }
#endif
            return swift::arm32::BuildFunctionIR(region, key, layout, {}, target);
        }
        swift::arm64::StateLayout layout;
        options.guest_isa = rt::GuestISA::Arm64;
        options.pc_offset = layout.pc_offset;
        options.flags_offset = layout.flags_offset;
        options.stack_offset = offsetof(Arm64State, gprs[31]);
        options.gprs_offset = layout.gprs_offset;
        options.gpr_count = 32;
        options.vectors_offset = layout.fprs_offset;
        options.vector_count = 32;
        options.numeric_control_offset = layout.numeric_control_offset;
        options.arm_fpcr_offset = layout.fpcr_offset;
        options.arm_fpsr_offset = layout.fpsr_offset;
#ifdef __EMSCRIPTEN__
        if (foreground) {
            options.arm64_exclusive_callback = reinterpret_cast<uintptr_t>(&Arm64JitExclusive::Access);
            layout.wasm_exclusive_callback = options.arm64_exclusive_callback;
            return build_region(layout, [&](auto pages, auto pc, auto limits) {
                return swift::arm64::DecodeFunction(pages, pc, limits, nullptr, ready, nullptr, {}, true);
            }, [](const auto& decoded, auto pages, auto layout, auto target) {
                return swift::arm64::BuildDecodedIR(decoded.instructions, decoded.blocks, pages,
                    ir::Scope::Function, layout, target, nullptr, decoded.entry_block);
            });
        }
#endif
        return swift::arm64::BuildFunctionIR(region, key, layout, {}, target);
    }();
    if (!built)
        return WA_ERR_NOTSUP;

    ir::UniformPolicy uniforms;
    uniforms.flags = ir::UniformRange{options.flags_offset, sizeof(uint64_t)};
    uniforms.guest_memory_disjoint = true;
    uniforms.pc = ir::UniformRange{options.pc_offset, sizeof(uint64_t)};
    auto optimized = ir::Optimize(std::move(built.program), SIZE_MAX, uniforms);
    if (!optimized)
        return optimized.allocation_failed ? WA_ERR_NOMEM : WA_ERR_NOTSUP;
    wasm::Compile(optimized.program, options, scratch.result, scratch.allocation);
    return scratch.result ? WA_OK : WA_ERR_NOTSUP;
}

} // namespace

#ifdef __EMSCRIPTEN__
int32_t wa::dbt::PinForegroundWasmCode(wa_dbt& dbt, uint64_t key, WasmCodeRegion& code) noexcept {
    return PinWasmCode(dbt, key, code, true);
}

std::span<const uint8_t> wa::dbt::CompileForegroundWasm(wa_dbt& dbt, uint64_t key,
                                                        const WasmCodeRegion& code,
                                                        bool shared_memory,
                                                        WasmCompileScratch& scratch, bool chain) {
    try {
        wasm::CompileOptions options;
        options.entry_pc = key;
        options.shared_memory = shared_memory;
        options.wide_softmmu_callbacks = true;
        options.enable_l1_dispatch = chain;
        auto status = CompileUnit(dbt, code, options, scratch);
        if (status == WA_ERR_NOTSUP) status = CompileUnit(dbt, code, options, scratch, true);
        if (status == WA_OK) return wasm::ModuleBytes(scratch.result);
    } catch (...) {
    }
    return {};
}
#endif

void wa::dbt::InvokeGuestCallback(wa_host_call_ctx_t& ctx, GuestCallback (*routine)(wa_host_call_ctx_t)) {
    auto& dbt = *ctx.dbt;
#ifdef __EMSCRIPTEN__
    auto& thread = *CurrentThread(dbt);
    const bool suspend = native_slice_thread == &thread && thread.resumable;
    std::shared_ptr<NativeCallbackFrame> frame;
    if (suspend && thread.native_callback && thread.native_callback->returned &&
        thread.native_callback->caller_depth == thread.depth) {
        frame = thread.native_callback;
        thread.native_callback = frame->parent;
    }
    auto callback = frame ? std::move(frame->callback) : routine(ctx);
#else
    auto callback = routine(ctx);
#endif
    while (auto* request = callback.Resume()) {
#ifdef __EMSCRIPTEN__
        if (suspend) {
            request->status = WA_ERR_INVALID;
            if (!ValidEntry(dbt.arch, request->entry) || request->args.size() > 6) continue;
            request->status = WA_ERR_OVERFLOW;
            if (thread.depth >= kMaxCallDepth) continue;
            try {
                if (!frame) frame = std::make_shared<NativeCallbackFrame>();
                wa_guest_call_frame_t arguments{};
                std::ranges::copy(request->args, arguments.gpr);
                request->status = InitCpu(dbt, thread, frame->cpu, request->entry, arguments);
            } catch (const GuestFault& fault) {
                request->status = fault.status;
            } catch (const std::bad_alloc&) {
                request->status = WA_ERR_NOMEM;
            }
            if (request->status != WA_OK) continue;
            frame->parent = thread.native_callback;
            frame->callback = std::move(callback);
            frame->call = request;
            frame->caller_depth = thread.depth;
            frame->returned = false;
            thread.native_callback = std::move(frame);
            ++Counters(dbt).stats.reverse_callbacks;
            throw GuestFault{kThreadGuestCallback};
        }
#endif
        request->status = wa_dbt_call(&dbt, request->entry, request->args.data(), request->args.size(), &request->result);
    }
    ctx.ret0 = callback.Result();
}

void wa::dbt::RegisterGuestJumps(wa_dbt& dbt) {
    const Builtin c[] = {
        {"_setjmp", Dispatch<SetJump<0>>}, {"setjmp", Dispatch<SetJump<1>>},
        {"sigsetjmp", Dispatch<SetJump<-1>>}, {"__sigsetjmp", Dispatch<SetJump<-1>>},
        {"_longjmp", Dispatch<LongJump>}, {"longjmp", Dispatch<LongJump>},
        {"siglongjmp", Dispatch<LongJump>},
    };
    Register(dbt, "libc.so", c);
}

int32_t wa::dbt::StartThread(wa_dbt& dbt, GuestThread& thread, uint64_t routine, uint64_t argument) {
    if (!IsExecutable(dbt, routine)) return WA_ERR_INVALID;
    auto cpu = std::make_shared<GuestCpu>();
    ActiveThread active(dbt, thread);
    ThreadPointer(dbt);
    wa_guest_call_frame_t frame{};
    frame.gpr[0] = argument;
    const auto status = InitCpu(dbt, thread, *cpu, routine, frame);
    if (status == WA_OK) {
        thread.cpu = std::move(cpu);
#ifndef __EMSCRIPTEN__
        // A newly created pthread is a ready producer, just like a waiter
        // that was notified. Give its initialization a turn promptly.
        thread.needs_first_turn = true;
        dbt.bionic->signaled_pending = true;
#endif
    }
    return status;
}

GuestThread& wa::dbt::PublishThread(wa_dbt& dbt, std::map<uint64_t, GuestThread>::node_type node) {
    // A dlopen may have published a TLS image between StartThread and this insertion.
    auto& thread = node.mapped();
    try {
        std::shared_lock images(dbt.images_rwlock);
        for (const auto& image : dbt.images) InitializeThreadTls(dbt, thread, image);
        std::lock_guard lock(dbt.scheduler_mutex);
#ifdef __EMSCRIPTEN__
        if (dbt.native_workers) dbt.native_workers->Publish(thread);
        else NoteWorkerWake(dbt, thread);
#endif
        dbt.bionic->threads.insert(std::move(node));
    } catch (...) {
        ReleaseThread(dbt, thread);
        throw;
    }
    return thread;
}

#ifdef __EMSCRIPTEN__
void wa::dbt::FinishNativeGuest(wa_dbt& dbt, GuestThread& thread) {
    RunThreadDestructors(dbt);
    if (thread.needs_exit_hook && dbt.on_thread_exit)
        dbt.on_thread_exit(dbt.thread_exit_context, thread.id);
    ReleaseThread(dbt, thread);
}

int32_t wa::dbt::RunNativeGuest(wa_dbt& dbt, GuestThread& thread, Deadline deadline, bool foreground,
                               bool allow_callbacks) {
    ActiveThread active(dbt, thread);
    if (thread.foreground_exit) {
        FinishNativeGuest(dbt, thread);
        return thread.status;
    }
    if (thread.wait.resume_after_call) {
        thread.wait = {};
        dbt.native_workers->Disarm(thread);
    }
    thread.steps_left = kCallBudget;
    int32_t status;
    for (;;) {
        const auto pending = thread.native_callback;
        auto* frame = pending && pending->returned ? pending->parent.get() : pending.get();
        auto& cpu = frame ? frame->cpu : *thread.cpu;
        const auto execute = [&]() -> int32_t {
            struct RestoreDepth {
                unsigned& depth;
                unsigned saved;
                GuestThread* caller;
                ~RestoreDepth() {
                    depth = saved;
                    native_slice_thread = caller;
                }
            } restore{thread.depth, std::exchange(thread.depth, frame ? frame->caller_depth : 0),
                      std::exchange(native_slice_thread, &thread)};
            if (foreground) {
                const auto now = Clock::now();
                auto& residency = thread.foreground_residency;
                residency.ExpireQuiet(now);
                ForegroundSlice slice{allow_callbacks, thread.steps_left, now, deadline};
                const bool pending_call = std::exchange(thread.foreground_call_pending, false);
                const bool retry_wait = std::exchange(thread.foreground_wait, false);
                const bool startup = !dbt.bionic->media_playing;
                const bool file_relay = startup && (pending_call || retry_wait) &&
                    (thread.handoff_symbol.starts_with("filesystem:") || thread.handoff_symbol.starts_with("platform-fd:"));
                thread.defer_handoff = false;
                if (pending_call || retry_wait) {
                    // A relay or a foreground retry stopped at the call's original PC.
                    thread.resumable = true;
                    const CallDepth depth{thread.depth};
                    auto& state = cpu.arm64;
                    const auto pc = state.pc;
                    const auto trap_status = IsSyntheticPc(pc) ? RunHost(dbt, pc, state, &slice)
                                                                : Arm64Syscall(dbt, state, pc, &slice);
                    if (trap_status != WA_OK) return trap_status;
                }
                // A startup reader can continue draining buffered socket data
                // in this turn while the pool learns its foreground affinity.
                const auto after_call = Clock::now();
                const bool cold_socket = startup && thread.last_socket_read != Deadline{} &&
                                         after_call - thread.last_socket_read < kRecentSocketRead;
                auto slice_end = deadline;
                auto instructions = cold_socket ? kBrowserReactorTimeSlice : kTimedWakeTimeSlice;
                if (!residency.resident && !cold_socket) {
                    if (!file_relay) return kThreadYielded;
                    // Adjacent file calls can share a relay during startup
                    // without keeping the thread on the foreground worker.
                    slice_end = std::min(deadline, after_call + std::chrono::microseconds(250));
                    instructions = 16'384;
                }
                const auto compilation = residency.resident || cold_socket ? JitCompilation::Reactor
                                                                           : JitCompilation::SharedOnly;
                const auto status = RunSlice(dbt, thread, cpu, true, nullptr, instructions, slice_end, compilation, &slice);
                slice.Charge(thread, Clock::now());
                return status;
            }
            const bool reactor = thread.notification_deadline != kNoDeadline &&
                                 thread.notification_deadline > Clock::now();
            return RunSlice(dbt, thread, cpu, true, nullptr, 1048576, deadline,
                            reactor ? JitCompilation::Reactor : JitCompilation::Enabled);
        };
        try {
            status = execute();
        } catch (const GuestFault& fault) {
            status = fault.status;
        } catch (const std::bad_alloc&) {
            status = WA_ERR_NOMEM;
        } catch (...) {
            status = WA_ERR_INTERNAL;
        }
        if (status == kThreadYielded || status == kThreadForeground || status == kThreadParked) return status;
        if (status == kThreadGuestCallback) {
            if (foreground) return kThreadYielded;
            continue;
        }
        if (!frame) break;
        frame->call->status = status;
        if (status == WA_OK) frame->call->result = cpu.arm64.gprs[0];
        frame->returned = true;
        if (foreground) return kThreadYielded;
    }
    thread.resumable = false;
    ResetKernWait(dbt, thread);
    thread.wait = {};
    dbt.native_workers->Disarm(thread);
    thread.status = status == kThreadExited ? WA_OK : status;
    if (status == WA_OK) {
        wa_guest_call_result_t result{};
        ReadResult(dbt.arch, *thread.cpu, result);
        thread.result = result.gpr[0];
    }
    if (!foreground && (thread.needs_exit_hook || !thread.tls_keys.empty() ||
        !thread.cleanup_handlers.empty() || !thread.thread_exit_handlers.empty() || thread.dns_request)) {
        thread.foreground_exit = true;
        thread.defer_handoff = true;
        thread.handoff_symbol = "thread-exit:destructors";
        return kThreadForeground;
    }
    FinishNativeGuest(dbt, thread);
    return thread.status;
}
#endif

void wa::dbt::ReleaseThread(wa_dbt& dbt, GuestThread& thread) {
    ResetKernWait(dbt, thread);
#ifdef __EMSCRIPTEN__
    if (const auto request = std::exchange(thread.dns_request, 0)) CancelBrowserDns(request);
    thread.native_callback.reset();
#endif
    uint64_t stack_base;
    {
        std::lock_guard lock(dbt.scheduler_mutex);
        stack_base = std::exchange(thread.stack_base, 0);
    }
    if (thread.owns_stack && stack_base)
        softmmu::Unmap(dbt.mmu, stack_base - WA_PAGE_SIZE, thread.stack_size + WA_PAGE_SIZE);
    FreeGuest(dbt, std::exchange(thread.errno_address, 0));
    FreeGuest(dbt, std::exchange(thread.host_entry, 0));
    FreeGuest(dbt, std::exchange(thread.host_errno_address, 0));
    {
        std::shared_lock lock(dbt.images_rwlock);
        FreeGuest(dbt, std::exchange(thread.thread_pointer, 0));
    }
    for (const auto& [control, address] : thread.emutls) FreeGuest(dbt, address);
    thread.emutls.clear();
    thread.cpu.reset();
}

Deadline wa::dbt::NextWorkerWakeup(const wa_dbt& dbt, bool allow_callbacks) {
#ifdef __EMSCRIPTEN__
    if (dbt.native_workers) return dbt.native_workers->NextForegroundWake(allow_callbacks);
#endif
    const auto now = Clock::now();
    auto wakeup = kNoDeadline;
    for (const auto& [id, thread] : dbt.bionic->threads) {
        if (!thread.cpu || thread.running || thread.exited ||
            (thread.callback_deferred && (!allow_callbacks || dbt.defer_callbacks))) continue;
        if (Runnable(thread)) return now;
        wakeup = std::min(wakeup, NextWaitCheck(thread, now));
    }
    return wakeup;
}

#ifdef __EMSCRIPTEN__
static Deadline NextReactorDeadline(const wa_dbt& dbt, Deadline now) {
    auto deadline = kNoDeadline;
    const auto consider = [&](const GuestThread& thread) {
        const auto& wait = thread.wait;
        if (wait.reactor_condition && !wait.ready && wait.deadline > now)
            deadline = std::min(deadline, wait.deadline);
    };
    consider(dbt.bionic->main);
    for (const auto& [id, thread] : dbt.bionic->threads) consider(thread);
    return deadline;
}

bool wa::dbt::HasReactorDeadline(const wa_dbt& dbt, Deadline now) {
    return !dbt.native_workers && NextReactorDeadline(dbt, now) != kNoDeadline;
}

bool wa::dbt::HasDeadlineHandoff(const wa_dbt& dbt, Deadline now) {
    if (dbt.native_workers) return dbt.native_workers->NextForegroundWake(true) <= now;
    const auto pending = [now](const GuestThread& thread) {
        const auto& wait = thread.wait;
        return wait.short_condition && (wait.ready || (wait.wake_dependency && wait.deadline > now));
    };
    return pending(dbt.bionic->main) || std::ranges::any_of(dbt.bionic->threads, [&](const auto& entry) {
        return pending(entry.second);
    });
}
#endif

bool wa::dbt::RunReadyWorker(wa_dbt& dbt, WorkerSelection selection, bool allow_callbacks,
                             [[maybe_unused]] Deadline deadline) {
    // A synchronous native caller might be waiting for this pthread. Its
    // wait loop cannot dispatch Java workers once the callback parks.
    struct CallbackTurn {
        std::optional<Deadline> previous;
        ~CallbackTurn() { resumable_callback_turn = previous; }
    } turn{std::exchange(resumable_callback_turn, std::nullopt)};
    if (allow_callbacks && !CurrentThread(dbt)->running) {
#ifdef __EMSCRIPTEN__
        resumable_callback_turn = deadline;
#else
        resumable_callback_turn = kNoDeadline;
#endif
    }
#ifdef __EMSCRIPTEN__
    if (!dbt.native_workers_initialized && BrowserEventLoopTurn::Active() &&
        CurrentThread(dbt) == &dbt.bionic->main &&
        std::ranges::none_of(dbt.bionic->threads, [](const auto& entry) { return entry.second.running; }))
        InitializeNativeWorkers(dbt);
    if (dbt.native_workers) {
        if (CurrentNativeWorker(dbt)) return false;
        if (dbt.bionic->browser_network) PumpBrowserSocketReadiness();
        return dbt.native_workers->RunForeground(selection, allow_callbacks && !dbt.defer_callbacks, deadline);
    }
#endif
    struct RestoreCallbacks {
        bool& defer;
        bool previous;
        ~RestoreCallbacks() { defer = previous; }
    } restore{dbt.defer_callbacks, dbt.defer_callbacks};
    dbt.defer_callbacks |= !allow_callbacks;
    const auto runnable = [&](const GuestThread& thread) {
        return Runnable(thread) && (!dbt.defer_callbacks || !thread.callback_deferred);
    };
    auto& state = *dbt.bionic;
    const bool expedite_only = selection != WorkerSelection::Any;
    const bool io_only = selection == WorkerSelection::Io;
    const bool timed_condition = ExpireWaits(dbt);
#ifdef __EMSCRIPTEN__
    const bool deadline_only = selection == WorkerSelection::Deadline;
    const auto now = Clock::now();
    const auto reactor_deadline = state.browser_network && timed_condition
        ? NextReactorDeadline(dbt, now) : kNoDeadline;
    const bool reactor_pending = reactor_deadline != kNoDeadline;
    if (deadline_only && (!state.browser_network || !timed_condition)) return false;
    if (expedite_only && !io_only && !timed_condition && !(state.browser_network && state.signaled_pending))
        return false;
#else
    constexpr bool reactor_pending = false;
    if (selection == WorkerSelection::Deadline ||
        (expedite_only && !timed_condition && !state.signaled_pending)) return false;
#endif
    const auto& wait = CurrentThread(dbt)->wait;
    const auto* caller_wait = wait.kind == WaitKind::None ? nullptr : &wait;
    if (caller_wait && caller_wait->ready) return false;
    const auto select = [&](uint64_t after, auto eligible, [[maybe_unused]] bool allow_background = false) {
        auto next = state.threads.upper_bound(after);
        for (size_t count = state.threads.size(); count; --count, ++next) {
            if (next == state.threads.end()) next = state.threads.begin();
            const auto& thread = next->second;
            if (!runnable(thread)) continue;
#ifdef __EMSCRIPTEN__
            if (reactor_pending && !allow_background && IsReactorBackgroundWorker(thread)) continue;
#endif
            if (eligible(thread)) return next;
        }
        return state.threads.end();
    };
    // Resume signaled workers before continuing an existing I/O burst.
    // A socket loop can be waiting for a thread it just signaled to run.
    auto next = state.threads.end();
    bool playback = false;
#ifdef __EMSCRIPTEN__
    bool deadline_dependency = false;
    const unsigned expedited_limit = state.browser_network || timed_condition ? kConsecutiveBoosts : 1;
#else
    const unsigned expedited_limit = timed_condition ? kConsecutiveBoosts : 1;
#endif
#ifdef __EMSCRIPTEN__
    const auto resolve_worker = [&](uint64_t id) {
        auto worker = state.threads.find(id);
        // A waiter can depend on a producer that is itself waiting for a lock
        // or a joining thread. Stop at the first worker that can make progress.
        for (auto remaining = state.threads.size(); worker != state.threads.end() && remaining; --remaining) {
            const auto& thread = worker->second;
            if (runnable(thread)) return worker;
            const auto& blocked = thread.wait;
            if (thread.running || blocked.ready) break;
            if (blocked.kind == WaitKind::Join) {
                worker = state.threads.find(blocked.address);
            } else if (blocked.reacquire_mutex) {
                worker = state.threads.find(wa_kern_mutex_owner(blocked.reacquire_mutex));
            } else if (blocked.kind == WaitKind::Cond && blocked.wake_dependency) {
                worker = state.threads.find(blocked.wake_dependency);
            } else if (blocked.kind == WaitKind::Mutex) {
                worker = state.threads.find(wa_kern_mutex_owner(SyncKey(dbt, blocked.address)));
            } else {
                break;
            }
        }
        return state.threads.end();
    };
    const auto caller_dependency = [&] {
        if (!state.browser_network || selection != WorkerSelection::Any || !caller_wait)
            return state.threads.end();
        uint64_t id = 0;
        if (caller_wait->kind == WaitKind::Join) {
            id = caller_wait->address;
        } else if (caller_wait->reacquire_mutex) {
            id = wa_kern_mutex_owner(caller_wait->reacquire_mutex);
        } else if (caller_wait->kind == WaitKind::Mutex) {
            id = wa_kern_mutex_owner(SyncKey(dbt, caller_wait->address));
        }
        const auto worker = resolve_worker(id);
        if (reactor_pending && worker != state.threads.end() && IsReactorBackgroundWorker(worker->second))
            return state.threads.end();
        return worker;
    };
    if (!reactor_pending) next = caller_dependency();
    if (reactor_pending && state.media_playing && selection == WorkerSelection::Any &&
        now >= state.next_reactor_playback) {
        // An unrelated network handoff can stay active across several decoder
        // deadlines. Give the live pipeline a turn between reactor slices.
        state.next_reactor_playback = now + 2 * kIoPollInterval;
        next = select(state.last_playback_worker, IsPlaybackPipelineWorker, true);
        playback = next != state.threads.end();
    }
    // Service runnable network deadline dependencies before the playback and
    // ordinary I/O queues, including after each ordinary fallback slice.
    if (next == state.threads.end() && state.browser_network && timed_condition && !io_only &&
        (deadline_only || reactor_pending || state.expedited_slices < expedited_limit)) {
        auto earliest = kNoDeadline;
        bool waiter_ready = false;
        const auto ready_reactor = [](const GuestThread& thread) {
            return !thread.epoll_wait_set.expired() && (ReadyPoll(thread) || thread.epoll_notified);
        };
        const auto notified_by_deadline = [now](const GuestThread& thread, Deadline limit) {
            // A relay can inherit an earlier deadline while both waits are active.
            return thread.notification_deadline > now && thread.notification_deadline <= limit;
        };
        if (reactor_pending) {
            next = select(state.last_signaled, ready_reactor);
            if (next != state.threads.end()) earliest = reactor_deadline;
        }
        const auto consider_reactor = [&](const GuestThread& waiter) {
            const auto& condition = waiter.wait;
            if (!condition.reactor_condition || condition.ready || condition.deadline <= now ||
                condition.deadline >= earliest || !condition.wake_dependency) return;
            const auto producer = state.threads.find(condition.wake_dependency);
            if (producer == state.threads.end() || !runnable(producer->second) ||
                IsReactorBackgroundWorker(producer->second)) return;
            earliest = condition.deadline;
            next = producer;
        };
        if (next == state.threads.end() && (deadline_only || reactor_pending)) {
            // An already runnable producer can complete the handoff during
            // this slice. A notified relay can take the next slice.
            consider_reactor(state.main);
            for (const auto& [id, thread] : state.threads) consider_reactor(thread);
        }
        const auto consider = [&](const GuestThread& waiter) {
            const auto& condition = waiter.wait;
            if (!condition.short_condition || condition.deadline >= earliest ||
                (!condition.ready && condition.deadline <= now)) return;
            const auto worker = resolve_worker(condition.ready ? waiter.id : condition.wake_dependency);
            if (worker == state.threads.end() || (reactor_pending && IsReactorBackgroundWorker(worker->second)))
                return;
            earliest = condition.deadline;
            waiter_ready = condition.ready;
            next = worker;
        };
        if (next == state.threads.end()) {
            consider(state.main);
            for (const auto& [id, thread] : state.threads) consider(thread);
        }
        if (next != state.threads.end() && !waiter_ready && next->first == state.last_signaled) {
            // A busy reactor can keep its poll set readable while a notified
            // worker is still preparing the result that will wake the waiter.
            const auto relay = select(state.last_deadline_relay, [&](const GuestThread& thread) {
                return &thread != &next->second && notified_by_deadline(thread, earliest);
            });
            if (relay != state.threads.end()) {
                state.last_deadline_relay = relay->first;
                next = relay;
            }
        }
        if (next == state.threads.end() && reactor_pending) {
            earliest = reactor_deadline;
            next = select(state.last_signaled, [&](const GuestThread& thread) {
                return notified_by_deadline(thread, earliest) ||
                    (!thread.epoll_wait_set.expired() && thread.wait.kind == WaitKind::None && RecentlyPolledEpoll(thread, now));
            });
            if (next == state.threads.end()) {
                next = select(state.last_signaled, [](const GuestThread& thread) {
                    return !thread.epoll_wait_set.expired() && thread.wait.kind == WaitKind::None;
                });
            }
        }
        if (next != state.threads.end()) {
            auto& inherited = next->second.notification_deadline;
            inherited = inherited <= now ? earliest : std::min(inherited, earliest);
            deadline_dependency = true;
        }
    }
    if (deadline_only && !deadline_dependency) return false;
    // Finishing a synchronous call lets the waiting Java stack resume.
    if (reactor_pending && next == state.threads.end()) next = caller_dependency();
    const bool reactor_fallback = reactor_pending && !deadline_dependency;
    if (next == state.threads.end() && state.browser_network &&
        (io_only || state.expedited_slices < expedited_limit)) {
        // Continue socket work after readiness, including TLS processing
        // before the certificate verifier has posted a condition wait.
        next = select(state.last_signaled, [now](const GuestThread& thread) {
            if (thread.wait.kind == WaitKind::None)
                return thread.io_burst && thread.io_burst_slices &&
                    (thread.socket_read_since_condition ||
                     (thread.last_socket_read != Deadline{} && now - thread.last_socket_read < kRecentSocketRead));
            return ReadyPoll(thread) && (thread.wait.kind == WaitKind::Connect || thread.wait.kind == WaitKind::Io);
        });
    }
    // Defer unrelated callbacks after giving ready TCP and TLS workers a turn.
    if (reactor_fallback && next == state.threads.end()) dbt.defer_callbacks = true;
    if (next == state.threads.end() && state.browser_network && !reactor_pending && selection == WorkerSelection::Any &&
        state.media_playing && state.playback_slices < kConsecutivePlaybackSlices) {
        next = select(state.last_playback_worker, IsPlaybackPipelineWorker);
        playback = next != state.threads.end();
    }
#endif
#ifdef __EMSCRIPTEN__
    const bool cold_io = state.browser_network && !state.media_playing;
#else
    constexpr bool cold_io = false;
#endif
    if (next == state.threads.end() && (io_only || state.expedited_slices < expedited_limit) &&
        (state.signaled_pending || timed_condition || io_only || cold_io)) {
#ifdef __EMSCRIPTEN__
        if (state.browser_network) {
            next = select(state.last_signaled, [cold_io, now](const GuestThread& thread) {
                if (thread.wait.kind != WaitKind::None) return ReadyPoll(thread);
                return thread.epoll_notified || (thread.io_burst && thread.io_burst_slices) ||
                       (cold_io && !thread.epoll_wait_set.expired() && RecentlyPolledEpoll(thread, now));
            });
            if (next == state.threads.end() && io_only) {
                next = select(state.last_signaled, [](const GuestThread& thread) {
                    return thread.wait.ready && !thread.wait.error && IsIoWait(thread.wait.kind);
                });
                if (next == state.threads.end()) return false;
            }
        }
#endif
        if (next == state.threads.end())
            next = select(state.last_signaled, [](const GuestThread& thread) {
#ifndef __EMSCRIPTEN__
                if (thread.needs_first_turn) return true;
#endif
                return thread.wait.ready && !thread.wait.error;
            });
#ifndef __EMSCRIPTEN__
        if (next == state.threads.end() && timed_condition) {
            const auto previous = state.threads.find(state.last_signaled);
            if (previous != state.threads.end() && previous->second.io_burst_slices && runnable(previous->second))
                next = previous;
        }
#endif
#ifdef __EMSCRIPTEN__
        if (next == state.threads.end() && (state.browser_network || timed_condition)) {
            // Finish work started by a wakeup before polling event loops whose
            // short I/O timers expired without a signal.
            next = select(state.last_signaled, [](const GuestThread& thread) {
                return thread.io_burst_slices && thread.wait.kind == WaitKind::None;
            });
        }
#endif
        if (next == state.threads.end()) {
            next = select(state.last_signaled, [timed_condition](const GuestThread& thread) {
                return thread.io_burst_slices ||
                    (timed_condition && thread.wait.ready && IsIoWait(thread.wait.kind));
            });
        }
        if (next == state.threads.end() && !reactor_pending) {
            state.signaled_pending = false;
#ifdef __EMSCRIPTEN__
            // A native-only turn can reach a JNI callback while draining I/O.
            // Preserve its boost until the scheduler can enter Java again.
            if (state.browser_network && dbt.defer_callbacks) {
                state.signaled_pending = std::ranges::any_of(state.threads, [](const auto& entry) {
                    const auto& thread = entry.second;
                    return thread.callback_deferred && (thread.io_burst_slices || thread.epoll_notified);
                });
            }
#endif
        }
    }
    const bool expedited = next != state.threads.end();
#ifdef __EMSCRIPTEN__
    if (selection == WorkerSelection::Any) {
        if (playback) {
            state.last_playback_worker = next->first;
            ++state.playback_slices;
        } else {
            state.playback_slices = 0;
        }
    }
#endif
    if (expedited) {
        if (!playback) {
            state.last_signaled = next->first;
            // The deadline pass has its own wall-clock limit. Preserve the
            // regular pump's fairness budget for its subsequent worker turns.
            if (selection != WorkerSelection::Deadline && state.expedited_slices < expedited_limit)
                ++state.expedited_slices;
        }
    } else {
#ifdef __EMSCRIPTEN__
        // Give another worker a turn between bursts while a woken I/O loop
        // has work. Otherwise the burst would end at the fairness limit.
        if (io_only || (expedite_only && !(state.signaled_pending && state.expedited_slices >= expedited_limit)))
            return false;
#else
        if (expedite_only) return false;
#endif
#ifdef __EMSCRIPTEN__
        const auto ordinary = [reactor_pending](const GuestThread& thread) {
            // Disk work can still run as a lock or condition dependency.
            return !reactor_pending || thread.name != "TTNet-AN-File";
        };
#else
        const auto ordinary = [](const GuestThread&) { return true; };
#endif
        next = select(state.last_scheduled, ordinary);
#ifdef __EMSCRIPTEN__
        if (reactor_fallback && next == state.threads.end())
            next = select(state.last_scheduled, ordinary, true);
#endif
        if (next == state.threads.end()) return false;
        state.last_scheduled = next->first;
        state.expedited_slices = 0;
    }
    auto& thread = next->second;
    thread.callback_deferred = false;
#ifdef __EMSCRIPTEN__
    if (thread.wait.resume_after_call) thread.wait = {};
#else
    thread.needs_first_turn = false;
#endif
    const auto& ready = thread.wait;
    if (ready.ready && (IsIoWait(ready.kind) ||
        (!ready.error && (ready.kind == WaitKind::Cond || ready.kind == WaitKind::Futex)))) {
#ifdef __EMSCRIPTEN__
        thread.io_burst = state.browser_network
            ? ReadyPoll(thread) || ready.reactor_condition : IsIoWait(ready.kind);
        thread.io_burst_slices = state.browser_network
            ? (ready.error ? 0 : kBrowserIoBurstSlices) : kIoBurstSlices;
#else
        thread.io_burst_slices = kIoBurstSlices;
#endif
    }
#ifdef __EMSCRIPTEN__
    if (std::exchange(thread.epoll_notified, false)) {
        thread.io_burst = true;
        thread.io_burst_slices = kBrowserIoBurstSlices;
    }
#endif
    // Give a woken event loop enough instructions to drain completions before
    // the next round-robin turn. The boost limit still gives ordinary work a turn.
    auto quantum = expedited && thread.io_burst_slices ? kWakeTimeSlice : kTimeSlice;
#ifdef __EMSCRIPTEN__
    const bool active_reactor = deadline_dependency || (expedited && cold_io && !thread.epoll_wait_set.expired());
    if (state.browser_network) {
        if (active_reactor) quantum = kBrowserReactorTimeSlice;
        else quantum = playback || (expedited && thread.io_burst) ? kTimedWakeTimeSlice : kBrowserTimeSlice;
    } else if (expedited && thread.io_burst_slices && timed_condition) {
        quantum = kTimedWakeTimeSlice;
    }
#endif
    if (thread.io_burst_slices && --thread.io_burst_slices) state.signaled_pending = true;
    {
        ActiveThread active(dbt, thread);
        // A pthread can run across arbitrarily many scheduler slices.
        // Budget this slice and any synchronous guest callbacks it invokes.
        thread.steps_left = kCallBudget;
        int32_t status;
#ifdef __EMSCRIPTEN__
        const auto slice_start = Clock::now();
        const bool active_io = deadline_dependency || thread.io_burst ||
            (timed_condition && RecentlyPolledEpoll(thread, slice_start));
        const auto slice_time = active_reactor ? kBrowserDeadlineSliceTime : kBrowserIoSliceTime;
        const auto time_budget = playback ? kBrowserPlaybackSliceTime :
            (expedited && active_io ? slice_time : kBrowserWorkerSliceTime);
        if (reactor_pending) deadline = std::min(deadline, slice_start + kBrowserIoSliceTime);
        const auto slice_deadline = state.browser_network
            ? std::min(deadline, slice_start + time_budget)
            : kNoDeadline;
        // Compile hot deadline code as needed. Ordinary work can use the
        // existing cache without holding up the next reactor poll.
        const auto compilation = reactor_fallback ? JitCompilation::ReadyOnly
            : reactor_pending ? JitCompilation::Reactor : JitCompilation::Enabled;
#else
        const auto slice_deadline = kNoDeadline;
        constexpr auto compilation = JitCompilation::Enabled;
#endif
        try {
            status = RunSlice(dbt, thread, *thread.cpu, true, caller_wait, quantum, slice_deadline, compilation);
        } catch (const GuestFault& fault) {
            status = fault.status;
        } catch (const std::bad_alloc&) {
            status = WA_ERR_NOMEM;
        }
        if (status == kThreadYielded || thread.callback_deferred) return true;
        thread.io_burst_slices = 0;
        if (status == kThreadParked) return true;
        thread.resumable = false;
        ResetKernWait(dbt, thread);
        thread.wait = {};
        thread.status = status == kThreadExited ? WA_OK : status;
        if (status == WA_OK) {
            wa_guest_call_result_t result{};
            ReadResult(dbt.arch, *thread.cpu, result);
            thread.result = result.gpr[0];
        }
        RunThreadDestructors(dbt);
        if (dbt.on_thread_exit) dbt.on_thread_exit(dbt.thread_exit_context, thread.id);
        thread.exited = true;
        Wake(dbt, WaitKind::Join, thread.id);
        ReleaseThread(dbt, thread);
    }
    if (thread.detached) state.threads.erase(next);
    return true;
}

#ifdef __EMSCRIPTEN__
bool wa::dbt::PumpBrowserCriticalWorkers(wa_dbt& dbt, bool allow_callbacks, Deadline limit) {
    const auto budget = limit - Clock::now();
    if (budget <= Clock::duration::zero()) return false;
    YieldToBrowserIfNeeded();
    const auto now = Clock::now();
    limit = now + budget;
    // Reserve part of each turn for ready sockets while a reactor runs a handoff.
    const auto deadline_limit = std::min(limit, now + kBrowserIoSliceTime);
    const bool deadline = RunReadyWorker(dbt, WorkerSelection::Deadline, allow_callbacks, deadline_limit);
    const bool io = RunReadyWorker(dbt, WorkerSelection::Io, allow_callbacks, limit);
    return deadline || io;
}

void wa::dbt::RefreshEpollNotifications(wa_dbt& dbt) {
    auto& state = *dbt.bionic;
    if (!state.browser_network || dbt.native_workers) return;
    const auto epoch = fd::table_local_epoch(state.fds.get());
    if (std::exchange(state.local_poll_signal, epoch) == epoch) return;
    const auto notify = [&](GuestThread& thread) {
        if (thread.exited) return;
        if (const auto poller = thread.epoll_wait_set.lock()) {
            const auto local = poller->local_epoch.load(std::memory_order_acquire);
            if (std::exchange(thread.epoll_local_epoch, local) == local) return;
            thread.epoll_notified = true;
            state.signaled_pending = true;
            NoteWorkerWake(dbt, thread);
        }
    };
    notify(state.main);
    for (auto& [id, thread] : state.threads) notify(thread);
}

void wa::dbt::NoteBrowserSocketRead(wa_dbt& dbt) {
    auto& thread = *CurrentThread(dbt);
    thread.last_socket_read = Clock::now();
    thread.socket_read_since_condition = true;
    // An event loop can read immediately from a continuously readable socket.
    // Reward progress even when the preceding poll did not need to park.
    if (!dbt.native_workers && thread.running && thread.cpu) {
        thread.io_burst = true;
        thread.io_burst_slices = kBrowserIoBurstSlices;
        dbt.bionic->signaled_pending = true;
    }
}
#endif

void wa::dbt::ArmWait(wa_dbt& dbt, WaitKind kind, uint64_t address, Deadline deadline) {
    auto& thread = *CurrentThread(dbt);
    if (thread.wait.kind != WaitKind::None) return;
    thread.wait = {kind, address, deadline};
#ifdef __EMSCRIPTEN__
    if (dbt.native_workers) {
        std::lock_guard lock(dbt.scheduler_mutex);
        dbt.native_workers->Arm(thread);
    }
#endif
}

int wa::dbt::Park(wa_dbt& dbt, WaitKind kind, uint64_t address, Deadline deadline) {
    auto& thread = *CurrentThread(dbt);
    auto& wait = thread.wait;
#ifdef __EMSCRIPTEN__
    if (auto* pool = dbt.native_workers.get()) {
        ArmWait(dbt, kind, address, deadline);
        if (wait.kind != kind || wait.address != address) return GuestErrno(EDEADLK);
        if (!pool->RefreshCurrentWait(thread) && thread.resumable) throw GuestFault{kThreadParked};
        if (!wait.ready && CurrentNativeWorker(dbt)) return GuestErrno(EDEADLK);
        auto next_media_pump = Clock::now();
        while (!wait.ready) {
            if (Clock::now() >= next_media_pump && dbt.bionic->pump_wait_media) {
                dbt.bionic->pump_wait_media();
                next_media_pump = Clock::now() + kIoPollInterval;
            }
            if (!RunReadyWorker(dbt) && !wait.ready && !pool->WaitForProgress(thread)) {
                wait.error = GuestErrno(EDEADLK);
                break;
            }
        }
        const auto error = wait.error;
        wait = {};
        pool->Disarm(thread);
        return error;
    }
#endif
    if (wait.kind == WaitKind::None) {
#ifdef __EMSCRIPTEN__
        // Attribute a readiness notification to the producer before it parks
        // on a condition that may depend on the notified reactor.
        if (dbt.bionic->browser_network && kind == WaitKind::Cond && deadline != kNoDeadline)
            RefreshEpollNotifications(dbt);
#endif
        wait = {kind, address, deadline};
#ifdef __EMSCRIPTEN__
        if (dbt.bionic->browser_network && kind == WaitKind::Cond && deadline != kNoDeadline) {
            const auto now = Clock::now();
            // A short timer alone is common in background queues. A socket
            // read can precede the handoff by several busy guest turns.
            // Spend the read only on a reactor wait. Brief condition waits
            // between receiving data and posting a handoff can use the same
            // evidence for scheduling without consuming it.
            const bool known_producer = thread.network_condition == address && thread.network_wait_producer;
            const bool short_wait = deadline > now && deadline - now <= kShortConditionWait;
            const auto notified_reactor = std::ranges::find_if(thread.worker_notifications,
                [&](const GuestThread::Notification& notice) {
                    if (!short_wait || !notice.worker || now - notice.time >= kRecentWorkerWake) return false;
                    const auto* worker = FindThread(dbt, notice.worker);
                    return worker && !worker->exited && !worker->epoll_wait_set.expired();
                });
            const bool has_notified_reactor = notified_reactor != thread.worker_notifications.end();
            wait.short_condition = short_wait &&
                (known_producer || thread.socket_read_since_condition || has_notified_reactor);
            wait.reactor_condition = wait.short_condition && deadline - now >= std::chrono::milliseconds(250);
            if (wait.short_condition && known_producer) wait.wake_dependency = thread.network_wait_producer;
            if (wait.reactor_condition) {
                thread.socket_read_since_condition = false;
                // The waiter may have just posted work to its reactor for the first time.
                if (!wait.wake_dependency && has_notified_reactor)
                    wait.wake_dependency = notified_reactor->worker;
                const auto inherit_deadline = [&](GuestThread& worker) {
                    if (worker.notification_deadline <= now) worker.notification_deadline = kNoDeadline;
                    worker.notification_deadline = std::min(worker.notification_deadline, deadline);
                };
                const auto promote = [&](auto&& self, const GuestThread& source, Deadline since, unsigned depth) -> void {
                    for (const auto& notice : source.worker_notifications) {
                        if (!notice.worker || notice.time < since) break;
                        auto* target = FindThread(dbt, notice.worker);
                        if (!target || target == &thread || target->exited || IsReactorBackgroundWorker(*target)) continue;
                        inherit_deadline(*target);
                        if (depth) self(self, *target, notice.time, depth - 1);
                    }
                };
                promote(promote, thread, now - kRecentWorkerWake, 2);
                // Before a waiter learns its producer, a reactor may already
                // have dispatched the job and parked waiting for its relays.
                const auto promote_reactor = [&](GuestThread& reactor) {
                    if (&reactor == &thread || reactor.epoll_wait_set.expired() || reactor.exited ||
                        IsReactorBackgroundWorker(reactor)) return;
                    inherit_deadline(reactor);
                    promote(promote, reactor, now - kRecentWorkerWake, 2);
                };
                promote_reactor(dbt.bionic->main);
                for (auto& [id, reactor] : dbt.bionic->threads) promote_reactor(reactor);
                thread.worker_notifications = {};
            }
            if (wait.reactor_condition && thread.resumable && !dbt.defer_callbacks) {
                // The producer may already be runnable when the waiter parks.
                const auto limit = now + kBrowserDeadlineSliceTime;
                while (!wait.ready && Clock::now() < limit &&
                       RunReadyWorker(dbt, WorkerSelection::Deadline, true, limit)) {}
            }
        }
#endif
    }
    if (wait.kind != kind || wait.address != address) return GuestErrno(EDEADLK);
    ExpireWaits(dbt);
    if (!wait.ready) {
        thread.io_burst_slices = 0;
    }
    if (!wait.ready && thread.resumable) throw GuestFault{kThreadParked};
#ifdef __EMSCRIPTEN__
    auto next_media_pump = Clock::now();
#endif
    while (!wait.ready) {
#ifdef __EMSCRIPTEN__
        const auto now = Clock::now();
        if (dbt.bionic->pump_wait_media && now >= next_media_pump) {
            YieldToBrowserIfNeeded();
            dbt.bionic->pump_wait_media();
            next_media_pump = Clock::now() + kIoPollInterval;
        }
        if (dbt.bionic->browser_network &&
            PumpBrowserCriticalWorkers(dbt, !dbt.defer_callbacks, now + kBrowserCheckpointTurn)) continue;
#endif
        if (!RunReadyWorker(dbt) && !wait.ready && !SleepUntilProgress(dbt)) {
            wait.error = GuestErrno(EDEADLK);
            break;
        }
    }
    const auto error = wait.error;
    wait = {};
    return error;
}

void wa::dbt::Yield(wa_dbt& dbt) {
    if (CurrentThread(dbt)->resumable) throw GuestFault{kThreadYielded};
    RunReadyWorker(dbt);
}

bool wa::dbt::IsExecutable(const wa_dbt& dbt, uint64_t entry) {
    if (!entry || IsSyntheticPc(entry) || !ValidEntry(dbt.arch, entry) ||
        CheckMappedAccess(&dbt, entry, 1, WA_PROT_EXEC) != WA_OK) return false;
    uint8_t byte;
    return softmmu::Read(dbt.mmu, entry & ~uint64_t{1}, {&byte, 1}, WA_PROT_EXEC).status == WA_OK;
}

int32_t wa::dbt::PrepareJitStack(wa_dbt& dbt, uint64_t& sp) {
    std::lock_guard lock(dbt.mutex);
    auto& thread = *CurrentThread(dbt);
    if (thread.depth) return WA_ERR_BUSY;
    const auto status = EnsureStack(dbt, thread);
    if (status == WA_OK)
        sp = thread.stack_base + thread.stack_size;
    return status;
}

int32_t wa::dbt::DispatchHostStub(wa_dbt& dbt, uint64_t address, void* state) {
    if (address < WA_HOST_STUB_BASE || address >= WA_HOST_STUB_LIMIT)
        return WA_ERR_FAULT;
    try {
        std::lock_guard lock(dbt.mutex);
        auto& thread = *CurrentThread(dbt);
        if (thread.depth) return WA_ERR_BUSY;
        // Reverse callbacks inherit the JIT frame's stack through InvokeHost.
        thread.steps_left = kCallBudget;
        const CallDepth frame{thread.depth};
        return dbt.arch == WA_ARCH_ARM32 ? RunHost(dbt, address, *static_cast<Arm32State*>(state))
                                         : RunHost(dbt, address, *static_cast<Arm64State*>(state));
    } catch (const std::bad_alloc&) {
        return WA_ERR_NOMEM;
    } catch (...) {
        return WA_ERR_INTERNAL;
    }
}

wa_dbt_t* wa_dbt_create(wa_guest_arch_t arch, wa_softmmu_t* mmu) {
    if (!mmu || (arch != WA_ARCH_ARM32 && arch != WA_ARCH_ARM64))
        return nullptr;
    try {
        auto dbt = std::make_unique<wa_dbt>(arch, mmu);
        wa::dbt::RegisterBuiltins(*dbt);
        return dbt.release();
    } catch (...) {
        return nullptr;
    }
}

void wa_dbt_destroy(wa_dbt_t* dbt) { delete dbt; }

int32_t wa_dbt_register_symbol(wa_dbt_t* dbt, const char* soname_or_null, const char* symbol_name,
                               wa_host_symbol_fn fn, void* user) {
    if (!dbt || !symbol_name || !*symbol_name || !fn)
        return WA_ERR_INVALID;
    try {
        std::lock_guard lock(dbt->mutex);
        return wa::dbt::RegisterHost(*dbt, soname_or_null ? soname_or_null : "", symbol_name, fn,
                                     user);
    } catch (const std::bad_alloc&) {
        return WA_ERR_NOMEM;
    }
}

int32_t wa_dbt_register_data(wa_dbt_t* dbt, const char* soname, const char* name, uint64_t address) {
    if (!dbt || !name || !*name) return WA_ERR_INVALID;
    try {
        std::lock_guard lock(dbt->mutex);
        return RegisterData(*dbt, soname ? soname : "", name, address, false);
    } catch (const std::bad_alloc&) {
        return WA_ERR_NOMEM;
    }
}

int32_t wa_dbt_find_symbol(const wa_dbt_t* dbt, const char* symbol_name, uint64_t* out_vaddr) {
    if (!dbt || !symbol_name || !out_vaddr)
        return WA_ERR_INVALID;
    std::lock_guard lock(dbt->mutex);
    for (const auto& image : dbt->images) {
        const auto found = image.exports.find(std::string_view{symbol_name});
        if (found != image.exports.end()) {
            *out_vaddr = found->second;
            return WA_OK;
        }
    }
    return WA_ERR_NOENT;
}

int32_t wa_dbt_call(wa_dbt_t* dbt, uint64_t entry_vaddr, const uint64_t* args, uint32_t arg_count,
                    uint64_t* out_ret) {
    if (arg_count > 6)
        return WA_ERR_INVALID;
    return wa_dbt_call_f32(dbt, entry_vaddr, args, arg_count, nullptr, 0, out_ret);
}

int32_t wa_dbt_call_f32(wa_dbt_t* dbt, uint64_t entry_vaddr, const uint64_t* int_args,
                        uint32_t int_count, const float* fp_args, uint32_t fp_count,
                        uint64_t* out_ret) {
    if (!dbt || !out_ret || int_count > 8 || fp_count > 8 ||
        (int_count && !int_args) || (fp_count && !fp_args) ||
        (dbt->arch == WA_ARCH_ARM32 && int_count + fp_count > 8) ||
        !ValidEntry(dbt->arch, entry_vaddr))
        return WA_ERR_INVALID;
    wa_guest_call_frame_t frame{};
    std::array<uint32_t, 8> words{};
    if (dbt->arch == WA_ARCH_ARM32) {
        if (int_count) std::copy_n(int_args, int_count, words.begin());
        for (uint32_t i = 0; i < fp_count; ++i)
            words[int_count + i] = std::bit_cast<uint32_t>(fp_args[i]);
        std::copy_n(words.begin(), 4, frame.gpr);
        if (int_count + fp_count > 4) {
            frame.stack = words.data() + 4;
            frame.stack_size = (int_count + fp_count - 4) * sizeof(uint32_t);
        }
    } else {
        if (int_count) std::copy_n(int_args, int_count, frame.gpr);
        for (uint32_t i = 0; i < fp_count; ++i)
            frame.fp_bits[i] = std::bit_cast<uint32_t>(fp_args[i]);
    }
    wa_guest_call_result_t result{};
    const auto status = wa_dbt_call_abi(dbt, entry_vaddr, &frame, &result);
    if (status == WA_OK) *out_ret = result.gpr[0];
    return status;
}

static int32_t CallAbi(wa_dbt_t* dbt, uint64_t entry_vaddr, const wa_guest_call_frame_t* frame,
                       wa_guest_call_result_t* out, uint64_t budget) {
    if (!dbt || !frame || !out || (frame->stack_size && !frame->stack) ||
        !ValidEntry(dbt->arch, entry_vaddr))
        return WA_ERR_INVALID;
    try {
        const BootProfile::Scope phase(BootProfile::Dbt);
        std::lock_guard lock(dbt->mutex);
        wa_guest_call_result_t result{};
        const auto status = Call(*dbt, entry_vaddr, *frame, result, budget);
        if (status == WA_OK) *out = result;
        return status;
    } catch (const GuestFault& fault) {
        return fault.status;
    } catch (const std::bad_alloc&) {
        return WA_ERR_NOMEM;
    } catch (...) {
        return WA_ERR_INTERNAL;
    }
}

int32_t wa_dbt_call_abi(wa_dbt_t* dbt, uint64_t entry_vaddr, const wa_guest_call_frame_t* frame,
                       wa_guest_call_result_t* out) {
    return CallAbi(dbt, entry_vaddr, frame, out, kCallBudget);
}

int32_t wa::dbt::CallJniMethod(wa_dbt& dbt, uint64_t entry, const wa_guest_call_frame_t& frame,
                               wa_guest_call_result_t& result) {
    std::lock_guard lock(dbt.mutex);
    // JNI can call another native method from a managed callback. The nested
    // invocation has its own watchdog, independent of the suspended caller.
    if (
#ifdef __EMSCRIPTEN__
        dbt.bionic->browser_network &&
#endif
        CurrentThread(dbt)->depth) {
        const ScopedCallBudget budget(*CurrentThread(dbt), kJniMethodBudget);
        return CallAbi(&dbt, entry, &frame, &result, kJniMethodBudget);
    }
    return CallAbi(&dbt, entry, &frame, &result, kJniMethodBudget);
}

int32_t wa::dbt::CallInitializer(wa_dbt& dbt, uint64_t entry) {
    wa_guest_call_result_t result{};
    return CallInitializer(dbt, entry, {}, result);
}

int32_t wa::dbt::CallInitializer(wa_dbt& dbt, uint64_t entry, const wa_guest_call_frame_t& frame,
                                 wa_guest_call_result_t& result) {
    std::lock_guard lock(dbt.mutex);
    // An initializer can run inside dlopen from another guest native call.
    // Its watchdog allowance is independent of the caller's remaining steps.
    const ScopedCallBudget budget(*CurrentThread(dbt), kInitializerBudget);
    return CallAbi(&dbt, entry, &frame, &result, kInitializerBudget);
}

int32_t wa_dbt_compile_wasm_unit(wa_dbt_t* dbt, uint64_t entry_vaddr, uint8_t** out_wasm_bytes,
                                 size_t* out_wasm_len) {
    if (!dbt || entry_vaddr >= WA_HOST_STUB_BASE || !ValidEntry(dbt->arch, entry_vaddr))
        return WA_ERR_INVALID;
    const auto pc = dbt->arch == WA_ARCH_ARM32 ? Arm32PC(entry_vaddr) : entry_vaddr;
    return wa::dbt::CompileWasmLocation(*dbt, pc, out_wasm_bytes, out_wasm_len);
}

int32_t wa::dbt::CompileWasmLocation(wa_dbt& dbt, uint64_t pc, uint8_t** out_bytes,
                                     size_t* out_length) {
    const rt::arm32::Location location{pc};
    const bool arm32 = dbt.arch == WA_ARCH_ARM32;
    const auto address = arm32 ? location.Address() : pc;
    const auto alignment = arm32 && location.Thumb() ? 2u : 4u;
    if (!out_bytes || !out_length || address >= WA_HOST_STUB_BASE || address % alignment)
        return WA_ERR_INVALID;
    *out_bytes = nullptr;
    *out_length = 0;
    try {
        std::lock_guard lock(dbt.mutex);
        WasmCodeRegion code;
        if (const auto status = PinWasmCode(dbt, pc, code, false); status != WA_OK)
            return status;
        WasmCompileScratch scratch;
        if (const auto status = CompileUnit(dbt, code, {.entry_pc = pc}, scratch); status != WA_OK)
            return status;
        const auto bytes = wasm::ModuleBytes(scratch.result);
        auto* buffer = static_cast<uint8_t*>(std::malloc(bytes.size()));
        if (!buffer) return WA_ERR_NOMEM;
        std::memcpy(buffer, bytes.data(), bytes.size());
        *out_bytes = buffer;
        *out_length = bytes.size();
        ++Counters(dbt).stats.wasm_units_compiled;
        Counters(dbt).stats.wasm_bytes_emitted += bytes.size();
        return WA_OK;
    } catch (const std::bad_alloc&) {
        return WA_ERR_NOMEM;
    } catch (...) {
        return WA_ERR_INTERNAL;
    }
}

void wa_dbt_free_buffer(void* ptr) {
    std::free(ptr);
}

void wa_dbt_get_stats(const wa_dbt_t* dbt, wa_dbt_stats_t* out_stats) {
    if (!dbt || !out_stats)
        return;
    std::lock_guard lock(dbt->mutex);
#ifdef __EMSCRIPTEN__
    if (dbt->native_workers) {
        *out_stats = dbt->native_workers->ReadCounters().stats;
        return;
    }
#endif
    *out_stats = dbt->foreground.stats;
}
