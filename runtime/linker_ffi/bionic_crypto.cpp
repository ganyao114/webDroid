#include "bionic_internal.h"

#if defined(__EMSCRIPTEN__) && defined(WA_GUEST_BORINGSSL)

#include <algorithm>
#include <new>
#include <shared_mutex>
#include <utility>
#include <vector>

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/nid.h>

namespace wa::dbt {
namespace {

constexpr std::string_view kBoringSsl = "libttcrypto.so";
constexpr std::string_view kPbkdf2 = "PKCS5_PBKDF2_HMAC";

const EVP_MD* Digest(wa_dbt& dbt, uint64_t entry, uint64_t digest) {
    uint64_t get_type = 0;
    {
        std::shared_lock lock(dbt.images_rwlock);
        for (const auto& image : dbt.images) {
            if (image.soname != kBoringSsl) continue;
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
    if (wa_dbt_call(&dbt, get_type, &digest, 1, &type) != WA_OK) return nullptr;
    switch (static_cast<uint32_t>(type)) {
        case NID_sha1: return EVP_sha1();
        case NID_sha224: return EVP_sha224();
        case NID_sha256: return EVP_sha256();
        case NID_sha384: return EVP_sha384();
        case NID_sha512: return EVP_sha512();
        default: return nullptr;
    }
}

int32_t GuestPbkdf2(wa_host_call_ctx_t& ctx, uint64_t entry) {
    wa_guest_call_frame_t frame{};
    std::ranges::copy(ctx.args, frame.gpr);
    wa_guest_call_result_t result{};
    const auto status = wa_dbt_call_abi(ctx.dbt, entry, &frame, &result);
    if (status == WA_OK) ctx.ret0 = result.gpr[0];
    return status;
}

int32_t Pbkdf2(wa_host_call_ctx_t* ctx, void* original) {
    const auto entry = reinterpret_cast<uintptr_t>(original);
    const auto& [password, password_size, salt, salt_size, iterations, digest, key_size, key] = ctx->args;
    const auto* md = Digest(*ctx->dbt, entry, digest);
    if (!md || !std::in_range<size_t>(password_size) || !std::in_range<size_t>(salt_size) ||
        !std::in_range<size_t>(key_size)) return GuestPbkdf2(*ctx, entry);
    try {
        const GuestMemory memory(*ctx);
        struct Secrets {
            std::vector<char> password;
            std::vector<uint8_t> key;
            ~Secrets() {
                if (!password.empty()) OPENSSL_cleanse(password.data(), password.size());
                if (!key.empty()) OPENSSL_cleanse(key.data(), key.size());
            }
        } secrets{std::vector<char>(password_size), std::vector<uint8_t>(key_size)};
        std::vector<uint8_t> salt_bytes(salt_size);
        if (!secrets.password.empty()) memory.Read(password, secrets.password.data(), secrets.password.size());
        if (!salt_bytes.empty()) memory.Read(salt, salt_bytes.data(), salt_bytes.size());
        const auto ok = PKCS5_PBKDF2_HMAC(secrets.password.data(), secrets.password.size(), salt_bytes.data(),
                                         salt_bytes.size(), static_cast<uint32_t>(iterations), md,
                                         secrets.key.size(), secrets.key.data());
        if (ok) {
            if (!secrets.key.empty()) memory.Write(key, secrets.key.data(), secrets.key.size());
            ctx->ret0 = 1;
            return WA_OK;
        }
    } catch (const std::bad_alloc&) {
        // The guest provider can still use its own allocation strategy.
    }
    return GuestPbkdf2(*ctx, entry);
}

} // namespace

uint64_t AcceleratePbkdf2Import(wa_dbt& dbt, const ImportScope& imports, std::string_view symbol, uint64_t entry) {
    if (dbt.arch != WA_ARCH_ARM64 || symbol != kPbkdf2 || !std::in_range<uintptr_t>(entry)) return entry;
    const auto provider = std::ranges::find(imports, kBoringSsl, &ImportLibrary::soname);
    if (provider == imports.end()) return entry;
    const bool compatible = std::ranges::any_of(provider->images, [&](const auto* image) {
        const auto pbkdf2 = image->exports.find(symbol);
        return pbkdf2 != image->exports.end() && pbkdf2->second == entry && image->exports.contains("EVP_MD_type");
    });
    if (!compatible) return entry;

    // The stub is scoped to this resolved implementation. Keep the provider
    // in the guest so opaque EVP objects and its other imports retain their ABI.
    const auto name = "PBKDF2@" + std::to_string(entry);
    auto* original = reinterpret_cast<void*>(static_cast<uintptr_t>(entry));
    uint64_t stub = 0;
    if (RegisterHost(dbt, {}, name, Pbkdf2, original, false, &stub, false) != WA_OK) return entry;
    return stub;
}

} // namespace wa::dbt
#endif
