#include "bionic_crypto.h"

#ifdef WA_GUEST_BORINGSSL

#include "bionic_internal.h"
#include "softmmu_internal.h"
#ifdef __EMSCRIPTEN__
#include "native_workers.h"
#endif

#include <algorithm>
#include <new>
#include <shared_mutex>
#include <utility>

#include <openssl/chacha.h>
#include <openssl/crypto.h>
#include <openssl/curve25519.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/hkdf.h>
#include <openssl/hmac.h>
#include <openssl/md5.h>
#include <openssl/nid.h>
#include <openssl/sha.h>

namespace wa::dbt {
namespace {

constexpr std::string_view kPbkdf2 = "PKCS5_PBKDF2_HMAC";

struct SecretBytes {
    explicit SecretBytes(size_t size) : bytes(size) {}
    SecretBytes(const GuestMemory& mem, uint64_t address, size_t size) : SecretBytes(size) {
        mem.Read(address, bytes.data(), bytes.size());
    }
    ~SecretBytes() {
        if (!bytes.empty()) OPENSSL_cleanse(bytes.data(), bytes.size());
    }
    std::vector<uint8_t> bytes;
};

template<size_t Size>
struct SecretArray {
    std::array<uint8_t, Size> bytes{};
    ~SecretArray() { OPENSSL_cleanse(bytes.data(), bytes.size()); }
};

struct ScopedErrors {
    const int mark = ERR_set_mark();
    ~ScopedErrors() {
        if (mark) ERR_pop_to_mark();
        else ERR_clear_error();
    }
};

bool Overlaps(uint64_t first, uint64_t first_size, uint64_t second, uint64_t second_size) {
    if (!first_size || !second_size) return false;
    return first <= second ? second - first < first_size : first - second < second_size;
}

template<size_t N>
bool HasInstructions(softmmu::CpuAccess& memory, uint64_t address, const std::array<uint32_t, N>& expected) {
    std::array<uint32_t, N> code{};
    return memory.Read(address, {reinterpret_cast<uint8_t*>(code.data()), sizeof(code)}, WA_PROT_EXEC).status == WA_OK &&
           code == expected;
}

bool HasDigestTypeAccessor(softmmu::CpuAccess& memory, const LoadedImage& provider) {
    const auto type = provider.exports.find("EVP_MD_type");
    if (type == provider.exports.end()) return false;
    uint64_t entry = type->second;
    uint32_t first = 0;
    if (memory.Read(entry, {reinterpret_cast<uint8_t*>(&first), sizeof(first)}, WA_PROT_EXEC).status != WA_OK)
        return false;
    // The audited ARM64 accessor either loads the NID directly or tail branches to the load.
    if ((first & 0xfc000000) == 0x14000000) {
        const int32_t displacement = static_cast<int32_t>(first << 6) >> 4;
        entry += displacement;
    }
    return HasInstructions(memory, entry, std::array{0xb9400000u, 0xd65f03c0u});
}

const EVP_MD* NativeDigest(uint64_t nid) {
    switch (nid) {
        case NID_sha1: return EVP_sha1();
        case NID_sha224: return EVP_sha224();
        case NID_sha256: return EVP_sha256();
        case NID_sha384: return EVP_sha384();
        case NID_sha512: return EVP_sha512();
        default: return nullptr;
    }
}

const EVP_MD* Digest(const GuestMemory& memory, uint64_t descriptor) {
    return descriptor ? NativeDigest(memory.Read<uint32_t>(descriptor)) : nullptr;
}

const EVP_MD* GuestDigest(wa_dbt& dbt, uint64_t entry, uint64_t digest) {
    uint64_t get_type = 0;
    {
        std::shared_lock lock(dbt.images_rwlock);
        for (const auto& image : dbt.images) {
            if (image.soname != kGuestCryptoLibrary) continue;
            const auto pbkdf2 = image.exports.find(kPbkdf2);
            const auto type = image.exports.find("EVP_MD_type");
            if (pbkdf2 != image.exports.end() && pbkdf2->second == entry && type != image.exports.end()) {
                get_type = type->second;
                break;
            }
        }
    }
    if (!get_type || !digest) return nullptr;
    uint64_t type = 0;
    return wa_dbt_call(&dbt, get_type, &digest, 1, &type) == WA_OK ? NativeDigest(type) : nullptr;
}

bool DerivePasswordKey(wa_host_call_ctx_t& ctx, const EVP_MD* md, uint64_t password, uint64_t password_size,
                       uint64_t salt, uint64_t salt_size, uint64_t iterations, uint64_t key, uint64_t key_size) {
    if (!md || std::max({password_size, salt_size, key_size}) > kMaxCryptoBuffer) return false;
    const GuestMemory memory(ctx);
    const SecretBytes secret(memory, password, password_size);
    const SecretBytes salt_bytes(memory, salt, salt_size);
    SecretBytes output(key_size);
    const ScopedErrors errors;
    const auto ok = PKCS5_PBKDF2_HMAC(reinterpret_cast<const char*>(secret.bytes.data()), secret.bytes.size(),
        salt_bytes.bytes.data(), salt_bytes.bytes.size(), static_cast<uint32_t>(iterations), md,
        output.bytes.size(), output.bytes.data());
    if (!ok) return false;
    memory.Write(key, output.bytes.data(), output.bytes.size());
    ctx.ret0 = 1;
    return true;
}

bool Pbkdf2Sha1(wa_host_call_ctx_t& ctx) {
    return DerivePasswordKey(ctx, EVP_sha1(), ctx.args[0], ctx.args[1], ctx.args[2], ctx.args[3],
                             ctx.args[4], ctx.args[6], ctx.args[5]);
}

int32_t Pbkdf2(wa_host_call_ctx_t* ctx, void* original) {
    const auto& [password, password_size, salt, salt_size, iterations, digest, key_size, key] = ctx->args;
    try {
        const auto* md = GuestDigest(*ctx->dbt, reinterpret_cast<uintptr_t>(original), digest);
        if (DerivePasswordKey(*ctx, md, password, password_size, salt, salt_size, iterations, key, key_size))
            return WA_OK;
    } catch (const std::bad_alloc&) {
    }
    return TailCallGuestCrypto(*ctx, original);
}

template<auto Function, size_t DigestSize>
bool Hash(wa_host_call_ctx_t& ctx) {
    const auto input = ctx.args[0], size = ctx.args[1], out = ctx.args[2];
    if (!out || size > kMaxCryptoBuffer) return false;
    const GuestMemory memory(ctx);
    const SecretBytes bytes(memory, input, size);
    SecretArray<DigestSize> digest;
    Function(bytes.bytes.data(), bytes.bytes.size(), digest.bytes.data());
    memory.Write(out, digest.bytes.data(), digest.bytes.size());
    ctx.ret0 = out;
    return true;
}

bool Sha256Update(wa_host_call_ctx_t& ctx) {
    // The guest's audited SHA256_Update uses these offsets for the inline state.
    static_assert(sizeof(SHA256_CTX) == 112 && offsetof(SHA256_CTX, h) == 0 &&
                  offsetof(SHA256_CTX, Nl) == 32 && offsetof(SHA256_CTX, Nh) == 36 &&
                  offsetof(SHA256_CTX, data) == 40 && offsetof(SHA256_CTX, num) == 104 &&
                  offsetof(SHA256_CTX, md_len) == 108);
    const auto state = ctx.args[0], input = ctx.args[1], size = ctx.args[2];
    if (size > kMaxCryptoBuffer || Overlaps(state, sizeof(SHA256_CTX), input, size)) return false;
    if (!size) {
        ctx.ret0 = 1;
        return true;
    }
    const GuestMemory memory(ctx);
    auto hash = memory.Read<SHA256_CTX>(state);
    if (hash.num >= SHA256_CBLOCK) return false;
    const SecretBytes bytes(memory, input, size);
    SHA256_Update(&hash, bytes.bytes.data(), bytes.bytes.size());
    memory.Write(state, hash);
    ctx.ret0 = 1;
    return true;
}

struct GuestSha512State {
    std::array<uint64_t, 8> h;
    uint64_t low_bits, high_bits;
    std::array<uint8_t, SHA512_CBLOCK> buffer;
    uint32_t used, digest_size;
};

static_assert(sizeof(GuestSha512State) == 216 && offsetof(GuestSha512State, low_bits) == 0x40 &&
              offsetof(GuestSha512State, buffer) == 0x50 && offsetof(GuestSha512State, used) == 0xd0);

bool Sha512Update(wa_host_call_ctx_t& ctx) {
    const auto state = ctx.args[0], input = ctx.args[1], size = ctx.args[2];
    if (size > kMaxCryptoBuffer || Overlaps(state, sizeof(GuestSha512State), input, size)) return false;
    if (size) {
        const GuestMemory memory(ctx);
        auto guest = memory.Read<GuestSha512State>(state);
        if (guest.used >= SHA512_CBLOCK) return false;
        // The guest counts bits in two 64-bit words. BoringSSL's native
        // context counts bytes and has a different field order and width.
        SHA512_CTX native{};
        std::ranges::copy(guest.h, native.h);
        std::ranges::copy(guest.buffer, native.p);
        native.num = guest.used;
        const SecretBytes bytes(memory, input, size);
        SHA512_Update(&native, bytes.bytes.data(), bytes.bytes.size());
        std::ranges::copy(native.h, guest.h.begin());
        std::ranges::copy(native.p, guest.buffer.begin());
        guest.used = native.num;
        const auto bits = size * 8;
        guest.low_bits += bits;
        guest.high_bits += guest.low_bits < bits;
        OPENSSL_cleanse(&native, sizeof(native));
        memory.Write(state, guest);
    }
    ctx.ret0 = 1;
    return true;
}

bool X25519Shared(wa_host_call_ctx_t& ctx) {
    const GuestMemory memory(ctx);
    SecretArray<32> out, private_key;
    memory.Read(ctx.args[1], private_key.bytes.data(), private_key.bytes.size());
    const auto public_key = memory.Read<std::array<uint8_t, 32>>(ctx.args[2]);
    ctx.ret0 = X25519(out.bytes.data(), private_key.bytes.data(), public_key.data());
    memory.Write(ctx.args[0], out.bytes.data(), out.bytes.size());
    return true;
}

bool X25519Public(wa_host_call_ctx_t& ctx) {
    const GuestMemory memory(ctx);
    SecretArray<32> private_key;
    std::array<uint8_t, 32> public_key;
    memory.Read(ctx.args[1], private_key.bytes.data(), private_key.bytes.size());
    X25519_public_from_private(public_key.data(), private_key.bytes.data());
    memory.Write(ctx.args[0], public_key);
    return true;
}

bool ChaCha20(wa_host_call_ctx_t& ctx) {
    const auto& [out, in, size, key, nonce, counter, unused6, unused7] = ctx.args;
    if (size > kMaxCryptoBuffer || (out != in && Overlaps(out, size, in, size))) return false;
    if (!size) return true;
    const GuestMemory memory(ctx);
    SecretArray<32> key_bytes;
    memory.Read(key, key_bytes.bytes.data(), key_bytes.bytes.size());
    const auto nonce_bytes = memory.Read<std::array<uint8_t, 12>>(nonce);
    SecretBytes buffer(memory, in, size);
    CRYPTO_chacha_20(buffer.bytes.data(), buffer.bytes.data(), buffer.bytes.size(), key_bytes.bytes.data(),
                     nonce_bytes.data(), static_cast<uint32_t>(counter));
    memory.Write(out, buffer.bytes.data(), buffer.bytes.size());
    return true;
}

bool Mac(wa_host_call_ctx_t& ctx) {
    const auto& [digest, key, key_size, input, input_size, out, out_size, unused] = ctx.args;
    const GuestMemory memory(ctx);
    const auto* md = Digest(memory, digest);
    if (!md || !out || std::max(key_size, input_size) > kMaxCryptoBuffer) return false;
    const SecretBytes key_bytes(memory, key, key_size);
    const SecretBytes input_bytes(memory, input, input_size);
    SecretArray<EVP_MAX_MD_SIZE> mac;
    unsigned size = 0;
    const ScopedErrors errors;
    if (!HMAC(md, key_bytes.bytes.data(), key_bytes.bytes.size(), input_bytes.bytes.data(),
              input_bytes.bytes.size(), mac.bytes.data(), &size)) return false;
    memory.Write(out, mac.bytes.data(), size);
    if (out_size) memory.Write<uint32_t>(out_size, size);
    ctx.ret0 = out;
    return true;
}

bool HkdfExtract(wa_host_call_ctx_t& ctx) {
    const auto& [out, out_size, digest, secret, secret_size, salt, salt_size, unused] = ctx.args;
    const GuestMemory memory(ctx);
    const auto* md = Digest(memory, digest);
    if (!md || !out || !out_size || std::max(secret_size, salt_size) > kMaxCryptoBuffer) return false;
    const SecretBytes secret_bytes(memory, secret, secret_size);
    const SecretBytes salt_bytes(memory, salt, salt_size);
    SecretArray<EVP_MAX_MD_SIZE> prk;
    size_t size = 0;
    const ScopedErrors errors;
    if (!HKDF_extract(prk.bytes.data(), &size, md, secret_bytes.bytes.data(), secret_bytes.bytes.size(),
                      salt_bytes.bytes.data(), salt_bytes.bytes.size())) return false;
    memory.Write(out, prk.bytes.data(), size);
    memory.Write<uint64_t>(out_size, size);
    ctx.ret0 = 1;
    return true;
}

bool HkdfExpand(wa_host_call_ctx_t& ctx) {
    const auto& [out, out_size, digest, prk, prk_size, info, info_size, unused] = ctx.args;
    const GuestMemory memory(ctx);
    const auto* md = Digest(memory, digest);
    if (!md || out_size > 255 * EVP_MD_size(md) || std::max(prk_size, info_size) > kMaxCryptoBuffer) return false;
    const SecretBytes prk_bytes(memory, prk, prk_size);
    const SecretBytes info_bytes(memory, info, info_size);
    SecretBytes result(out_size);
    const ScopedErrors errors;
    if (!HKDF_expand(result.bytes.data(), result.bytes.size(), md, prk_bytes.bytes.data(), prk_bytes.bytes.size(),
                     info_bytes.bytes.data(), info_bytes.bytes.size())) return false;
    memory.Write(out, result.bytes.data(), result.bytes.size());
    ctx.ret0 = 1;
    return true;
}

template<bool (*Function)(wa_host_call_ctx_t&)>
int32_t Accelerate(wa_host_call_ctx_t* ctx, void* original) {
    try {
        if (Function(*ctx)) return WA_OK;
    } catch (const std::bad_alloc&) {
        // The original guest library can still use its own allocator.
    }
    return TailCallGuestCrypto(*ctx, original);
}

enum class CryptoAbi { Bytes, Digest, Sha256, Sha512 };

struct CryptoBinding {
    std::string_view name;
    wa_host_symbol_fn function;
    CryptoAbi abi = CryptoAbi::Bytes;
};

constexpr CryptoBinding kCryptoBindings[] = {
    {"X25519", Accelerate<X25519Shared>},
    {"X25519_public_from_private", Accelerate<X25519Public>},
    {"SHA1", Accelerate<Hash<SHA1, SHA_DIGEST_LENGTH>>},
    {"SHA256", Accelerate<Hash<SHA256, SHA256_DIGEST_LENGTH>>},
    {"SHA256_Update", Accelerate<Sha256Update>, CryptoAbi::Sha256},
    {"SHA384", Accelerate<Hash<SHA384, SHA384_DIGEST_LENGTH>>},
    {"SHA512", Accelerate<Hash<SHA512, SHA512_DIGEST_LENGTH>>},
    {"SHA512_Update", Accelerate<Sha512Update>, CryptoAbi::Sha512},
    {"MD5", Accelerate<Hash<MD5, MD5_DIGEST_LENGTH>>},
    {"CRYPTO_chacha_20", Accelerate<ChaCha20>},
    {"HMAC", Accelerate<Mac>, CryptoAbi::Digest},
    {"HKDF_extract", Accelerate<HkdfExtract>, CryptoAbi::Digest},
    {"HKDF_expand", Accelerate<HkdfExpand>, CryptoAbi::Digest},
    {"PKCS5_PBKDF2_HMAC_SHA1", Accelerate<Pbkdf2Sha1>},
};

const LoadedImage* CryptoProvider(const ImportScope& imports, std::string_view name, uint64_t entry) {
    const auto library = std::ranges::find(imports, kGuestCryptoLibrary, &ImportLibrary::soname);
    if (library == imports.end()) return nullptr;
    for (const auto* image : library->images) {
        const auto found = image->exports.find(name);
        if (found != image->exports.end() && found->second == entry) return image;
    }
    return nullptr;
}

uint64_t CryptoStub(wa_dbt& dbt, std::string_view name, uint64_t entry, wa_host_symbol_fn function,
                    HostAffinity affinity) {
    const auto stub_name = "crypto:" + std::string(name) + '@' + std::to_string(entry);
    auto* original = reinterpret_cast<void*>(static_cast<uintptr_t>(entry));
    uint64_t stub = 0;
    if (RegisterHost(dbt, {}, stub_name, function, original, false, &stub, false, affinity) != WA_OK) return entry;
    return stub;
}

} // namespace

int32_t TailCallGuestCrypto(wa_host_call_ctx_t& ctx, void* original) {
    ctx.ret0 = reinterpret_cast<uintptr_t>(original);
    return kHostTailCall;
}

uint64_t AcceleratePbkdf2Import(wa_dbt& dbt, const ImportScope& imports, std::string_view name, uint64_t entry) {
    const auto* provider = CryptoProvider(imports, name, entry);
    if (!provider || !provider->exports.contains("EVP_MD_type")) return entry;
    return CryptoStub(dbt, name, entry, Pbkdf2, HostAffinity::Default);
}

uint64_t AccelerateCryptoRelocation(wa_dbt& dbt, softmmu::CpuAccess& memory, const ImportScope& imports,
                                    const LoadedImage& caller, std::string_view name, uint64_t entry, bool defined) {
    if (dbt.arch != WA_ARCH_ARM64 || !entry || entry >= WA_HOST_STUB_BASE || !std::in_range<uintptr_t>(entry))
        return entry;
    if (!defined && name == kPbkdf2) return AcceleratePbkdf2Import(dbt, imports, name, entry);

    const auto binding = std::ranges::find(kCryptoBindings, name, &CryptoBinding::name);
    if (binding == std::end(kCryptoBindings) && !name.starts_with("EVP_AEAD_CTX_")) return entry;
    const auto* provider = defined ? (caller.soname == kGuestCryptoLibrary ? &caller : nullptr)
                                   : CryptoProvider(imports, name, entry);
    if (!provider) return entry;
    if (binding == std::end(kCryptoBindings)) {
        const auto aead = FindAeadBinding(memory, *provider, caller.soname, name);
        return aead ? CryptoStub(dbt, name, entry, aead, HostAffinity::WorkerSafe) : entry;
    }
    if (binding->abi == CryptoAbi::Digest && !HasDigestTypeAccessor(memory, *provider)) return entry;
    if (binding->abi == CryptoAbi::Sha256 &&
        !HasInstructions(memory, entry + 20, std::array{0x9100a002u, 0x9101a003u, 0x91009004u, 0x91008005u}))
        return entry;
    if (binding->abi == CryptoAbi::Sha512 &&
        (!HasInstructions(memory, entry + 0x18, std::array{0xa9442809u, 0xb940d008u}) ||
         !HasInstructions(memory, entry + 0x34, std::array{0x91014016u, 0x8b42f54au, 0xa9042809u}) ||
         !HasInstructions(memory, entry + 0xbc, std::array{0xb900d293u}))) return entry;
    return CryptoStub(dbt, name, entry, binding->function, HostAffinity::WorkerSafe);
}

} // namespace wa::dbt

#else

uint64_t wa::dbt::AccelerateCryptoRelocation(wa_dbt&, softmmu::CpuAccess&, const ImportScope&, const LoadedImage&,
                                            std::string_view, uint64_t entry, bool) {
    return entry;
}
void wa::dbt::DestroyGuestCrypto(const BionicState&) noexcept {}

#endif
