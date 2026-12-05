#include "art_interp.h"
#include "jni_bridge.h"
#include "runtime_internal.h"
#include "../../runtime/linker_ffi/bionic_crypto.h"
#include "../../runtime/linker_ffi/bionic_internal.h"
#include "../../runtime/linker_ffi/elf_image.h"
#include "../../runtime/softmmu_opfs/softmmu_internal.h"

#include <arpa/inet.h>
#include <array>
#include <charconv>
#include <fstream>
#include <iostream>
#include <iterator>
#include <poll.h>
#include <stdexcept>
#include <string_view>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <openssl/aead.h>
#include <openssl/nid.h>
#include <openssl/sha.h>
#include <openssl/ssl.h>

namespace {

using wa::interp::Object;
using wa::interp::ScopedHandleScope;
using wa::interp::Value;
using wa::interp::Vm;

constexpr auto kKeyStore = "Ljava/security/KeyStore;";
constexpr auto kFactory = "Ljavax/net/ssl/TrustManagerFactory;";
constexpr auto kExtensions = "Landroid/net/http/X509TrustManagerExtensions;";

void Require(bool condition, std::string_view message) {
    if (!condition) throw std::runtime_error(std::string(message));
}

std::vector<uint8_t> Hex(std::string_view hex) {
    Require(hex.size() % 2 == 0, "Decode complete bytes in the crypto vector");
    std::vector<uint8_t> bytes;
    for (size_t i = 0; i < hex.size(); i += 2) {
        unsigned byte = 0;
        const auto [end, error] = std::from_chars(hex.data() + i, hex.data() + i + 2, byte, 16);
        Require(error == std::errc{} && end == hex.data() + i + 2, "Decode crypto test vector");
        bytes.push_back(static_cast<uint8_t>(byte));
    }
    return bytes;
}

// The provider uses small ARM64 functions so the test can exercise relocation
// selection, the guest calling convention, and fallback without a commercial APK.
class CryptoGuest {
  public:
    static constexpr uint64_t kCode = 0x10000000;
    static constexpr uint64_t kData = 0x20000000;
    static constexpr uint64_t kOut = kData + 0x3000;
    static constexpr uint64_t kSize = kData + 0x4000;
    static constexpr uint64_t kState = kData + 0x5000;
    static constexpr uint64_t kDigest = kData + 0x6000;
    static constexpr uint64_t kTls13 = kData + 0x7000, kTls12 = kData + 0x7100;
    static constexpr uint64_t kFallback = 127;
    static constexpr std::array<uint32_t, 2> kReturnFallback{0xd2800fe0, 0xd65f03c0};

    CryptoGuest() {
        Require(mmu && dbt, "Create the crypto test guest");
        Require(wa_softmmu_map_anon(mmu.get(), kCode, 0x4000, WA_PROT_READ | WA_PROT_WRITE | WA_PROT_EXEC) == WA_OK &&
                wa_softmmu_map_anon(mmu.get(), kData, 0x8000, WA_PROT_READ | WA_PROT_WRITE) == WA_OK,
                "Map guest crypto buffers");
        for (const auto name : {"X25519", "X25519_public_from_private", "SHA1", "SHA256", "SHA384", "SHA512",
                                "MD5", "CRYPTO_chacha_20",
                                "HMAC", "HKDF_extract", "HKDF_expand", "PKCS5_PBKDF2_HMAC", "PKCS5_PBKDF2_HMAC_SHA1"})
            Define(name, kReturnFallback);

        constexpr uint32_t ret = 0xd65f03c0;
        Define("EVP_MD_type", std::array{0xb9400000u, ret}); // ldr w0, [x0]
        Define("SHA256_Update", std::array{0xd2800fe0u, ret, 0u, 0u, 0u,
                                            0x9100a002u, 0x9101a003u, 0x91009004u, 0x91008005u});
        std::array<uint32_t, 48> update{};
        update[0] = 0xd2800fe0u;
        update[1] = ret;
        update[0x18 / 4] = 0xa9442809;
        update[0x1c / 4] = 0xb940d008;
        update[0x34 / 4] = 0x91014016;
        update[0x38 / 4] = 0x8b42f54a;
        update[0x3c / 4] = 0xa9042809;
        update[0xbc / 4] = 0xb900d293;
        Define("SHA512_Update", update);
        // The test provider reports successful init with a 16-byte tag, and
        // uses the final stack argument as its open fallback return value.
        Define("EVP_AEAD_CTX_init_with_direction", std::array{0x52800208u, 0x39094008u, 0xd2800020u, ret});
        Define("EVP_AEAD_CTX_cleanup", std::array{0xf900001fu, ret}); // str xzr, [x0]
        Define("EVP_AEAD_CTX_zero", std::array{0x52804b02u, 0xf900001fu, ret});
        std::array<uint32_t, 37> open{};
        open[0] = 0xf900005f; // str xzr, [x2]
        open[1] = 0xf94007e0; // ldr x0, [sp, #8]
        open[2] = ret;
        open[0x90 / 4] = 0x39494008;
        Define("EVP_AEAD_CTX_open", open);
        Define("EVP_AEAD_CTX_seal", std::array{0xf900005fu, 0xf94007e0u, ret});
        Define("EVP_AEAD_CTX_seal_scatter", std::array{0xf900007fu, 0xf94013e0u, ret});
        std::array<uint32_t, 39> tls13{};
        tls13[0x1c / 4] = 0xf10030df;
        tls13[0x28 / 4] = 0x39492328;
        tls13[0x34 / 4] = 0xf9012320;
        tls13[0x38 / 4] = 0x3909233f;
        tls13[0x5c / 4] = 0xf9411f29;
        tls13[0x98 / 4] = 0xf9011f28;
        WriteWord(kTls13 + 0x28, Define("test_tls13_seal", tls13));
        Define("EVP_aead_aes_128_gcm_tls13", std::array{0xd28e0000u, 0xf2a40000u, ret});
        std::array<uint32_t, 31> tls12{};
        tls12[0x1c / 4] = 0xf10030df;
        tls12[0x30 / 4] = 0xf9411f28;
        tls12[0x78 / 4] = 0xf9011f2d;
        WriteWord(kTls12 + 0x28, Define("test_tls12_seal", tls12));
        Define("EVP_aead_aes_256_gcm_tls12", std::array{0xd28e2000u, 0xf2a40000u, ret});
        Define("EVP_aead_chacha20_poly1305", std::array{0xd2800080u, ret});

        dbt->images.push_back(std::move(provider));
        caller.soname = "libttboringssl.so";
        WriteWord<uint32_t>(kDigest, NID_sha256);
    }

    void Write(uint64_t address, std::span<const uint8_t> bytes) {
        Require(wa_softmmu_write(mmu.get(), address, bytes.data(), bytes.size()) == WA_OK, "Write guest crypto bytes");
    }
    void Write(uint64_t address, std::string_view bytes) {
        Write(address, {reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size()});
    }
    template<class T>
    void WriteWord(uint64_t address, const T& value) {
        Write(address, {reinterpret_cast<const uint8_t*>(&value), sizeof(value)});
    }
    void Expect(uint64_t address, std::span<const uint8_t> bytes, std::string_view name) {
        std::vector<uint8_t> actual(bytes.size());
        Require(wa_softmmu_read(mmu.get(), address, actual.data(), actual.size()) == WA_OK &&
                std::ranges::equal(actual, bytes), name);
    }
    template<class T>
    T ReadWord(uint64_t address) {
        T value{};
        Require(wa_softmmu_read(mmu.get(), address, &value, sizeof(value)) == WA_OK, "Read guest crypto data");
        return value;
    }
    uint64_t Resolve(std::string_view name, bool defined = false, std::string_view consumer = "libttboringssl.so") {
        auto& image = dbt->images.front();
        caller.soname = consumer;
        const wa::dbt::ImportScope scope{{image.soname, {&image}}};
        wa::softmmu::CpuAccess memory(mmu.get());
        return wa::dbt::AccelerateCryptoRelocation(*dbt, memory, scope, defined ? image : caller, name,
                                                  image.exports.at(std::string(name)), defined);
    }
    uint64_t Call(uint64_t address, std::initializer_list<uint64_t> args, std::span<const uint64_t> stack = {}) {
        wa_guest_call_frame_t frame{};
        std::ranges::copy(args, frame.gpr);
        frame.stack = stack.data();
        frame.stack_size = stack.size_bytes();
        wa_guest_call_result_t result{};
        Require(wa_dbt_call_abi(dbt.get(), address, &frame, &result) == WA_OK, "Call guest crypto binding");
        return result.gpr[0];
    }
    uint64_t Call(std::string_view name, std::initializer_list<uint64_t> args, std::span<const uint64_t> stack = {}) {
        const auto binding = Resolve(name);
        Require(binding >= WA_HOST_STUB_BASE, name);
        return Call(binding, args, stack);
    }
    uint64_t Virtual(std::string_view name) const {
        return wa::dbt::FindVirtualSymbol(*dbt, "libz.so", name);
    }

  private:
    template<size_t Size>
    uint64_t Define(std::string_view name, const std::array<uint32_t, Size>& code) {
        const auto address = kCode + 0x100 * provider.exports.size();
        WriteWord(address, code);
        provider.exports.emplace(name, address);
        return address;
    }

    std::unique_ptr<wa_softmmu_t, decltype(&wa_softmmu_destroy)> mmu{
        wa_softmmu_create(nullptr, nullptr), wa_softmmu_destroy};
    std::unique_ptr<wa_dbt_t, decltype(&wa_dbt_destroy)> dbt{wa_dbt_create(WA_ARCH_ARM64, mmu.get()), wa_dbt_destroy};
    wa::dbt::LoadedImage provider{.soname = "libttcrypto.so"};
    wa::dbt::LoadedImage caller;
};

void VerifyGuestHashes(CryptoGuest& guest) {
    constexpr auto input = CryptoGuest::kData + 4095; // Cross a guest page.
    constexpr auto out = CryptoGuest::kOut;
    guest.Write(input, "abc");
    for (const auto& [name, expected] : {
            std::pair{"SHA1", "a9993e364706816aba3e25717850c26c9cd0d89d"},
            std::pair{"SHA256", "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"},
            std::pair{"SHA384", "cb00753f45a35e8bb5a03d699ac65007272c32ab0eded1631a8b605a43ff5bed"
                                "8086072ba1e7cc2358baeca134c825a7"},
            std::pair{"SHA512", "ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a"
                                "2192992a274fc1a836ba3c23a3feebbd454d4423643ce80e2a9ac94fa54ca49f"},
            std::pair{"MD5", "900150983cd24fb0d6963f7d28e17f72"}}) {
        Require(guest.Call(name, {input, 3, out}) == out, name);
        guest.Expect(out, Hex(expected), name);
    }
    Require(guest.Call("SHA256", {0, 0, out}) == out, "Hash empty guest input");
    guest.Expect(out, Hex("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"), "Empty SHA-256");

    constexpr auto state = CryptoGuest::kState;
    SHA256_CTX initial;
    SHA256_Init(&initial);
    guest.WriteWord(state, initial);
    std::vector<uint8_t> message(1000, 'a');
    guest.Write(input, message);
    const auto update = guest.Resolve("SHA256_Update", true);
    Require(update >= WA_HOST_STUB_BASE, "Interpose a defined provider PLT entry");
    Require(guest.Call(update, {state, input, 53}) == 1 &&
            guest.Call(update, {state, input + 53, 947}) == 1 &&
            guest.Call(update, {state, 0, 0}) == 1, "Update SHA-256 in the guest layout");
    auto final = guest.ReadWord<SHA256_CTX>(state);
    std::array<uint8_t, SHA256_DIGEST_LENGTH> digest;
    SHA256_Final(digest.data(), &final);
    Require(std::ranges::equal(digest, Hex("41edece42d63e8d9bf515a9ba6932e1c20cbc9f5a5d134645adb5db1b9737ea3")),
            "Finish SHA-256 after native streaming updates");
    initial.num = SHA256_CBLOCK;
    guest.WriteWord(state, initial);
    Require(guest.Call(update, {state, input, 1}) == CryptoGuest::kFallback, "Reject an invalid SHA-256 offset");

    struct GuestSha512 {
        std::array<uint64_t, 8> h;
        uint64_t low_bits, high_bits;
        std::array<uint8_t, 128> buffer;
        uint32_t used, digest_size;
    };
    for (const auto md_length : {SHA384_DIGEST_LENGTH, SHA512_DIGEST_LENGTH}) {
        const bool sha384 = md_length == SHA384_DIGEST_LENGTH;
        SHA512_CTX reference{};
        (sha384 ? SHA384_Init : SHA512_Init)(&reference);
        GuestSha512 guest_state{.digest_size = static_cast<uint32_t>(md_length)};
        std::ranges::copy(reference.h, guest_state.h.begin());
        guest.WriteWord(state, guest_state);
        Require(guest.Call("SHA512_Update", {state, input, 127}) == 1 &&
                guest.Call("SHA512_Update", {state, input + 127, 873}) == 1 &&
                guest.Call("SHA512_Update", {state, 0, 0}) == 1, "Stream SHA-384 and SHA-512 in guest layout");
        SHA512_Update(&reference, message.data(), 127);
        SHA512_Update(&reference, message.data() + 127, message.size() - 127);
        guest_state = guest.ReadWord<GuestSha512>(state);
        Require(guest_state.low_bits == 8000 && guest_state.high_bits == 0 && guest_state.used == reference.num &&
                guest_state.digest_size == md_length && std::ranges::equal(guest_state.h, reference.h) &&
                std::ranges::equal(guest_state.buffer, reference.p), "SHA-512 guest words and partial block match native");
        guest_state.low_bits = UINT64_MAX - 7;
        guest_state.high_bits = 7;
        guest.WriteWord(state, guest_state);
        Require(guest.Call("SHA512_Update", {state, input, 1}) == 1 &&
                guest.ReadWord<GuestSha512>(state).high_bits == 8 && guest.ReadWord<GuestSha512>(state).low_bits == 0,
                "Carry across the guest's 128-bit bit counter");
        guest_state.used = SHA512_CBLOCK;
        guest.WriteWord(state, guest_state);
        Require(guest.Call("SHA512_Update", {state, input, 1}) == CryptoGuest::kFallback,
                "Reject an invalid SHA-512 offset through the original guest frame");
    }
}

void VerifyGuestKeyDerivation(CryptoGuest& guest) {
    constexpr auto key = CryptoGuest::kData, input = key + 256, salt = key + 512, info = key + 768;
    constexpr auto out = CryptoGuest::kOut, size = CryptoGuest::kSize, digest = CryptoGuest::kDigest;
    // RFC 4231 and RFC 5869.
    guest.Write(key, std::vector<uint8_t>(20, 0x0b));
    guest.Write(input, "Hi There");
    Require(guest.Call("HMAC", {digest, key, 20, input, 8, out, size}) == out &&
            guest.ReadWord<uint32_t>(size) == 32, "HMAC-SHA256 guest result and length");
    guest.Expect(out, Hex("b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7"), "HMAC-SHA256");
    guest.Write(input, std::vector<uint8_t>(22, 0x0b));
    guest.Write(salt, Hex("000102030405060708090a0b0c"));
    guest.Write(info, Hex("f0f1f2f3f4f5f6f7f8f9"));
    Require(guest.Call("HKDF_extract", {out, size, digest, input, 22, salt, 13}) == 1 &&
            guest.ReadWord<uint64_t>(size) == 32, "HKDF extract guest result and size_t");
    guest.Expect(out, Hex("077709362c2e32df0ddc3f0dc47bba6390b6c73bb50f9c3122ec844ad7c2b3e5"), "HKDF PRK");
    Require(guest.Call("HKDF_expand", {out, 42, digest, out, 32, info, 10}) == 1, "HKDF expand with in-place PRK");
    guest.Expect(out, Hex("3cb25f25faacd57a90434f64d0362f2a2d2d0a90cf1a5a4c5db02d56ecc4c5bf34007208d5b887185865"),
                 "HKDF OKM");

    guest.Write(key, "password");
    guest.Write(salt, "salt");
    Require(guest.Call("PKCS5_PBKDF2_HMAC_SHA1", {key, 8, salt, 4, 1, 20, out}) == 1, "PBKDF2-SHA1");
    guest.Expect(out, Hex("0c60c80f961f0e71f3a9b524af6012062fe037a6"), "RFC 6070");
    Require(guest.Call("PKCS5_PBKDF2_HMAC", {key, 8, salt, 4, 1, digest, 32, out}) == 1, "PBKDF2-SHA256");
    guest.Expect(out, Hex("120fb6cffcf8b32c43e7225256c4f837a86548c92ccc35480805987cb70be17b"), "PBKDF2-SHA256");

    guest.WriteWord<uint32_t>(digest, NID_undef);
    Require(guest.Call("HMAC", {digest, key, 8, input, 22, out, size}) == CryptoGuest::kFallback,
            "Keep unsupported digest descriptors in the guest");
    guest.WriteWord<uint32_t>(digest, NID_sha256);
}

void VerifyGuestCurveAndStream(CryptoGuest& guest) {
    constexpr auto key = CryptoGuest::kData, peer = key + 256, out = CryptoGuest::kOut;
    // RFC 7748 X25519.
    guest.Write(key, Hex("77076d0a7318a57d3c16c17251b26645df4c2f87ebc0992ab177fba51db92c2a"));
    guest.Write(peer, Hex("de9edb7d7b7dc1b4d35b61c2ece435373f8343c85b78674dadfc7e146f882b4f"));
    guest.Call("X25519_public_from_private", {out, key});
    guest.Expect(out, Hex("8520f0098930a754748b7ddcb43ef75a0dbf3a0d26381af4eba4a98eaa9b4e6a"), "X25519 public key");
    Require(guest.Call("X25519", {out, key, peer}) == 1, "X25519 shared key");
    guest.Expect(out, Hex("4a5d9d5ba4ce2de1728e3bf480350f25e07e21c947d19e3376f09b3c1e161742"), "X25519 shared key");
    constexpr std::array<uint8_t, 64> zero{};
    guest.Write(peer, zero);
    Require(guest.Call("X25519", {out, key, peer}) == 0, "X25519 rejects a low-order point");
    guest.Expect(out, std::span(zero).first(32), "X25519 zero shared key");

    // RFC 8439 section 2.3.2, with the output aliased to the input.
    guest.Write(key, Hex("000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f"));
    guest.Write(peer, Hex("000000090000004a00000000"));
    guest.Write(out, zero);
    guest.Call("CRYPTO_chacha_20", {out, out, zero.size(), key, peer, 1});
    guest.Expect(out, Hex("10f1e7e4d13b5915500fdd1fa32071c4c7d1f4c733c068030422aa9ac3d46c4e"
                          "d2826446079faa0914c2d705d98b02a2b5129cd1de164eb9cbd083e8a2503c4e"), "ChaCha20");
}

void VerifyGuestAead(CryptoGuest& guest) {
    constexpr auto key = CryptoGuest::kData, nonce = key + 256, aad = key + 512, input = key + 768;
    constexpr auto state = CryptoGuest::kState, size = CryptoGuest::kSize, out = CryptoGuest::kOut;
    constexpr std::array<uint8_t, 32> zero{};
    const auto check = [&](uint64_t aead, std::span<const uint8_t> key_bytes, std::span<const uint8_t> nonce_bytes,
                           std::span<const uint8_t> associated, std::vector<uint8_t> encrypted,
                           std::span<const uint8_t> plaintext) {
        guest.Call("EVP_AEAD_CTX_zero", {state});
        guest.Write(key, key_bytes);
        guest.Write(nonce, nonce_bytes);
        guest.Write(aad, associated);
        guest.Write(input, encrypted);
        Require(guest.Call("EVP_AEAD_CTX_init_with_direction", {state, aead, key, key_bytes.size(), 0, 0}) == 1,
                "Initialize guest and native AEAD contexts");
        const std::array<uint64_t, 2> stack{aad, associated.size()};
        const auto open = [&](uint64_t dst) {
            return guest.Call("EVP_AEAD_CTX_open", {state, dst, size, encrypted.size(), nonce, 12, input, encrypted.size()},
                              stack);
        };
        Require(open(out) == 1 && guest.ReadWord<uint64_t>(size) == plaintext.size(), "Authenticate AEAD record");
        guest.Expect(out, plaintext, "AEAD plaintext");
        Require(open(input) == 1, "Authenticate an in-place AEAD record");
        guest.Expect(input, plaintext, "In-place AEAD plaintext");

        encrypted.back() ^= 1;
        guest.Write(input, encrypted);
        Require(open(out) == associated.size() && guest.ReadWord<uint64_t>(size) == 0,
                "Invalid tag falls back with both guest stack arguments");
        encrypted.back() ^= 1;
        guest.Write(input, encrypted);
        guest.WriteWord<uint8_t>(state + 1, 1);
        Require(open(out) == associated.size(), "A changed guest context invalidates the native state");
        guest.WriteWord<uint8_t>(state + 1, 0);
        guest.Call("EVP_AEAD_CTX_cleanup", {state});
        Require(open(out) == associated.size(), "AEAD cleanup releases the native context");
    };
    check(CryptoGuest::kTls13, std::span(zero).first(16), std::span(zero).first(12), {},
          Hex("0388dace60b6a392f328c2b971b2fe78ab6e47d42cec13bdf53a67b21257bddf"), std::span(zero).first(16));
    check(CryptoGuest::kTls12, zero, std::span(zero).first(12), {},
          Hex("cea7403d4d606b6e074ec5d3baf39d18d0d1c8a799996bf0265b98b5d48ab919"), std::span(zero).first(16));
    constexpr std::string_view plaintext =
        "Ladies and Gentlemen of the class of '99: If I could offer you only one tip for the future, sunscreen would be it.";
    check(4, Hex("808182838485868788898a8b8c8d8e8f909192939495969798999a9b9c9d9e9f"),
          Hex("070000004041424344454647"), Hex("50515253c0c1c2c3c4c5c6c7"),
          Hex("d31a8d34648e60db7b86afbc53ef7ec2a4aded51296e08fea9e2b5a736ee62d6"
              "3dbea45e8ca9671282fafb69da92728b1a71de0a9e060b2905d6a5b67ecd3b36"
              "92ddbd7f2d778b8c9803aee328091b58fab324e4fad675945585808b4831d7bc"
              "3ff4def08e4b7a9de576d26586cec64b61161ae10b594f09e26a7e902ecbd0600691"),
          {reinterpret_cast<const uint8_t*>(plaintext.data()), plaintext.size()});
    Require(guest.Resolve("EVP_AEAD_CTX_open", false, "libunknown.so") < WA_HOST_STUB_BASE,
            "AEAD interception is scoped to the audited TLS caller");
}

void VerifyGuestSeal(CryptoGuest& guest) {
    constexpr auto key = CryptoGuest::kData, nonce = key + 256, aad = key + 512, input = key + 768;
    constexpr auto state = CryptoGuest::kState, length = CryptoGuest::kSize, out = CryptoGuest::kOut, tag = out + 512;
    constexpr std::array<uint8_t, 32> key_bytes{};
    constexpr std::array<uint8_t, 4> data{0x17, 0x81, 0x19, 0x5a};
    constexpr std::array<uint8_t, 5> aad_bytes{23, 3, 3, 0, 20};
    constexpr uint8_t extra = 23;
    guest.Write(key, key_bytes);
    guest.Write(input, data);
    guest.Write(aad, aad_bytes);
    guest.WriteWord(input + 64, extra);
    const auto verify = [&](uint64_t algorithm, const EVP_AEAD* reference_algorithm, size_t key_size, bool tls13) {
        guest.WriteWord(state, std::array<uint8_t, 600>{});
        guest.WriteWord<uint8_t>(state + 0x248, tls13);
        Require(guest.Call("EVP_AEAD_CTX_init_with_direction", {state, algorithm, key, key_size, 0, evp_aead_seal}) == 1,
                "Initialize the TLS sealing context");
        bssl::UniquePtr<EVP_AEAD_CTX> reference(EVP_AEAD_CTX_new(reference_algorithm, key_bytes.data(), key_size, 16));
        Require(bool(reference), "Initialize the native TLS reference");
        std::array<uint8_t, 12> iv{5, 4, 3, 2, 0, 0, 0, 0, 0, 0, 0, uint8_t(tls13 ? 0xa2 : 0)};
        guest.Write(nonce, iv);
        std::array<uint8_t, data.size() + 16> ciphertext;
        size_t expected_size = 0;
        Require(EVP_AEAD_CTX_seal(reference.get(), ciphertext.data(), &expected_size, ciphertext.size(),
                iv.data(), iv.size(), data.data(), data.size(), aad_bytes.data(), aad_bytes.size()) == 1,
                "Seal the first reference TLS record");
        const std::array<uint64_t, 2> stack{aad, aad_bytes.size()};
        const auto seal = [&] {
            return guest.Call("EVP_AEAD_CTX_seal", {state, out, length, ciphertext.size(), nonce, 12, input, data.size()}, stack);
        };
        Require(seal() == 1 && guest.ReadWord<uint64_t>(length) == expected_size, "Seal the first guest TLS record");
        guest.Expect(out, ciphertext, "TLS ciphertext and tag are bit exact");
        Require(seal() == aad_bytes.size() && guest.ReadWord<uint64_t>(length) == 0,
                "Repeated nonce must reach the original guest rejection with its stack intact");

        iv.back() ^= 1;
        guest.Write(nonce, iv);
        std::array<uint8_t, data.size()> body;
        std::array<uint8_t, 17> tag_bytes;
        Require(EVP_AEAD_CTX_seal_scatter(reference.get(), body.data(), tag_bytes.data(), &expected_size,
                tag_bytes.size(), iv.data(), iv.size(), data.data(), data.size(), &extra, 1,
                aad_bytes.data(), aad_bytes.size()) == 1, "Seal scatter with the reference TLS context");
        const std::array<uint64_t, 5> scatter_stack{data.size(), input + 64, 1, aad, aad_bytes.size()};
        const auto scatter = [&] {
            return guest.Call("EVP_AEAD_CTX_seal_scatter", {state, out, tag, length, tag_bytes.size(), nonce, 12, input},
                              scatter_stack);
        };
        Require(scatter() == 1 && guest.ReadWord<uint64_t>(length) == expected_size, "Seal a guest scatter record");
        guest.Expect(out, body, "Scatter record body matches the reference");
        guest.Expect(tag, tag_bytes, "Scatter record tag and extra byte match the reference");
        Require(guest.ReadWord<uint64_t>(state + 0x238) == 2 && scatter() == aad_bytes.size() &&
                guest.ReadWord<uint64_t>(length) == 0, "Both sealing entry points share the guest nonce counter");
        guest.Call("EVP_AEAD_CTX_cleanup", {state});
        Require(seal() == aad_bytes.size(), "Sealing after cleanup falls back to the guest");
    };
    verify(CryptoGuest::kTls13, EVP_aead_aes_128_gcm_tls13(), 16, true);
    verify(CryptoGuest::kTls12, EVP_aead_aes_256_gcm_tls12(), 32, false);
}

void VerifyGuestZlib(CryptoGuest& guest) {
    constexpr auto text = std::string_view("123456789");
    const auto compressed = Hex("789c33343236313533b7b00400091e01de");
    constexpr auto input = CryptoGuest::kData + 4095, output = CryptoGuest::kOut;
    constexpr auto size = CryptoGuest::kSize, stream = CryptoGuest::kState, version = CryptoGuest::kDigest + 64;
    constexpr auto in_size = size + 8, encode = stream + 512;
    constexpr auto ok = 0, stream_end = 1, finish = 4;
    constexpr size_t space = 64;
    const auto call = [&](std::string_view name, std::initializer_list<uint64_t> args) {
        const auto binding = guest.Virtual(name);
        Require(binding >= WA_HOST_STUB_BASE, name);
        return static_cast<int32_t>(guest.Call(binding, args));
    };
    guest.Write(input, text);
    guest.WriteWord<uint64_t>(size, space);
    Require(call("compress2", {output, size, input, text.size(), 6}) == ok &&
            guest.ReadWord<uint64_t>(size) == compressed.size(), "Guest compress2 produces the reference size");
    guest.Expect(output, compressed, "Guest compress2 produces the reference bytes");

    guest.Write(input, compressed);
    guest.WriteWord<uint8_t>(input + compressed.size(), 0x7d);
    guest.WriteWord<uint64_t>(in_size, compressed.size() + 1);
    guest.WriteWord<uint64_t>(size, space);
    Require(call("uncompress2", {output, size, input, in_size}) == ok &&
            guest.ReadWord<uint64_t>(size) == text.size() && guest.ReadWord<uint64_t>(in_size) == compressed.size(),
            "Guest uncompress2 reports the exact input consumed and output produced");
    guest.Expect(output, Hex("313233343536373839"), "Guest uncompress2 produces the original bytes");
    guest.WriteWord<uint64_t>(size, 2);
    Require(call("uncompress", {output, size, input, compressed.size()}) == -5, "Guest uncompress handles short output");
    guest.WriteWord<uint64_t>(size, space);
    Require(call("uncompress", {output, size, input, compressed.size()}) == ok, "Guest uncompress decodes the stream");

    // z_stream on ARM64 has 14 eight-byte slots, with uInt and int
    // fields using only the lower four bytes of their slots.
    constexpr std::array<uint64_t, 14> empty{};
    guest.WriteWord(stream, empty);
    guest.Write(version, std::string_view("1.2.13\0", 7));
    Require(call("inflateInit2_", {stream, 15, version, sizeof(empty)}) == ok, "Initialize guest inflate state");
    const auto set_buffers = [&](uint64_t base, uint64_t n_in, uint64_t n_out) {
        guest.WriteWord<uint64_t>(base, input);
        guest.WriteWord<uint32_t>(base + 8, n_in);
        guest.WriteWord<uint64_t>(base + 24, output);
        guest.WriteWord<uint32_t>(base + 32, n_out);
    };
    set_buffers(stream, compressed.size(), 3);
    Require(call("inflate", {stream, 0}) == ok && guest.ReadWord<uint64_t>(stream + 40) == 3 &&
            guest.ReadWord<uint64_t>(stream + 24) == output + 3, "Guest inflate advances the output cursor");
    guest.WriteWord<uint32_t>(stream + 32, space - 3);
    Require(call("inflate", {stream, finish}) == stream_end &&
            guest.ReadWord<uint64_t>(stream + 16) == compressed.size() &&
            guest.ReadWord<uint64_t>(stream + 40) == text.size(), "Guest inflate resumes the stream");
    guest.Expect(output, Hex("313233343536373839"), "Guest streaming inflate is bit exact");
    Require(call("inflateReset", {stream}) == ok && guest.ReadWord<uint64_t>(stream + 40) == 0,
            "Guest inflate reset clears totals");
    set_buffers(stream, compressed.size(), space);
    Require(call("inflate", {stream, finish}) == stream_end && call("inflateEnd", {stream}) == ok &&
            guest.ReadWord<uint64_t>(stream + 56) == 0, "Guest inflate can reuse and release an initialized stream");
    Require(call("inflateInit_", {stream, version, sizeof(empty) - 8}) == -6 &&
            call("inflateInit_", {stream, version, sizeof(empty)}) == ok && call("inflateEnd", {stream}) == ok,
            "Guest inflateInit validates the guest ABI");

    guest.WriteWord(encode, empty);
    guest.Write(input, text);
    Require(call("deflateInit_", {encode, 6, version, sizeof(empty)}) == ok, "Initialize guest deflate");
    set_buffers(encode, text.size(), space);
    Require(call("deflate", {encode, finish}) == stream_end &&
            guest.ReadWord<uint64_t>(encode + 40) == compressed.size() && call("deflateReset", {encode}) == ok,
            "Guest deflate and reset use native stream state");
    guest.Expect(output, compressed, "Guest streaming deflate is bit exact");
    Require(call("deflateEnd", {encode}) == ok, "Release native deflate state");
}

void VerifyGuestCrypto() {
    CryptoGuest guest;
    VerifyGuestHashes(guest);
    VerifyGuestKeyDerivation(guest);
    VerifyGuestCurveAndStream(guest);
    VerifyGuestAead(guest);
    VerifyGuestSeal(guest);
    VerifyGuestZlib(guest);

    guest.Write(CryptoGuest::kData, "123456789");
    Require(guest.Call(guest.Virtual("crc32"), {0, CryptoGuest::kData, 9}) == 0xcbf43926 &&
            guest.Call(guest.Virtual("adler32"), {1, CryptoGuest::kData, 9}) == 0x091e01de,
            "Native zlib checksums through guest imports");
}

void VerifyResponseCookies(Vm& vm) {
    constexpr auto kCookieManager = "Landroid/webkit/CookieManager;";
    ScopedHandleScope roots(vm);
    auto* manager = roots.Hold(vm.CallStatic(kCookieManager, "getInstance", "()Landroid/webkit/CookieManager;").ref());
    auto* url = roots.Hold(vm.NewString("https://example.test/path/response"));
    const auto store = [&](std::string_view header) {
        ScopedHandleScope call(vm);
        vm.CallVirtual(manager, "setCookie", "(Ljava/lang/String;Ljava/lang/String;)V",
                       std::array{Value::Ref(url), Value::Ref(call.Hold(vm.NewString(header)))});
    };
    store("session=ready~; Secure; Path=/path");
    store("session=bad\x1f");
    store("session=bad\x7f");
    store("session=bad\xc3\xa9");
    auto* cookies = vm.CallVirtual(manager, "getCookie", "(Ljava/lang/String;)Ljava/lang/String;",
                                   std::array{Value::Ref(url)}).ref();
    Require(cookies && vm.StringUtf8(cookies) == "session=ready~", "WebView stores printable response cookies only");
    auto* gc_count = vm.CallStatic("Landroid/os/Debug;", "getRuntimeStat", "(Ljava/lang/String;)Ljava/lang/String;",
                                   std::array{Value::Ref(roots.Hold(vm.NewString("art.gc.gc-count")))}).ref();
    Require(gc_count && !vm.StringUtf8(gc_count).empty(), "Debug.getRuntimeStat returns GC counters");
    auto* unknown = vm.CallStatic("Landroid/os/Debug;", "getRuntimeStat", "(Ljava/lang/String;)Ljava/lang/String;",
                                  std::array{Value::Ref(roots.Hold(vm.NewString("art.gc.unknown")))}).ref();
    Require(!unknown, "Debug.getRuntimeStat returns null for unknown keys");
}

void VerifyAesGcm(Vm& vm) {
    ScopedHandleScope roots(vm);
    auto& runtime = wa::interp::JniBridge::From(vm.JniEnv()).Vm();
    const auto bytes = [&](std::span<const uint8_t> input) {
        auto* array = roots.Hold(runtime.NewArray(runtime.linker.Resolve("[B"), input.size()));
        runtime.WritePrimitiveArray(*array, 0, input);
        return Value::Ref(array);
    };
    constexpr std::array<uint8_t, 16> zero{};
    constexpr std::array<uint8_t, 32> expected{
        0x03, 0x88, 0xda, 0xce, 0x60, 0xb6, 0xa3, 0x92, 0xf3, 0x28, 0xc2, 0xb9, 0x71, 0xb2, 0xfe, 0x78,
        0xab, 0x6e, 0x47, 0xd4, 0x2c, 0xec, 0x13, 0xbd, 0xf5, 0x3a, 0x67, 0xb2, 0x12, 0x57, 0xbd, 0xdf};
    auto* key = roots.Hold(vm.NewObject("Ljavax/crypto/spec/SecretKeySpec;", "([BLjava/lang/String;)V",
        std::array{bytes(zero), Value::Ref(roots.Hold(vm.NewString("AES")))}));
    auto* params = roots.Hold(vm.NewObject("Ljavax/crypto/spec/GCMParameterSpec;", "(I[B)V",
        std::array{Value::Int(128), bytes(std::span(zero).first(12))}));
    auto* cipher = roots.Hold(vm.CallStatic("Ljavax/crypto/Cipher;", "getInstance",
        "(Ljava/lang/String;)Ljavax/crypto/Cipher;",
        std::array{Value::Ref(roots.Hold(vm.NewString("AES/GCM/NoPadding")))}).ref());
    const auto init = [&](int mode) {
        vm.CallVirtual(cipher, "init", "(ILjava/security/Key;Ljava/security/spec/AlgorithmParameterSpec;)V",
                       std::array{Value::Int(mode), Value::Ref(key), Value::Ref(params)});
    };
    const auto equal = [&](const Object& result, std::span<const uint8_t> expected_bytes) {
        if (runtime.ArrayLength(result) != expected_bytes.size()) return false;
        for (size_t i = 0; i < expected_bytes.size(); ++i)
            if (static_cast<uint8_t>(runtime.ArrayElement(result, i).i()) != expected_bytes[i]) return false;
        return true;
    };
    init(1);
    auto encrypted = roots.Hold(vm.CallVirtual(cipher, "doFinal", "([B)[B", std::array{bytes(zero)}));
    Require(equal(*encrypted.ref(), expected), "Match AES-GCM ciphertext and authentication tag");
    init(2);
    auto decrypted = roots.Hold(vm.CallVirtual(cipher, "doFinal", "([B)[B", std::array{encrypted}));
    Require(equal(*decrypted.ref(), zero), "Decrypt the AES-GCM vector");
    auto corrupted = expected;
    corrupted.back() ^= 1;
    try {
        vm.CallVirtual(cipher, "doFinal", "([B)[B", std::array{bytes(corrupted)});
    } catch (const wa::interp::ManagedException&) {
        const auto error = vm.ExceptionSummary();
        vm.ClearException();
        Require(error.starts_with("Ljavax/crypto/AEADBadTagException;"), error);
        return;
    }
    throw std::runtime_error("Accepted an invalid AES-GCM authentication tag");
}

void VerifyTlsSocket(Vm& vm, Object* manager, int peer_port) {
#ifndef __EMSCRIPTEN__
    struct SocketFd {
        int fd;
        ~SocketFd() { if (fd >= 0) close(fd); }
    } listener{socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)};
    Require(listener.fd >= 0, "Open loopback TLS listener");
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    auto* local = reinterpret_cast<sockaddr*>(&address);
    socklen_t address_size = sizeof(address);
    Require(bind(listener.fd, local, address_size) == 0 && listen(listener.fd, 1) == 0 &&
            getsockname(listener.fd, local, &address_size) == 0, "Bind loopback TLS listener");
    bssl::UniquePtr<SSL_CTX> server(SSL_CTX_new(TLS_server_method()));
    Require(server && SSL_CTX_use_certificate_chain_file(server.get(), WA_TLS_FIXTURE) == 1 &&
            SSL_CTX_use_PrivateKey_file(server.get(), WA_TLS_FIXTURE_KEY, SSL_FILETYPE_PEM) == 1,
            "Load loopback TLS certificate and key");
    peer_port = ntohs(address.sin_port);
    bool server_exchanged = false;
    std::jthread peer([&] {
        pollfd ready{.fd = listener.fd, .events = POLLIN, .revents = 0};
        if (poll(&ready, 1, 7000) != 1) return;
        SocketFd connection{accept(listener.fd, nullptr, nullptr)};
        if (connection.fd < 0) return;
        const timeval timeout{5, 0};
        setsockopt(connection.fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        setsockopt(connection.fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
#ifdef SO_NOSIGPIPE
        const int prevent_sigpipe = 1;
        setsockopt(connection.fd, SOL_SOCKET, SO_NOSIGPIPE, &prevent_sigpipe, sizeof(prevent_sigpipe));
#endif
        bssl::UniquePtr<SSL> ssl(SSL_new(server.get()));
        char request = 0;
        server_exchanged = ssl && SSL_set_fd(ssl.get(), connection.fd) == 1 && SSL_accept(ssl.get()) == 1 &&
            SSL_read(ssl.get(), &request, 1) == 1 && request == 'Q' && SSL_write(ssl.get(), "A", 1) == 1;
        if (server_exchanged) SSL_shutdown(ssl.get());
    });
#endif

    using namespace wa::dbt;
    vm.SetHostAddressLookup(ResolveHostedAddress);
    vm.SetHostStreamSockets({OpenHostedStreamSocket, FinishHostedStreamSocket,
                             SetHostedStreamSocketOption, ShutdownHostedStreamSocket});
    ScopedHandleScope roots(vm);
    const auto string = [&](std::string_view value) { return Value::Ref(roots.Hold(vm.NewString(value))); };
    auto* context = roots.Hold(vm.CallStatic("Ljavax/net/ssl/SSLContext;", "getInstance",
        "(Ljava/lang/String;)Ljavax/net/ssl/SSLContext;", std::array{string("TLSv1.3")}).ref());
    auto& runtime = wa::interp::JniBridge::From(vm.JniEnv()).Vm();
    auto* managers = roots.Hold(runtime.NewArray(runtime.linker.Resolve("[Ljavax/net/ssl/TrustManager;"), 1));
    runtime.StoreArrayElement(*managers, 0, Value::Ref(manager));
    vm.CallVirtual(context, "init", "([Ljavax/net/ssl/KeyManager;[Ljavax/net/ssl/TrustManager;Ljava/security/SecureRandom;)V",
                   std::array{Value{}, Value::Ref(managers), Value{}});
    auto* factory = roots.Hold(vm.CallVirtual(context, "getSocketFactory", "()Ljavax/net/ssl/SSLSocketFactory;").ref());
    constexpr auto kHttps = "Ljavax/net/ssl/HttpsURLConnection;";
    constexpr auto kDefaultFactory = "()Ljavax/net/ssl/SSLSocketFactory;";
    constexpr auto kSetFactory = "(Ljavax/net/ssl/SSLSocketFactory;)V";
    const auto previous = roots.Hold(vm.CallStatic(kHttps, "getDefaultSSLSocketFactory", kDefaultFactory));
    vm.CallStatic(kHttps, "setDefaultSSLSocketFactory", kSetFactory, std::array{Value::Ref(factory)});
    Require(vm.CallStatic(kHttps, "getDefaultSSLSocketFactory", kDefaultFactory).ref() == factory,
            "HTTPS connections can override their default TLS socket factory");
    vm.CallStatic(kHttps, "setDefaultSSLSocketFactory", kSetFactory, std::array{previous});
    const auto port = Value::Int(peer_port);
    auto* raw = roots.Hold(vm.NewObject("Ljava/net/Socket;", "(Ljava/lang/String;I)V", std::array{string("127.0.0.1"), port}));
    auto* tls = roots.Hold(vm.CallVirtual(factory, "createSocket", "(Ljava/net/Socket;Ljava/lang/String;IZ)Ljava/net/Socket;",
        std::array{Value::Ref(raw), string("localhost"), port, Value::Int(1)}).ref());
    vm.CallVirtual(tls, "setSoTimeout", "(I)V", std::array{Value::Int(5000)});
    auto* parameters = roots.Hold(vm.CallVirtual(tls, "getSSLParameters", "()Ljavax/net/ssl/SSLParameters;").ref());
    vm.CallVirtual(parameters, "setEndpointIdentificationAlgorithm", "(Ljava/lang/String;)V", std::array{string("HTTPS")});
    vm.CallVirtual(tls, "setSSLParameters", "(Ljavax/net/ssl/SSLParameters;)V", std::array{Value::Ref(parameters)});
    vm.CallVirtual(tls, "startHandshake", "()V");
    auto* session = roots.Hold(vm.CallVirtual(tls, "getSession", "()Ljavax/net/ssl/SSLSession;").ref());
    Require(vm.StringUtf8(vm.CallVirtual(session, "getProtocol", "()Ljava/lang/String;").ref()) == "TLSv1.3",
            "JSSE negotiates the requested protocol");
    auto* verifier = roots.Hold(vm.CallStatic(kHttps, "getDefaultHostnameVerifier", "()Ljavax/net/ssl/HostnameVerifier;").ref());
    constexpr auto kVerifyHost = "(Ljava/lang/String;Ljavax/net/ssl/SSLSession;)Z";
    Require(vm.CallVirtual(verifier, "verify", kVerifyHost, std::array{string("localhost"), Value::Ref(session)}).i() &&
            !vm.CallVirtual(verifier, "verify", kVerifyHost, std::array{string("wrong.example"), Value::Ref(session)}).i(),
            "Default HTTPS verifier checks the peer certificate's hostname");
    auto* output = roots.Hold(vm.CallVirtual(tls, "getOutputStream", "()Ljava/io/OutputStream;").ref());
    vm.CallVirtual(output, "write", "(I)V", std::array{Value::Int('Q')});
    auto* input = roots.Hold(vm.CallVirtual(tls, "getInputStream", "()Ljava/io/InputStream;").ref());
    Require(vm.CallVirtual(input, "read", "()I").i() == 'A', "Exchange encrypted application data");
    vm.CallVirtual(tls, "close", "()V");
#ifndef __EMSCRIPTEN__
    peer.join();
    Require(server_exchanged, "Loopback server completed the TLS session");
#endif
}

void Verify(Vm& vm, int peer_port) {
    ScopedHandleScope roots(vm);
    const auto text = [&](std::string_view value) { return Value::Ref(roots.Hold(vm.NewString(value))); };
    const auto make_store = [&](Value type) {
        auto* store = roots.Hold(vm.CallStatic(kKeyStore, "getInstance",
            "(Ljava/lang/String;)Ljava/security/KeyStore;", std::array{type}).ref());
        vm.CallVirtual(store, "load", "(Ljava/io/InputStream;[C)V", std::array{Value::Ref(nullptr), Value::Ref(nullptr)});
        return store;
    };
    auto* system = make_store(text("AndroidCAStore"));
    Require(vm.CallVirtual(system, "size", "()I").i() == 145, "Load the staged Android 17 trust anchors");
    auto* aliases = roots.Hold(vm.CallVirtual(system, "aliases", "()Ljava/util/Enumeration;").ref());
    auto alias = vm.CallVirtual(aliases, "nextElement", "()Ljava/lang/Object;");
    roots.Hold(alias.ref());
    Require(vm.StringUtf8(alias.ref()).starts_with("system:"), "Use Android system CA aliases");

    auto* factory = roots.Hold(vm.CallStatic("Ljava/security/cert/CertificateFactory;", "getInstance",
        "(Ljava/lang/String;)Ljava/security/cert/CertificateFactory;", std::array{text("X.509")}).ref());
    auto* fixture = roots.Hold(vm.NewObject("Ljava/io/FileInputStream;", "(Ljava/lang/String;)V",
        std::array{text("/tls-fixture.pem")}));
    auto* certificate = roots.Hold(vm.CallVirtual(factory, "generateCertificate",
        "(Ljava/io/InputStream;)Ljava/security/cert/Certificate;", std::array{Value::Ref(fixture)}).ref());
    vm.CallVirtual(fixture, "close", "()V");
    auto* principal = roots.Hold(vm.CallVirtual(certificate, "getSubjectX500Principal",
        "()Ljavax/security/auth/x500/X500Principal;").ref());
    Require(vm.StringUtf8(vm.CallVirtual(principal, "getName", "()Ljava/lang/String;").ref()) == "CN=localhost",
            "Decode the X.500 subject");
    vm.CallVirtual(certificate, "checkValidity", "()V");
    auto* key = roots.Hold(vm.CallVirtual(certificate, "getPublicKey", "()Ljava/security/PublicKey;").ref());
    vm.CallVirtual(certificate, "verify", "(Ljava/security/PublicKey;)V", std::array{Value::Ref(key)});

    const auto make_manager = [&](Object* store) {
        auto* factory = roots.Hold(vm.CallStatic(kFactory, "getInstance",
            "(Ljava/lang/String;)Ljavax/net/ssl/TrustManagerFactory;", std::array{text("X509")}).ref());
        vm.CallVirtual(factory, "init", "(Ljava/security/KeyStore;)V", std::array{Value::Ref(store)});
        auto* managers = roots.Hold(vm.CallVirtual(factory, "getTrustManagers", "()[Ljavax/net/ssl/TrustManager;").ref());
        Require(managers && managers->ArrayLength() > 0, "TrustManagerFactory provides a trust manager");
        return roots.Hold(managers->ReferenceArray()[0]);
    };
    auto type = vm.CallStatic(kKeyStore, "getDefaultType", "()Ljava/lang/String;");
    roots.Hold(type.ref());
    auto* store = make_store(type);
    vm.CallVirtual(store, "setCertificateEntry", "(Ljava/lang/String;Ljava/security/cert/Certificate;)V",
        std::array{text("local"), Value::Ref(certificate)});
    auto* manager = make_manager(store);
    auto chain = vm.CallVirtual(manager, "getAcceptedIssuers",
        "()[Ljava/security/cert/X509Certificate;");
    roots.Hold(chain.ref());
    auto* extensions = roots.Hold(vm.NewObject(kExtensions, "(Ljavax/net/ssl/X509TrustManager;)V",
        std::array{Value::Ref(manager)}));
    constexpr auto kVerify = "([Ljava/security/cert/X509Certificate;Ljava/lang/String;Ljava/lang/String;)Ljava/util/List;";
    const auto auth = text("RSA");
    const auto localhost = text("localhost");
    auto* verified = roots.Hold(vm.CallVirtual(extensions, "checkServerTrusted", kVerify,
        std::array{chain, auth, localhost}).ref());
    Require(vm.CallVirtual(verified, "size", "()I").i() == 1, "Return the verified chain");

    const auto reject = [&](Object* trust, Value host, std::string_view message) {
        try {
            vm.CallVirtual(trust, "checkServerTrusted", kVerify, std::array{chain, auth, host});
        } catch (const wa::interp::ManagedException&) {
            const auto error = vm.ExceptionSummary();
            vm.ClearException();
            Require(error.starts_with("Ljava/security/cert/CertificateException;"), error);
            return;
        }
        throw std::runtime_error(std::string(message));
    };
    reject(extensions, text("wrong.example"), "Wrong-host chain was trusted");
    auto* default_extensions = roots.Hold(vm.NewObject(kExtensions, "(Ljavax/net/ssl/X509TrustManager;)V",
        std::array{Value::Ref(make_manager(nullptr))}));
    reject(default_extensions, localhost, "Untrusted chain was trusted by the system store");
    VerifyTlsSocket(vm, manager, peer_port);
}

}  // namespace

int main(int argc, char** argv) {
    Vm vm(wa::interp::Options{.capture_exception_stack = true});
    try {
        vm.LoadDexFile(WA_TLS_FRAMEWORK);
        vm.LoadFallbackDexFile(WA_TLS_FALLBACK);
        std::ifstream fixture(WA_TLS_FIXTURE, std::ios::binary);
        const std::vector<uint8_t> pem{std::istreambuf_iterator<char>(fixture), {}};
        Require(!pem.empty(), "Read the TLS certificate fixture");
        vm.MountReadOnlyFile("/tls-fixture.pem", pem);
        int peer_port = 0;
#ifdef __EMSCRIPTEN__
        Require(argc == 2, "Expected the TLS fixture port");
        peer_port = std::stoi(argv[1]);
        Require(peer_port > 0 && peer_port <= 65535, "Valid TLS fixture port");
#endif
        VerifyGuestCrypto();
        std::cout << "Guest crypto vectors and zlib checksums matched\n";
        VerifyResponseCookies(vm);
        VerifyAesGcm(vm);
        Verify(vm, peer_port);
        std::cout << "AndroidCAStore loaded 145 roots, rejected wrong-host and untrusted chains, and exchanged TLS 1.3 data\n";
        return 0;
    } catch (const wa::interp::ManagedException&) {
        std::cerr << vm.ExceptionSummary() << '\n';
        for (const auto& frame : vm.ExceptionStackTrace()) std::cerr << "  " << frame << '\n';
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
    }
    return 1;
}
