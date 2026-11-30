#include "art_interp.h"
#include "jni_bridge.h"
#include "runtime_internal.h"
#include "../../runtime/linker_ffi/bionic_internal.h"

#include <arpa/inet.h>
#include <array>
#include <fstream>
#include <iostream>
#include <iterator>
#include <poll.h>
#include <stdexcept>
#include <string_view>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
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
