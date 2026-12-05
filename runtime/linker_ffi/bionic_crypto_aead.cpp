#include "bionic_crypto.h"

#ifdef WA_GUEST_BORINGSSL

#include "bionic_internal.h"
#include "guest_callback.h"
#include "softmmu_internal.h"

#include <algorithm>
#include <memory>
#include <shared_mutex>

#include <openssl/aead.h>
#include <openssl/crypto.h>
#include <openssl/err.h>

namespace wa::dbt {
namespace {

constexpr std::string_view kInit = "EVP_AEAD_CTX_init_with_direction";
constexpr std::string_view kInitLegacy = "EVP_AEAD_CTX_init";
constexpr std::string_view kOpen = "EVP_AEAD_CTX_open";
constexpr std::string_view kSeal = "EVP_AEAD_CTX_seal";
constexpr std::string_view kSealScatter = "EVP_AEAD_CTX_seal_scatter";
constexpr std::string_view kCleanup = "EVP_AEAD_CTX_cleanup";
constexpr std::string_view kZero = "EVP_AEAD_CTX_zero";

// libttcrypto's EVP_AEAD_CTX_new and EVP_AEAD_CTX_zero use this size. Read
// these bytes only as an identity check. The host AEAD has its own layout.
constexpr size_t kGuestContextSize = 600;
constexpr size_t kTagLengthOffset = 0x250;
constexpr size_t kNextNonceOffset = 0x238;
constexpr size_t kNonceMaskOffset = 0x240;
constexpr size_t kFirstNonceOffset = 0x248;
constexpr size_t kNonceSize = 12;
constexpr size_t kTagSize = 16;

enum class NoncePolicy { Stateless, Tls12, Tls13 };

template<size_t Size>
struct CleansedArray {
    std::array<uint8_t, Size> bytes{};
    ~CleansedArray() { OPENSSL_cleanse(bytes.data(), bytes.size()); }
};

struct AeadContext {
    CleansedArray<kGuestContextSize> guest_state;
    bssl::UniquePtr<EVP_AEAD_CTX> native;
    NoncePolicy nonce = NoncePolicy::Stateless;
    bool seal = false, open = false;
    mutable wa::FutexMutex seal_mutex;
};

wa::FutexMutex contexts_mutex;
std::map<const BionicState*, std::unordered_map<uint64_t, std::shared_ptr<const AeadContext>>> contexts;

std::shared_ptr<const AeadContext> FindContext(const wa_host_call_ctx_t& ctx) {
    std::lock_guard lock(contexts_mutex);
    const auto owner = contexts.find(ctx.dbt->bionic.get());
    if (owner == contexts.end()) return {};
    const auto found = owner->second.find(ctx.args[0]);
    return found == owner->second.end() ? nullptr : found->second;
}

void ForgetContext(const wa_host_call_ctx_t& ctx) {
    std::lock_guard lock(contexts_mutex);
    const auto owner = contexts.find(ctx.dbt->bionic.get());
    if (owner != contexts.end()) owner->second.erase(ctx.args[0]);
}

struct Algorithm {
    std::string_view getter;
    const EVP_AEAD* (*native)();
    size_t key_size;
    NoncePolicy nonce = NoncePolicy::Stateless;
};

// The native GCM operation uses the caller's complete nonce and AAD. TLS
// sealing keeps its nonce tracker in guest memory for all callers to share.
constexpr Algorithm kAlgorithms[] = {
    {"EVP_aead_aes_128_gcm_tls13", EVP_aead_aes_128_gcm, 16, NoncePolicy::Tls13},
    {"EVP_aead_aes_128_gcm_tls12", EVP_aead_aes_128_gcm, 16, NoncePolicy::Tls12},
    {"EVP_aead_aes_128_gcm", EVP_aead_aes_128_gcm, 16},
    {"EVP_aead_aes_256_gcm_tls13", EVP_aead_aes_256_gcm, 32, NoncePolicy::Tls13},
    {"EVP_aead_aes_256_gcm_tls12", EVP_aead_aes_256_gcm, 32, NoncePolicy::Tls12},
    {"EVP_aead_aes_256_gcm", EVP_aead_aes_256_gcm, 32},
    {"EVP_aead_chacha20_poly1305", EVP_aead_chacha20_poly1305, 32},
};

std::array<uint64_t, std::size(kAlgorithms)> AlgorithmGetters(const wa_dbt& dbt, std::string_view initializer,
                                                              uint64_t init, uint64_t key_size) {
    std::array<uint64_t, std::size(kAlgorithms)> getters{};
    std::shared_lock lock(dbt.images_rwlock);
    for (const auto& image : dbt.images) {
        if (image.soname != kGuestCryptoLibrary) continue;
        const auto found_init = image.exports.find(initializer);
        if (found_init == image.exports.end() || found_init->second != init) continue;
        for (size_t i = 0; i < getters.size(); ++i) {
            if (kAlgorithms[i].key_size != key_size) continue;
            if (const auto getter = image.exports.find(kAlgorithms[i].getter); getter != image.exports.end())
                getters[i] = getter->second;
        }
        break;
    }
    return getters;
}

bool HasNonceLayout(const wa_host_call_ctx_t& ctx, NoncePolicy policy) {
    if (policy == NoncePolicy::Stateless) return true;
    // The guest AEAD descriptor's seal_scatter callback shares this counter
    // between seal and seal_scatter. Check the version-specific loads/stores.
    const auto seal = GuestMemory(ctx).Read<uint64_t>(ctx.args[1] + 0x28);
    softmmu::CpuAccess code(ctx.mmu);
    const auto matches = [&](size_t offset, uint32_t expected) {
        uint32_t word;
        return code.Read(seal + offset, {reinterpret_cast<uint8_t*>(&word), sizeof(word)},
                         WA_PROT_EXEC).status == WA_OK && word == expected;
    };
    if (policy == NoncePolicy::Tls12)
        return matches(0x1c, 0xf10030df) && matches(0x30, 0xf9411f28) && matches(0x78, 0xf9011f2d);
    return matches(0x1c, 0xf10030df) && matches(0x28, 0x39492328) && matches(0x34, 0xf9012320) &&
           matches(0x38, 0x3909233f) && matches(0x5c, 0xf9411f29) && matches(0x98, 0xf9011f28);
}

template<bool Legacy = false>
GuestCallback Init(wa_host_call_ctx_t ctx) {
    ForgetContext(ctx);
    const auto original = ctx.ret1;
    const auto result = co_await GuestCallback::Call{original, std::span(ctx.args).first<6>()};
    const auto direction = static_cast<uint32_t>(ctx.args[5]);
    const bool sealing = Legacy || direction == evp_aead_seal;
    const bool opening = Legacy || direction == evp_aead_open;
    if (result != 1 || (!sealing && !opening)) co_return result;
    const auto address = ctx.args[0], key = ctx.args[2], key_size = ctx.args[3], tag_size = ctx.args[4];
    // An aliased key might have been overwritten by the guest constructor.
    if ((key_size != 16 && key_size != 32) || (tag_size != 0 && tag_size != kTagSize) ||
        (key < address ? address - key < key_size : key - address < kGuestContextSize)) co_return result;
    try {
        const auto getters = AlgorithmGetters(*ctx.dbt, Legacy ? kInitLegacy : kInit, original, key_size);
        const Algorithm* algorithm = nullptr;
        for (size_t i = 0; i < getters.size(); ++i) {
            if (getters[i] && (co_await GuestCallback::Call{getters[i]}) == ctx.args[1]) {
                algorithm = &kAlgorithms[i];
                break;
            }
        }
        if (!algorithm || (sealing && !HasNonceLayout(ctx, algorithm->nonce))) co_return result;
        const GuestMemory memory(ctx);
        auto context = std::make_shared<AeadContext>();
        memory.Read(address, context->guest_state.bytes.data(), context->guest_state.bytes.size());
        if (context->guest_state.bytes[kTagLengthOffset] != kTagSize) co_return result;
        context->seal = sealing;
        context->open = opening;
        context->nonce = algorithm->nonce;
        CleansedArray<32> key_bytes;
        memory.Read(key, key_bytes.bytes.data(), key_size);

        const auto error_mark = ERR_set_mark();
        context->native.reset(EVP_AEAD_CTX_new(algorithm->native(), key_bytes.bytes.data(), key_size, kTagSize));
        if (error_mark) ERR_pop_to_mark();
        else ERR_clear_error();
        if (context->native) {
            std::lock_guard lock(contexts_mutex);
            contexts[ctx.dbt->bionic.get()].insert_or_assign(address, std::move(context));
        }
    } catch (const GuestFault&) {
        // The guest initialized its own context successfully.
    } catch (const std::bad_alloc&) {
    }
    co_return result;
}

GuestCallback Cleanup(wa_host_call_ctx_t ctx) {
    ForgetContext(ctx);
    co_return co_await GuestCallback::Call{ctx.ret1, std::span(ctx.args).first<1>()};
}

template<GuestCallback (*Routine)(wa_host_call_ctx_t)>
int32_t Lifecycle(wa_host_call_ctx_t* ctx, void* original) {
    // The private callback frame carries the guest entry across suspensions.
    auto call = *ctx;
    call.ret1 = reinterpret_cast<uintptr_t>(original);
    InvokeGuestCallback(call, Routine);
    ctx->ret0 = call.ret0;
    return WA_OK;
}

bool OpenRecord(wa_host_call_ctx_t& ctx) {
    const auto& [address, out, out_size, out_capacity, nonce, nonce_size, in, in_size] = ctx.args;
    if (nonce_size != 12 || in_size < 16 || in_size > kMaxCryptoBuffer || out_capacity < in_size - 16 ||
        !out_size || (in != out && (in < out ? out - in < in_size : in - out < out_capacity)))
        return false;
    const auto context = FindContext(ctx);
    if (!context || !context->open) return false;

    const GuestMemory memory(ctx);
    const auto stack = memory.Read<std::array<uint64_t, 2>>(ctx.sp);
    const auto [aad, aad_size] = stack;
    if (aad_size > 64) return false;
    CleansedArray<kGuestContextSize> guest;
    memory.Read(address, guest.bytes.data(), guest.bytes.size());
    if (CRYPTO_memcmp(guest.bytes.data(), context->guest_state.bytes.data(), guest.bytes.size())) return false;

    const auto nonce_bytes = memory.Read<std::array<uint8_t, 12>>(nonce);
    std::array<uint8_t, 64> aad_bytes;
    memory.Read(aad, aad_bytes.data(), aad_size);
    struct Record {
        std::vector<uint8_t> bytes;
        ~Record() { OPENSSL_cleanse(bytes.data(), bytes.size()); }
    } record{std::vector<uint8_t>(in_size)};
    memory.Read(in, record.bytes.data(), record.bytes.size());
    size_t size = 0;
    const auto error_mark = ERR_set_mark();
    const auto ok = EVP_AEAD_CTX_open(context->native.get(), record.bytes.data(), &size,
        std::min<uint64_t>(out_capacity, in_size), nonce_bytes.data(), nonce_bytes.size(),
        record.bytes.data(), record.bytes.size(), aad_bytes.data(), aad_size);
    if (error_mark) ERR_pop_to_mark();
    else ERR_clear_error();
    if (!ok) return false;

    memory.Write(out, record.bytes.data(), size);
    memory.Write<uint64_t>(out_size, size);
    ctx.ret0 = 1;
    return true;
}

int32_t Open(wa_host_call_ctx_t* ctx, void* original) {
    try {
        if (OpenRecord(*ctx)) return WA_OK;
    } catch (const std::bad_alloc&) {
    }
    // Preserve guest authentication errors and output clearing on rejection.
    return TailCallGuestCrypto(*ctx, original);
}

bool Overlaps(uint64_t first, uint64_t first_size, uint64_t second, uint64_t second_size) {
    return first_size && second_size && (first <= second ? second - first < first_size : first - second < second_size);
}

bool SealNonce(const AeadContext& context, std::span<uint8_t> state, const std::array<uint8_t, kNonceSize>& nonce) {
    const auto original = context.guest_state.bytes.data();
    if (context.nonce == NoncePolicy::Stateless)
        return !CRYPTO_memcmp(state.data(), original, state.size());

    const bool tls13 = context.nonce == NoncePolicy::Tls13;
    const auto suffix = tls13 ? kFirstNonceOffset + 1 : kNextNonceOffset + sizeof(uint64_t);
    if (CRYPTO_memcmp(state.data(), original, kNextNonceOffset) ||
        CRYPTO_memcmp(state.data() + suffix, original + suffix, state.size() - suffix)) return false;
    uint64_t counter = 0, minimum;
    for (const auto byte : std::span(nonce).last<8>()) counter = (counter << 8) | byte;
    std::memcpy(&minimum, state.data() + kNextNonceOffset, sizeof(minimum));
    if (tls13) {
        if (state[kFirstNonceOffset]) {
            if (state[kFirstNonceOffset] != 1 || minimum) return false;
            std::memcpy(state.data() + kNonceMaskOffset, &counter, sizeof(counter));
            state[kFirstNonceOffset] = 0;
            counter = 0;
        } else {
            uint64_t mask;
            std::memcpy(&mask, state.data() + kNonceMaskOffset, sizeof(mask));
            counter ^= mask;
        }
    }
    if (counter == UINT64_MAX || counter < minimum) return false;
    const auto next = counter + 1;
    std::memcpy(state.data() + kNextNonceOffset, &next, sizeof(next));
    return true;
}

template<bool Scatter>
bool SealRecord(wa_host_call_ctx_t& ctx) {
    const auto address = ctx.args[0], out = ctx.args[1];
    const auto out_size = ctx.args[Scatter ? 3 : 2], capacity = ctx.args[Scatter ? 4 : 3];
    const auto nonce = ctx.args[Scatter ? 5 : 4], nonce_size = ctx.args[Scatter ? 6 : 5];
    const auto in = ctx.args[Scatter ? 7 : 6], tag = Scatter ? ctx.args[2] : 0;
    if (nonce_size != kNonceSize || !out_size) return false;
    const auto context = FindContext(ctx);
    if (!context || !context->seal) return false;

    const GuestMemory memory(ctx);
    uint64_t in_size, extra = 0, extra_size = 0, aad, aad_size;
    if constexpr (Scatter) {
        const auto stack = memory.Read<std::array<uint64_t, 5>>(ctx.sp);
        in_size = stack[0];
        extra = stack[1];
        extra_size = stack[2];
        aad = stack[3];
        aad_size = stack[4];
    } else {
        in_size = ctx.args[7];
        const auto stack = memory.Read<std::array<uint64_t, 2>>(ctx.sp);
        aad = stack[0];
        aad_size = stack[1];
    }
    if (in_size > kMaxCryptoBuffer || extra_size > kMaxCryptoBuffer - in_size || aad_size > 64) return false;
    const auto produced = in_size + extra_size + kTagSize;
    const auto out_span = Scatter ? in_size : capacity;
    if (capacity < (Scatter ? extra_size + kTagSize : produced) ||
        (in != out && Overlaps(in, in_size, out, out_span)) ||
        Overlaps(address, kGuestContextSize, out, out_span) ||
        Overlaps(address, kGuestContextSize, out_size, sizeof(uint64_t))) return false;
    if constexpr (Scatter) {
        if (Overlaps(tag, capacity, out, in_size) || Overlaps(tag, capacity, in, in_size) ||
            Overlaps(tag, capacity, address, kGuestContextSize) || Overlaps(extra, extra_size, out, in_size))
            return false;
    }

    std::lock_guard lock(context->seal_mutex);
    CleansedArray<kGuestContextSize> state;
    memory.Read(address, state.bytes.data(), state.bytes.size());
    const auto nonce_bytes = memory.Read<std::array<uint8_t, kNonceSize>>(nonce);
    if (!SealNonce(*context, state.bytes, nonce_bytes)) return false;

    std::array<uint8_t, 64> aad_bytes;
    memory.Read(aad, aad_bytes.data(), aad_size);
    struct Record {
        std::vector<uint8_t> bytes;
        ~Record() { OPENSSL_cleanse(bytes.data(), bytes.size()); }
    } record{std::vector<uint8_t>(produced)};
    memory.Read(in, record.bytes.data(), in_size);
    memory.Read(extra, record.bytes.data() + in_size, extra_size);
    size_t size = 0;
    const auto error_mark = ERR_set_mark();
    const auto ok = EVP_AEAD_CTX_seal(context->native.get(), record.bytes.data(), &size, record.bytes.size(),
        nonce_bytes.data(), nonce_bytes.size(), record.bytes.data(), in_size + extra_size, aad_bytes.data(), aad_size);
    if (error_mark) ERR_pop_to_mark();
    else ERR_clear_error();
    if (!ok || size != produced) return false;

    // Update the original guest tracker before releasing ciphertext. A later
    // guest fallback must see the same counter and mask as the native path.
    if (context->nonce != NoncePolicy::Stateless) {
        const auto length = context->nonce == NoncePolicy::Tls13 ? kFirstNonceOffset + 1 - kNextNonceOffset
                                                                : sizeof(uint64_t);
        memory.Write(address + kNextNonceOffset, state.bytes.data() + kNextNonceOffset, length);
    }
    if constexpr (Scatter) {
        memory.Write(out, record.bytes.data(), in_size);
        memory.Write(tag, record.bytes.data() + in_size, size - in_size);
        size -= in_size;
    } else {
        memory.Write(out, record.bytes.data(), size);
    }
    memory.Write<uint64_t>(out_size, size);
    ctx.ret0 = 1;
    return true;
}

template<bool Scatter>
int32_t Seal(wa_host_call_ctx_t* ctx, void* original) {
    try {
        if (SealRecord<Scatter>(*ctx)) return WA_OK;
    } catch (const std::bad_alloc&) {
    }
    return TailCallGuestCrypto(*ctx, original);
}

bool HasAeadContextLayout(softmmu::CpuAccess& memory, const LoadedImage& provider) {
    const auto zero = provider.exports.find(kZero);
    const auto open = provider.exports.find(kOpen);
    if (zero == provider.exports.end() || open == provider.exports.end()) return false;
    uint32_t zero_size = 0, read_tag_length = 0;
    return memory.Read(zero->second, {reinterpret_cast<uint8_t*>(&zero_size), sizeof(zero_size)},
                       WA_PROT_EXEC).status == WA_OK &&
           memory.Read(open->second + 0x90, {reinterpret_cast<uint8_t*>(&read_tag_length), sizeof(read_tag_length)},
                       WA_PROT_EXEC).status == WA_OK &&
           zero_size == 0x52804b02 && read_tag_length == 0x39494008;
}

} // namespace

wa_host_symbol_fn FindAeadBinding(softmmu::CpuAccess& memory, const LoadedImage& provider,
                                 std::string_view caller, std::string_view name) {
    if ((caller != "libttboringssl.so" && caller != "libsscronet.so" && caller != "libomni_stream.so") ||
        (name != kInit && name != kInitLegacy && name != kOpen && name != kSeal && name != kSealScatter &&
         name != kCleanup && name != kZero) || !HasAeadContextLayout(memory, provider)) return nullptr;
    if (name == kInit) return Lifecycle<Init<>>;
    if (name == kInitLegacy) return Lifecycle<Init<true>>;
    if (name == kOpen) return Open;
    if (name == kSeal) return Seal<false>;
    if (name == kSealScatter) return Seal<true>;
    return Lifecycle<Cleanup>;
}

void DestroyGuestCrypto(const BionicState& state) noexcept {
    std::lock_guard lock(contexts_mutex);
    contexts.erase(&state);
}

} // namespace wa::dbt

#endif
