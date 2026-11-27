#include "boot.h"

#include <algorithm>
#include <arpa/inet.h>
#include <array>
#include <climits>
#include <vector>

#include <openssl/bio.h>
#include <openssl/bytestring.h>
#include <openssl/cipher.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/mem.h>
#include <openssl/obj.h>
#include <openssl/pem.h>
#include <openssl/pkcs7.h>
#include <openssl/pool.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

namespace wa::interp {

struct TlsClient {
  bssl::UniquePtr<SSL> ssl;
};

namespace {

struct SystemCaFile {
  const char* name;
  size_t offset;
  size_t length;
};

#include "system_ca_certificates.inc"

constexpr auto kCertificateException = "Ljava/security/cert/CertificateException;";
constexpr auto kParsingException = "Ljava/security/cert/CertificateParsingException;";
constexpr auto kProviderException = "Ljava/security/ProviderException;";

std::vector<uint8_t> ReadBytes(Runtime& vm, Object* source) {
  const auto& array = vm.NonNull(source);
  std::vector<uint8_t> bytes(vm.ArrayLength(array));
  for (size_t i = 0; i < bytes.size(); ++i) bytes[i] = vm.ArrayElement(array, i).i();
  return bytes;
}

Value MakeBytes(Runtime& vm, std::span<const uint8_t> bytes) {
  auto* array = vm.NewArray(vm.linker.Resolve("[B"), bytes.size());
  for (size_t i = 0; i < bytes.size(); ++i) array->elements[i] = Value::Int(static_cast<int8_t>(bytes[i]));
  return Value::Ref(array);
}

Value AesGcm(Runtime& vm, Object*, Values args) {
  const auto key = ReadBytes(vm, args[0].ref());
  const auto iv = ReadBytes(vm, args[1].ref());
  const auto aad = ReadBytes(vm, args[2].ref());
  const auto input = ReadBytes(vm, args[3].ref());
  const int tag = args[4].i();
  const bool encrypt = args[5].i();
  constexpr auto bad_tag = "Ljavax/crypto/AEADBadTagException;";
  const auto* cipher = key.size() == 16 ? EVP_aes_128_gcm() :
                       key.size() == 24 ? EVP_aes_192_gcm() :
                       key.size() == 32 ? EVP_aes_256_gcm() : nullptr;
  if (!cipher || iv.empty() || iv.size() > INT_MAX || aad.size() > INT_MAX ||
      input.size() > INT_MAX - 16 || tag < 12 || tag > 16) {
    vm.Fail(kProviderException, "Invalid AES-GCM input");
  }
  if (!encrypt && input.size() < size_t(tag)) vm.Fail(bad_tag, "Missing AES-GCM authentication tag");
  const auto count = encrypt ? input.size() : input.size() - tag;
  bssl::UniquePtr<EVP_CIPHER_CTX> ctx(EVP_CIPHER_CTX_new());
  int written = 0;
  if (!ctx || !EVP_CipherInit_ex(ctx.get(), cipher, nullptr, nullptr, nullptr, encrypt) ||
      !EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_SET_IVLEN, iv.size(), nullptr) ||
      !EVP_CipherInit_ex(ctx.get(), nullptr, nullptr, key.data(), iv.data(), encrypt) ||
      (!aad.empty() && !EVP_CipherUpdate(ctx.get(), nullptr, &written, aad.data(), aad.size()))) {
    vm.Fail(kProviderException, "Could not initialize AES-GCM");
  }
  if (!encrypt) {
    std::array<uint8_t, 16> expected{};
    std::copy_n(input.data() + count, tag, expected.data());
    if (!EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_SET_TAG, tag, expected.data()))
      vm.Fail(kProviderException, "Could not set the AES-GCM authentication tag");
  }
  std::vector<uint8_t> output(count + 16);
  written = 0;
  if (count && !EVP_CipherUpdate(ctx.get(), output.data(), &written, input.data(), count))
    vm.Fail(kProviderException, "AES-GCM could not process input");
  int final_size = 0;
  if (!EVP_CipherFinal_ex(ctx.get(), output.data() + written, &final_size)) {
    if (!encrypt) vm.Fail(bad_tag, "AES-GCM authentication failed");
    vm.Fail(kProviderException, "AES-GCM encryption failed");
  }
  size_t size = written + final_size;
  if (encrypt) {
    if (!EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_GET_TAG, tag, output.data() + size))
      vm.Fail(kProviderException, "Could not read the AES-GCM authentication tag");
    size += tag;
  }
  return MakeBytes(vm, std::span(output).first(size));
}

constexpr auto kSslException = "Ljavax/net/ssl/SSLException;";
constexpr auto kSslHandshake = "Ljavax/net/ssl/SSLHandshakeException;";

bssl::UniquePtr<SSL> NewClient(Runtime& vm) {
  bssl::UniquePtr<SSL_CTX> context(SSL_CTX_new(TLS_client_method()));
  bssl::UniquePtr<SSL> ssl(context ? SSL_new(context.get()) : nullptr);
  if (!ssl) vm.Fail(kProviderException, "Could not initialize BoringSSL");
  SSL_set_connect_state(ssl.get());
  SSL_set_mode(ssl.get(), SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
  return ssl;
}

SSL* Tls(Runtime& vm, Object* self) {
  const auto found = vm.tls_clients.find(self);
  if (found == vm.tls_clients.end()) vm.Fail(kSslException, "TLS socket is closed");
  return found->second->ssl.get();
}

std::vector<const SSL_CIPHER*> ClientCiphers(SSL* ssl) {
  std::vector<const SSL_CIPHER*> ciphers;
  for (uint16_t id : {0x1301, 0x1302, 0x1303}) {
    if (const auto* cipher = SSL_get_cipher_by_value(id)) ciphers.push_back(cipher);
  }
  const auto* legacy = SSL_get_ciphers(ssl);
  for (size_t i = 0; i < sk_SSL_CIPHER_num(legacy); ++i) {
    const auto* cipher = sk_SSL_CIPHER_value(legacy, i);
    if (std::ranges::find(ciphers, cipher) == ciphers.end()) ciphers.push_back(cipher);
  }
  return ciphers;
}

Value SupportedCipherSuites(Runtime& vm, Object*, Values) {
  auto ssl = NewClient(vm);
  const auto ciphers = ClientCiphers(ssl.get());
  RootScope roots(vm);
  auto* result = roots.Hold(vm.NewArray(vm.linker.Resolve("[Ljava/lang/String;"), ciphers.size()));
  for (size_t i = 0; i < ciphers.size(); ++i) {
    result->elements[i] = Value::Ref(vm.NewString(DecodeUtf8(SSL_CIPHER_standard_name(ciphers[i]))));
  }
  return Value::Ref(result);
}

Value BeginTls(Runtime& vm, Object* self, Values args) {
  auto ssl = NewClient(vm);
  const auto host = EncodeUtf8(vm.NonNull(args[0].ref()).text, false);
  const int versions = args[1].i();
  const auto& suites = vm.NonNull(args[2].ref());
  const auto& protocols = vm.NonNull(args[3].ref());
  std::string legacy;
  bool use_tls13 = false;
  const auto available = ClientCiphers(ssl.get());
  for (size_t i = 0; i < vm.ArrayLength(suites); ++i) {
    const auto suite = EncodeUtf8(vm.NonNull(vm.ArrayElement(suites, i).ref()).text, false);
    const auto cipher = std::ranges::find_if(available, [&](const SSL_CIPHER* entry) {
      return suite == SSL_CIPHER_standard_name(entry);
    });
    if (cipher == available.end()) vm.Fail(kSslHandshake, "Unsupported cipher suite");
    const auto id = SSL_CIPHER_get_protocol_id(*cipher);
    if (id >= 0x1301 && id <= 0x1303) {
      use_tls13 = true;
    } else {
      if (!legacy.empty()) legacy += ':';
      legacy += SSL_CIPHER_get_name(*cipher);
    }
  }
  const bool tls12 = (versions & 1) && !legacy.empty();
  const bool tls13 = (versions & 2) && use_tls13;
  if ((!tls12 && !tls13) ||
      !SSL_set_min_proto_version(ssl.get(), tls12 ? TLS1_2_VERSION : TLS1_3_VERSION) ||
      !SSL_set_max_proto_version(ssl.get(), tls13 ? TLS1_3_VERSION : TLS1_2_VERSION) ||
      (tls12 && !SSL_set_strict_cipher_list(ssl.get(), legacy.c_str()))) {
    vm.Fail(kSslHandshake, "No enabled TLS protocol and cipher suite combination");
  }
  in_addr ipv4{};
  in6_addr ipv6{};
  if (host.find('\0') != host.npos) vm.Fail(kSslHandshake, "Invalid TLS server name");
  if (!host.empty() && host.front() != '[' && inet_pton(AF_INET, host.c_str(), &ipv4) != 1 &&
      inet_pton(AF_INET6, host.c_str(), &ipv6) != 1 && !SSL_set_tlsext_host_name(ssl.get(), host.c_str())) {
    vm.Fail(kSslHandshake, "Invalid TLS server name");
  }
  std::vector<uint8_t> alpn;
  for (size_t i = 0; i < vm.ArrayLength(protocols); ++i) {
    const auto name = EncodeUtf8(vm.NonNull(vm.ArrayElement(protocols, i).ref()).text, false);
    if (name.empty() || name.size() > 255 || alpn.size() + name.size() + 1 > 65535)
      vm.Fail(kSslHandshake, "Invalid ALPN protocol list");
    alpn.push_back(name.size());
    alpn.insert(alpn.end(), name.begin(), name.end());
  }
  if (!alpn.empty() && SSL_set_alpn_protos(ssl.get(), alpn.data(), alpn.size()) != 0)
    vm.Fail(kSslHandshake, "Could not set ALPN protocols");
  bssl::UniquePtr<BIO> incoming(BIO_new(BIO_s_mem()));
  bssl::UniquePtr<BIO> outgoing(BIO_new(BIO_s_mem()));
  if (!incoming || !outgoing) vm.Fail(kSslHandshake, "Could not allocate TLS buffers");
  SSL_set_bio(ssl.get(), incoming.release(), outgoing.release());
  vm.tls_clients.insert_or_assign(self, std::make_shared<TlsClient>(TlsClient{std::move(ssl)}));
  return {};
}

Value StepTls(Runtime& vm, Object* self, Values args) {
  auto* ssl = Tls(vm, self);
  ERR_clear_error();
  const auto action = args[0].i();
  if (action == 0 || action == 3) {
    const auto result = action == 0 ? SSL_do_handshake(ssl) : SSL_shutdown(ssl);
    if (result >= (action == 0 ? 1 : 0)) return Value::Int(result);
    const auto error = SSL_get_error(ssl, result);
    if (error == SSL_ERROR_WANT_READ) return Value::Int(-2);
    if (error == SSL_ERROR_WANT_WRITE) return Value::Int(-3);
    ERR_clear_error();
    vm.Fail(action == 0 ? kSslHandshake : kSslException, "BoringSSL could not complete the TLS exchange");
  }
  auto& array = vm.NonNull(args[1].ref());
  const auto offset = args[2].i();
  const auto length = args[3].i();
  if (offset < 0 || length < 0 || static_cast<uint64_t>(offset) + length > vm.ArrayLength(array))
    vm.Fail("Ljava/lang/IndexOutOfBoundsException;");
  std::array<uint8_t, 16 * 1024> buffer;
  const auto count = std::min<int>(length, buffer.size());
  if (count == 0) return Value::Int(0);
  if (action == 2 || action == 4) {
    for (int i = 0; i < count; ++i) buffer[i] = vm.ArrayElement(array, offset + i).i();
  }
  int result;
  switch (action) {
    case 1: result = SSL_read(ssl, buffer.data(), count); break;
    case 2: result = SSL_write(ssl, buffer.data(), count); break;
    case 4: result = BIO_write(SSL_get_rbio(ssl), buffer.data(), count); break;
    case 5: {
      auto* outgoing = SSL_get_wbio(ssl);
      if (BIO_ctrl_pending(outgoing) == 0) return Value::Int(0);
      result = BIO_read(outgoing, buffer.data(), count);
      break;
    }
    default: vm.Fail("Ljava/lang/IllegalArgumentException;", "Unknown TLS operation");
  }
  if (result <= 0) {
    const auto error = action <= 2 ? SSL_get_error(ssl, result) : SSL_ERROR_SSL;
    if (error == SSL_ERROR_WANT_READ) return Value::Int(-2);
    if (error == SSL_ERROR_WANT_WRITE) return Value::Int(-3);
    if (error == SSL_ERROR_ZERO_RETURN && action == 1) return Value::Int(-1);
    ERR_clear_error();
    vm.Fail(kSslException, "BoringSSL TLS record operation failed");
  }
  if (action == 1 || action == 5) {
    for (int i = 0; i < result; ++i) vm.StoreArrayElement(array, offset + i, Value::Int(static_cast<int8_t>(buffer[i])));
  }
  return Value::Int(result);
}

Value PeerCertificates(Runtime& vm, Object* self, Values) {
  const auto* chain = SSL_get0_peer_certificates(Tls(vm, self));
  if (!chain || sk_CRYPTO_BUFFER_num(chain) == 0) vm.Fail(kSslHandshake, "Peer did not present a certificate");
  RootScope roots(vm);
  auto* result = roots.Hold(vm.NewArray(vm.linker.Resolve("[[B"), sk_CRYPTO_BUFFER_num(chain)));
  for (size_t i = 0; i < result->elements.size(); ++i) {
    const auto* certificate = sk_CRYPTO_BUFFER_value(chain, i);
    result->elements[i] = MakeBytes(vm, {CRYPTO_BUFFER_data(certificate), CRYPTO_BUFFER_len(certificate)});
  }
  return Value::Ref(result);
}

Value TlsDetails(Runtime& vm, Object* self, Values) {
  auto* ssl = Tls(vm, self);
  RootScope roots(vm);
  auto* result = roots.Hold(vm.NewArray(vm.linker.Resolve("[Ljava/lang/String;"), 3));
  result->elements[0] = Value::Ref(vm.NewString(DecodeUtf8(SSL_get_version(ssl))));
  result->elements[1] = Value::Ref(vm.NewString(DecodeUtf8(SSL_CIPHER_standard_name(SSL_get_current_cipher(ssl)))));
  const uint8_t* selected = nullptr;
  unsigned size = 0;
  SSL_get0_alpn_selected(ssl, &selected, &size);
  result->elements[2] = Value::Ref(vm.NewString(size
      ? DecodeUtf8(std::string_view(reinterpret_cast<const char*>(selected), size)) : std::u16string{}));
  return Value::Ref(result);
}

Value TlsSessionId(Runtime& vm, Object* self, Values) {
  const auto* session = SSL_get_session(Tls(vm, self));
  unsigned length = 0;
  const auto* id = session ? SSL_SESSION_get_id(session, &length) : nullptr;
  return MakeBytes(vm, {id, length});
}

Value Asn1Bytes(Runtime& vm, const ASN1_STRING* bytes) {
  if (!bytes) return {};
  return MakeBytes(vm, {ASN1_STRING_get0_data(bytes), static_cast<size_t>(ASN1_STRING_length(bytes))});
}

template<class T, class Encode>
Value Encoded(Runtime& vm, T* value, Encode encode) {
  if (!value) return {};
  uint8_t* der = nullptr;
  const int length = encode(value, &der);
  bssl::UniquePtr<uint8_t> storage(der);
  if (length <= 0) vm.Fail(kProviderException, "Could not encode an X.509 field");
  return MakeBytes(vm, {der, static_cast<size_t>(length)});
}

bssl::UniquePtr<X509> Parse(std::span<const uint8_t> bytes) {
  const uint8_t* cursor = bytes.data();
  bssl::UniquePtr<X509> cert(d2i_X509(nullptr, &cursor, bytes.size()));
  if (cert && cursor != bytes.data() + bytes.size()) cert.reset();
  return cert;
}

bssl::UniquePtr<X509> ReadCertificate(Runtime& vm, Object* bytes) {
  auto certificate = Parse(ReadBytes(vm, bytes));
  if (!certificate) {
    ERR_clear_error();
    vm.Fail(kParsingException, "Invalid DER certificate");
  }
  return certificate;
}

bool CertificateMatchesHost(const X509& certificate, std::string host) {
  if (host.size() > 2 && host.front() == '[' && host.back() == ']') host = host.substr(1, host.size() - 2);
  if (host.empty() || host.find('\0') != host.npos) return false;
  in_addr ipv4{};
  in6_addr ipv6{};
  const bool ip = inet_pton(AF_INET, host.c_str(), &ipv4) == 1 || inet_pton(AF_INET6, host.c_str(), &ipv6) == 1;
  return 1 == (ip ? X509_check_ip_asc(&certificate, host.c_str(), 0)
                  : X509_check_host(&certificate, host.data(), host.size(), X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS, nullptr));
}

Value CheckTlsHost(Runtime& vm, Object*, Values args) {
  auto certificate = ReadCertificate(vm, args[0].ref());
  if (!CertificateMatchesHost(*certificate, EncodeUtf8(vm.NonNull(args[1].ref()).text, false))) {
    vm.Fail(kSslHandshake, "Peer certificate does not match the TLS endpoint");
  }
  return {};
}

Value VerifyHttpsHostname(Runtime& vm, Object*, Values args) {
  auto certificate = Parse(ReadBytes(vm, args[0].ref()));
  const bool valid = certificate && CertificateMatchesHost(*certificate, EncodeUtf8(vm.NonNull(args[1].ref()).text, false));
  if (!valid) ERR_clear_error();
  return Value::Int(valid);
}

Value EncodeChain(Runtime& vm, const STACK_OF(X509)* chain) {
  const auto count = sk_X509_num(chain);
  RootScope roots(vm);
  auto* encoded = roots.Hold(vm.NewArray(vm.linker.Resolve("[[B"), count));
  for (size_t i = 0; i < count; ++i) {
    vm.StoreArrayElement(*encoded, i, Encoded(vm, sk_X509_value(chain, i), i2d_X509));
  }
  return Value::Ref(encoded);
}

Value DecodeCertificates(Runtime& vm, Object*, Values args) {
  const auto bytes = ReadBytes(vm, args[0].ref());
  const bool permit_bundle = args[1].i();
  const bool pem = !bytes.empty() && bytes.front() == '-';
  bssl::UniquePtr<X509> certificate;
  if (pem) {
    bssl::UniquePtr<BIO> input(BIO_new_mem_buf(bytes.data(), bytes.size()));
    if (input) certificate.reset(PEM_read_bio_X509(input.get(), nullptr, nullptr, nullptr));
  } else {
    certificate = Parse(bytes);
  }
  ERR_clear_error();
  bssl::UniquePtr<STACK_OF(X509)> chain(sk_X509_new_null());
  if (!chain) vm.Fail(kProviderException, "Could not allocate certificate chain");
  if (certificate) {
    if (!sk_X509_push(chain.get(), certificate.get())) vm.Fail(kProviderException, "Could not allocate certificate chain");
    certificate.release();
  } else if (permit_bundle) {
    CBS input;
    bssl::UniquePtr<uint8_t> pem_data;
    if (pem) {
      bssl::UniquePtr<BIO> stream(BIO_new_mem_buf(bytes.data(), bytes.size()));
      uint8_t* der = nullptr;
      long length = 0;
      if (!stream || !PEM_bytes_read_bio(&der, &length, nullptr, PEM_STRING_PKCS7, stream.get(), nullptr, nullptr)) {
        ERR_clear_error();
        vm.Fail(kParsingException, "Invalid PEM certificate or PKCS#7 bundle");
      }
      pem_data.reset(der);
      CBS_init(&input, der, length);
    } else {
      CBS_init(&input, bytes.data(), bytes.size());
    }
    if (!PKCS7_get_certificates(chain.get(), &input) || CBS_len(&input) != 0) {
      ERR_clear_error();
      vm.Fail(kParsingException, "Invalid certificate or PKCS#7 bundle");
    }
  } else {
    vm.Fail(kParsingException, "Invalid X.509 certificate");
  }
  return EncodeChain(vm, chain.get());
}

const X509_STORE* SystemStore() {
  static const auto store = [] {
    bssl::UniquePtr<X509_STORE> result(X509_STORE_new());
    if (!result) return result;
    for (const auto& file : kSystemCaFiles) {
      const auto cert = Parse(std::span(kSystemCaData).subspan(file.offset, file.length));
      if (!cert || X509_STORE_add_cert(result.get(), cert.get()) != 1) {
        ERR_clear_error();
        result.reset();
        break;
      }
    }
    return result;
  }();
  return store.get();
}

void AddTrustAnchors(Runtime& vm, X509_STORE& store, const Object& certificates) {
  for (size_t i = 0; i < vm.ArrayLength(certificates); ++i) {
    const auto certificate = ReadCertificate(vm, vm.ArrayElement(certificates, i).ref());
    if (X509_STORE_add_cert(&store, certificate.get()) != 1) {
      ERR_clear_error();
      vm.Fail(kCertificateException, "Could not add a certificate trust anchor");
    }
  }
}

bool SetVerificationHost(X509_VERIFY_PARAM* parameters, std::string_view host) {
  if (host.empty()) return true;
  if (host.front() == '[' && host.back() == ']') {
    host.remove_prefix(1);
    host.remove_suffix(1);
  }
  if (host.find('\0') != host.npos) return false;
  const std::string name(host);
  in_addr ipv4{};
  in6_addr ipv6{};
  if (inet_pton(AF_INET, name.c_str(), &ipv4) == 1 || inet_pton(AF_INET6, name.c_str(), &ipv6) == 1) {
    return X509_VERIFY_PARAM_set1_ip_asc(parameters, name.c_str()) == 1;
  }
  X509_VERIFY_PARAM_set_hostflags(parameters, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
  return X509_VERIFY_PARAM_set1_host(parameters, name.data(), name.size()) == 1;
}

Value VerifyChain(Runtime& vm, Object*, Values args) {
  const auto& certificates = vm.NonNull(args[0].ref());
  const auto count = vm.ArrayLength(certificates);
  if (count == 0) vm.Fail(kCertificateException, "Empty certificate chain");

  bssl::UniquePtr<STACK_OF(X509)> intermediates(sk_X509_new_null());
  if (!intermediates) vm.Fail(kProviderException, "Could not allocate peer certificate chain");
  auto leaf = ReadCertificate(vm, vm.ArrayElement(certificates, 0).ref());
  for (size_t i = 1; i < count; ++i) {
    auto certificate = ReadCertificate(vm, vm.ArrayElement(certificates, i).ref());
    if (!sk_X509_push(intermediates.get(), certificate.get())) {
      vm.Fail(kProviderException, "Could not allocate peer certificate chain");
    }
    certificate.release();
  }

  bssl::UniquePtr<X509_STORE> custom;
  if (auto* roots = args[1].ref()) {
    custom.reset(X509_STORE_new());
    if (!custom) vm.Fail(kProviderException, "Could not allocate certificate trust store");
    AddTrustAnchors(vm, *custom, *roots);
  }

  const auto* store = custom ? custom.get() : SystemStore();
  bssl::UniquePtr<X509_STORE_CTX> verifier(X509_STORE_CTX_new());
  if (!store || !verifier ||
      X509_STORE_CTX_init(verifier.get(), const_cast<X509_STORE*>(store), leaf.get(), intermediates.get()) != 1) {
    ERR_clear_error();
    vm.Fail(kProviderException, "Could not initialize X.509 certificate validation");
  }
  auto* parameters = X509_STORE_CTX_get0_param(verifier.get());
  const bool client = args[2].i();
  const auto host = args[3].ref() ? EncodeUtf8(args[3].ref()->text, false) : std::string{};
  if (X509_STORE_CTX_set_purpose(verifier.get(), client ? X509_PURPOSE_SSL_CLIENT : X509_PURPOSE_SSL_SERVER) != 1 ||
      X509_VERIFY_PARAM_set_flags(parameters, X509_V_FLAG_PARTIAL_CHAIN) != 1 ||
      !SetVerificationHost(parameters, host)) {
    ERR_clear_error();
    vm.Fail(kCertificateException, "Invalid certificate validation parameters");
  }
  if (X509_verify_cert(verifier.get()) != 1) {
    const auto* error = X509_verify_cert_error_string(X509_STORE_CTX_get_error(verifier.get()));
    ERR_clear_error();
    vm.Fail(kCertificateException, error);
  }
  return EncodeChain(vm, X509_STORE_CTX_get0_chain(verifier.get()));
}

const ASN1_BIT_STRING* UniqueId(const X509* cert, bool issuer) {
  const ASN1_BIT_STRING* issuer_id = nullptr;
  const ASN1_BIT_STRING* subject_id = nullptr;
  X509_get0_uids(cert, &issuer_id, &subject_id);
  return issuer ? issuer_id : subject_id;
}

Value ReadCertificateBytes(Runtime& vm, Object*, Values args) {
  auto cert = ReadCertificate(vm, args[0].ref());
  switch (args[1].i()) {
    case 0: return Encoded(vm, X509_get_subject_name(cert.get()), i2d_X509_NAME);
    case 1: return Encoded(vm, X509_get_issuer_name(cert.get()), i2d_X509_NAME);
    case 2: return Encoded(vm, X509_get_X509_PUBKEY(cert.get()), i2d_X509_PUBKEY);
    case 3: {
      RootScope roots(vm);
      auto* serial = roots.Hold(Encoded(vm, X509_get0_serialNumber(cert.get()), i2d_ASN1_INTEGER).ref());
      const auto der = ReadBytes(vm, serial);
      CBS input, value;
      CBS_init(&input, der.data(), der.size());
      if (!CBS_get_asn1(&input, &value, CBS_ASN1_INTEGER)) vm.Fail(kParsingException, "Invalid certificate serial number");
      return MakeBytes(vm, {CBS_data(&value), CBS_len(&value)});
    }
    case 4: return Encoded(vm, cert.get(), i2d_X509_tbs);
    case 5: {
      const ASN1_BIT_STRING* signature = nullptr;
      X509_get0_signature(&signature, nullptr, cert.get());
      return Asn1Bytes(vm, signature);
    }
    case 6: {
      const X509_ALGOR* algorithm = nullptr;
      X509_get0_signature(nullptr, &algorithm, cert.get());
      // Extract the optional ASN.1 parameter, preserving its DER tag.
      RootScope roots(vm);
      auto* encoded = roots.Hold(Encoded(vm, algorithm, i2d_X509_ALGOR).ref());
      const auto der = ReadBytes(vm, encoded);
      CBS input, sequence, oid;
      CBS_init(&input, der.data(), der.size());
      if (!CBS_get_asn1(&input, &sequence, CBS_ASN1_SEQUENCE) ||
          !CBS_get_asn1(&sequence, &oid, CBS_ASN1_OBJECT)) {
        vm.Fail(kParsingException, "Invalid certificate signature algorithm");
      }
      return CBS_len(&sequence) == 0 ? Value{} : MakeBytes(vm, {CBS_data(&sequence), CBS_len(&sequence)});
    }
    case 7: return Asn1Bytes(vm, UniqueId(cert.get(), true));
    case 8: return Asn1Bytes(vm, UniqueId(cert.get(), false));
    default: vm.Fail("Ljava/lang/IllegalArgumentException;", "Unknown X.509 byte field");
  }
}

Value ReadCertificateNumber(Runtime& vm, Object*, Values args) {
  auto cert = ReadCertificate(vm, args[0].ref());
  const auto field = args[1].i();
  switch (field) {
    case 0:
    case 1: {
      time_t time{};
      const auto* value = field == 0 ? X509_get0_notBefore(cert.get()) : X509_get0_notAfter(cert.get());
      if (!ASN1_TIME_to_time_t(value, &time)) vm.Fail(kParsingException, "Invalid certificate validity date");
      return Value::Long(int64_t(time) * 1000);
    }
    case 2: return Value::Long(X509_get_version(cert.get()) + 1);
    case 3: {
      if (!X509_check_ca(cert.get())) return Value::Long(-1);
      const auto limit = X509_get_pathlen(cert.get());
      return Value::Long(limit < 0 ? INT_MAX : limit);
    }
    case 4: {
      const auto usage = X509_get_key_usage(cert.get());
      if (usage == UINT32_MAX) return Value::Long(-1);
      uint32_t result = 0;
      for (int i = 0; i < 8; ++i) result |= ((usage & (0x80 >> i)) != 0) << i;
      if (usage & X509v3_KU_DECIPHER_ONLY) result |= 1 << 8;
      return Value::Long(result);
    }
    case 5: return Value::Long((X509_get_extension_flags(cert.get()) & EXFLAG_CRITICAL) != 0);
    case 6:
    case 7: {
      const auto* bits = UniqueId(cert.get(), field == 6);
      if (!bits) return Value::Long(0);
      const auto size = i2c_ASN1_BIT_STRING(bits, nullptr);
      if (size <= 0) vm.Fail(kParsingException, "Invalid certificate unique ID");
      std::vector<uint8_t> encoded(size);
      auto* cursor = encoded.data();
      if (i2c_ASN1_BIT_STRING(bits, &cursor) != size || encoded.front() > 7) {
        vm.Fail(kParsingException, "Invalid certificate unique ID");
      }
      return Value::Long((size - 1) * 8 - encoded.front());
    }
    default: vm.Fail("Ljava/lang/IllegalArgumentException;", "Unknown X.509 numeric field");
  }
}

std::string Oid(const ASN1_OBJECT* object) {
  const auto length = OBJ_obj2txt(nullptr, 0, object, 1);
  if (length <= 0) return {};
  std::string text(length + 1, '\0');
  OBJ_obj2txt(text.data(), text.size(), object, 1);
  text.resize(length);
  return text;
}

Value ReadCertificateString(Runtime& vm, Object*, Values args) {
  auto cert = ReadCertificate(vm, args[0].ref());
  const auto field = args[1].i();
  if (field == 2) {
    auto* key = X509_get0_pubkey(cert.get());
    if (!key) vm.Fail(kParsingException, "Unknown certificate public key algorithm");
    const auto algorithm = EVP_PKEY_id(key);
    if (algorithm == EVP_PKEY_EC) return StringValue(vm, "EC");
    return StringValue(vm, OBJ_nid2sn(algorithm));
  }
  const X509_ALGOR* algorithm = nullptr;
  X509_get0_signature(nullptr, &algorithm, cert.get());
  const ASN1_OBJECT* oid = nullptr;
  X509_ALGOR_get0(&oid, nullptr, nullptr, algorithm);
  if (field == 0) {
    const auto* name = OBJ_nid2sn(X509_get_signature_nid(cert.get()));
    if (name) return StringValue(vm, name);
  }
  return StringValue(vm, Oid(oid));
}

Value Extensions(Runtime& vm, Object*, Values args) {
  auto cert = ReadCertificate(vm, args[0].ref());
  const auto field = args[1].i();
  std::vector<std::string> oids;
  if (field == 0) {
    int status = -1;
    bssl::UniquePtr<EXTENDED_KEY_USAGE> usage(static_cast<EXTENDED_KEY_USAGE*>(
        X509_get_ext_d2i(cert.get(), NID_ext_key_usage, &status, nullptr)));
    if (!usage && status == -1) return {};
    if (!usage) vm.Fail(kParsingException, "Invalid certificate extended key usage");
    for (size_t i = 0; i < sk_ASN1_OBJECT_num(usage.get()); ++i) {
      oids.push_back(Oid(sk_ASN1_OBJECT_value(usage.get(), i)));
    }
  } else {
    const auto count = X509_get_ext_count(cert.get());
    if (count == 0) return {};
    for (int i = 0; i < count; ++i) {
      auto* extension = X509_get_ext(cert.get(), i);
      if ((X509_EXTENSION_get_critical(extension) != 0) == (field == 1)) {
        oids.push_back(Oid(X509_EXTENSION_get_object(extension)));
      }
    }
  }
  RootScope roots(vm);
  auto* result = roots.Hold(vm.NewArray(vm.linker.Resolve("[Ljava/lang/String;"), oids.size()));
  for (size_t i = 0; i < oids.size(); ++i) vm.StoreArrayElement(*result, i, StringValue(vm, oids[i]));
  return Value::Ref(result);
}

Value ExtensionValue(Runtime& vm, Object*, Values args) {
  auto cert = ReadCertificate(vm, args[0].ref());
  const auto text = EncodeUtf8(vm.NonNull(args[1].ref()).text, false);
  bssl::UniquePtr<ASN1_OBJECT> oid(OBJ_txt2obj(text.c_str(), 1));
  if (!oid) {
    ERR_clear_error();
    return {};
  }
  const int index = X509_get_ext_by_OBJ(cert.get(), oid.get(), -1);
  if (index < 0) return {};
  return Encoded(vm, X509_EXTENSION_get_data(X509_get_ext(cert.get(), index)), i2d_ASN1_OCTET_STRING);
}

Value AlternativeName(Runtime& vm, const GENERAL_NAME& name) {
  const auto* text = name.d.ia5;
  switch (name.type) {
    case GEN_EMAIL:
    case GEN_DNS:
    case GEN_URI:
      return StringValue(vm, std::string_view(reinterpret_cast<const char*>(ASN1_STRING_get0_data(text)),
                                              ASN1_STRING_length(text)));
    case GEN_DIRNAME: {
      bssl::UniquePtr<BIO> output(BIO_new(BIO_s_mem()));
      if (!output || X509_NAME_print_ex(output.get(), name.d.directoryName, 0, XN_FLAG_RFC2253) < 0) {
        vm.Fail(kParsingException, "Invalid certificate directory name");
      }
      const uint8_t* bytes = nullptr;
      size_t size = 0;
      BIO_mem_contents(output.get(), &bytes, &size);
      return StringValue(vm, std::string_view(reinterpret_cast<const char*>(bytes), size));
    }
    case GEN_IPADD: {
      const auto width = ASN1_STRING_length(name.d.iPAddress);
      char address[INET6_ADDRSTRLEN];
      if ((width != 4 && width != 16) ||
          !inet_ntop(width == 4 ? AF_INET : AF_INET6, ASN1_STRING_get0_data(name.d.iPAddress), address, sizeof(address))) {
        vm.Fail(kParsingException, "Invalid certificate IP address");
      }
      return StringValue(vm, address);
    }
    case GEN_RID: return StringValue(vm, Oid(name.d.registeredID));
    default: return Encoded(vm, &name, i2d_GENERAL_NAME);
  }
}

Value AlternativeNames(Runtime& vm, Object*, Values args) {
  auto cert = ReadCertificate(vm, args[0].ref());
  int status = -1;
  const auto nid = args[1].i() ? NID_issuer_alt_name : NID_subject_alt_name;
  bssl::UniquePtr<GENERAL_NAMES> names(static_cast<GENERAL_NAMES*>(X509_get_ext_d2i(cert.get(), nid, &status, nullptr)));
  if (!names && status == -1) return {};
  if (!names) vm.Fail(kParsingException, "Invalid certificate alternative name");
  RootScope roots(vm);
  const auto count = sk_GENERAL_NAME_num(names.get());
  auto* result = roots.Hold(vm.NewArray(vm.linker.Resolve("[[Ljava/lang/Object;"), count));
  auto& integer = vm.linker.Resolve("Ljava/lang/Integer;");
  auto& box = vm.linker.FindMethod(integer, "valueOf", "(I)Ljava/lang/Integer;", true);
  for (size_t i = 0; i < count; ++i) {
    const auto& name = *sk_GENERAL_NAME_value(names.get(), i);
    auto* entry = vm.NewArray(vm.linker.Resolve("[Ljava/lang/Object;"), 2);
    vm.StoreArrayElement(*result, i, Value::Ref(entry));
    const Value type = Value::Int(name.type);
    vm.StoreArrayElement(*entry, 0, vm.Invoke(box, nullptr, {&type, 1}));
    vm.StoreArrayElement(*entry, 1, AlternativeName(vm, name));
  }
  return Value::Ref(result);
}

Value VerifySignature(Runtime& vm, Object*, Values args) {
  auto certificate = ReadCertificate(vm, args[0].ref());
  const auto bytes = ReadBytes(vm, args[1].ref());
  CBS input;
  CBS_init(&input, bytes.data(), bytes.size());
  bssl::UniquePtr<EVP_PKEY> key(EVP_parse_public_key(&input));
  if (!key || CBS_len(&input) != 0) {
    ERR_clear_error();
    vm.Fail("Ljava/security/InvalidKeyException;", "Invalid encoded public key");
  }
  if (X509_verify(certificate.get(), key.get()) != 1) {
    ERR_clear_error();
    vm.Fail("Ljava/security/SignatureException;", "Certificate signature did not verify");
  }
  return {};
}

}  // namespace

void MountSystemCaFiles(Runtime& vm) {
  for (const auto directory : {"/system/etc/security/cacerts", "/apex/com.android.conscrypt/cacerts"}) {
    for (const auto& file : kSystemCaFiles) {
      MountReadOnlyGuestFile(vm, std::string(directory) + '/' + file.name,
                             std::span(kSystemCaData).subspan(file.offset, file.length));
    }
    vm.read_only_paths.emplace(directory);
  }
}

void InstallCertificates(Runtime& vm) {
  auto& linker = vm.linker;
  constexpr auto provider = "Ljava/security/EmbeddedTlsProvider;";
  constexpr auto cert = "Ljava/security/EmbeddedX509Certificate;";
  linker.AddBootNative(provider, "decodeCertificates", "([BZ)[[B", DecodeCertificates);
  linker.AddBootNative(provider, "verifyChain", "([[B[[BZLjava/lang/String;)[[B", VerifyChain);
  linker.AddBootNative("Ljava/security/EmbeddedAesGcm;", "crypt", "([B[B[B[BIZ)[B", AesGcm);
  linker.AddBootNative("Ljavax/net/ssl/HttpsURLConnection;", "verifyCertificateName", "([BLjava/lang/String;)Z",
                       VerifyHttpsHostname);
  linker.AddBootNative(cert, "readBytes", "([BI)[B", ReadCertificateBytes);
  linker.AddBootNative(cert, "readNumber", "([BI)J", ReadCertificateNumber);
  linker.AddBootNative(cert, "readString", "([BI)Ljava/lang/String;", ReadCertificateString);
  linker.AddBootNative(cert, "extensions", "([BI)[Ljava/lang/String;", Extensions);
  linker.AddBootNative(cert, "extensionValue", "([BLjava/lang/String;)[B", ExtensionValue);
  linker.AddBootNative(cert, "alternativeNames", "([BZ)[[Ljava/lang/Object;", AlternativeNames);
  linker.AddBootNative(cert, "verifySignature", "([B[B)V", VerifySignature);
  constexpr auto socket = "Ljava/security/EmbeddedSslContext$ClientSocket;";
  linker.AddBootNative(socket, "supportedCiphers", "()[Ljava/lang/String;", SupportedCipherSuites);
  linker.AddBootNative(socket, "begin", "(Ljava/lang/String;I[Ljava/lang/String;[Ljava/lang/String;)V", BeginTls);
  linker.AddBootNative(socket, "step", "(I[BII)I", StepTls);
  linker.AddBootNative(socket, "certificates", "()[[B", PeerCertificates);
  linker.AddBootNative(socket, "details", "()[Ljava/lang/String;", TlsDetails);
  linker.AddBootNative(socket, "sessionId", "()[B", TlsSessionId);
  linker.AddBootNative(socket, "checkHost", "([BLjava/lang/String;)V", CheckTlsHost);
  linker.AddBootNative(socket, "dispose", "()V", [](Runtime& vm, Object* self, Values) {
    vm.tls_clients.erase(self);
    return Value{};
  });
}

}  // namespace wa::interp
