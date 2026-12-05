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
constexpr std::string_view kOpen = "EVP_AEAD_CTX_open";
constexpr std::string_view kCleanup = "EVP_AEAD_CTX_cleanup";
constexpr std::string_view kZero = "EVP_AEAD_CTX_zero";

// libttcrypto's EVP_AEAD_CTX_new and EVP_AEAD_CTX_zero use this size. Read
// these bytes only as an identity check. The host AEAD has its own layout.
constexpr size_t kGuestContextSize = 600;
constexpr size_t kTagLengthOffset = 0x250;

template<size_t Size>
struct CleansedArray {
    std::array<uint8_t, Size> bytes{};
    ~CleansedArray() { OPENSSL_cleanse(bytes.data(), bytes.size()); }
};

struct AeadContext {
    CleansedArray<kGuestContextSize> guest_state;
    bssl::UniquePtr<EVP_AEAD_CTX> native;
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
};

// These TLS variants use the same stateless open operation as plain GCM.
// Sealing goes through the guest implementation, including its nonce tracking.
constexpr Algorithm kAlgorithms[] = {
    {"EVP_aead_aes_128_gcm_tls13", EVP_aead_aes_128_gcm, 16},
    {"EVP_aead_aes_128_gcm_tls12", EVP_aead_aes_128_gcm, 16},
    {"EVP_aead_aes_128_gcm", EVP_aead_aes_128_gcm, 16},
    {"EVP_aead_aes_256_gcm_tls13", EVP_aead_aes_256_gcm, 32},
    {"EVP_aead_aes_256_gcm_tls12", EVP_aead_aes_256_gcm, 32},
    {"EVP_aead_aes_256_gcm", EVP_aead_aes_256_gcm, 32},
    {"EVP_aead_chacha20_poly1305", EVP_aead_chacha20_poly1305, 32},
};

std::array<uint64_t, std::size(kAlgorithms)> AlgorithmGetters(const wa_dbt& dbt, uint64_t init, uint64_t key_size) {
    std::array<uint64_t, std::size(kAlgorithms)> getters{};
    std::shared_lock lock(dbt.images_rwlock);
    for (const auto& image : dbt.images) {
        if (image.soname != kGuestCryptoLibrary) continue;
        const auto found_init = image.exports.find(kInit);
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

GuestCallback Init(wa_host_call_ctx_t ctx) {
    ForgetContext(ctx);
    const auto original = ctx.ret1;
    const auto result = co_await GuestCallback::Call{original, std::span(ctx.args).first<6>()};
    if (result != 1 || static_cast<uint32_t>(ctx.args[5]) != evp_aead_open) co_return result;
    const auto address = ctx.args[0], key = ctx.args[2], key_size = ctx.args[3], tag_size = ctx.args[4];
    // An aliased key might have been overwritten by the guest constructor.
    if ((key_size != 16 && key_size != 32) || (tag_size != 0 && tag_size != 16) ||
        (key < address ? address - key < key_size : key - address < kGuestContextSize)) co_return result;
    try {
        const auto getters = AlgorithmGetters(*ctx.dbt, original, key_size);
        const EVP_AEAD* algorithm = nullptr;
        for (size_t i = 0; i < getters.size(); ++i) {
            if (getters[i] && (co_await GuestCallback::Call{getters[i]}) == ctx.args[1]) {
                algorithm = kAlgorithms[i].native();
                break;
            }
        }
        if (!algorithm) co_return result;
        const GuestMemory memory(ctx);
        auto context = std::make_shared<AeadContext>();
        memory.Read(address, context->guest_state.bytes.data(), context->guest_state.bytes.size());
        if (context->guest_state.bytes[kTagLengthOffset] != 16) co_return result;
        CleansedArray<32> key_bytes;
        memory.Read(key, key_bytes.bytes.data(), key_size);

        const auto error_mark = ERR_set_mark();
        context->native.reset(EVP_AEAD_CTX_new(algorithm, key_bytes.bytes.data(), key_size, 16));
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
    if (!context) return false;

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
    if (caller != "libttboringssl.so" || (name != kInit && name != kOpen && name != kCleanup && name != kZero) ||
        !HasAeadContextLayout(memory, provider)) return nullptr;
    if (name == kInit) return Lifecycle<Init>;
    if (name == kOpen) return Open;
    return Lifecycle<Cleanup>;
}

void DestroyGuestCrypto(const BionicState& state) noexcept {
    std::lock_guard lock(contexts_mutex);
    contexts.erase(&state);
}

} // namespace wa::dbt

#endif
