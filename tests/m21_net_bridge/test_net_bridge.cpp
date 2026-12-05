#include "wasmandroid/softmmu_linker.h"
#include "../../runtime/linker_ffi/bionic_internal.h"

#include <array>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <span>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <emscripten.h>

namespace {

using Mmu = std::unique_ptr<wa_softmmu_t, decltype(&wa_softmmu_destroy)>;
using Dbt = std::unique_ptr<wa_dbt_t, decltype(&wa_dbt_destroy)>;
constexpr uint64_t kGuestScratch = 0x30000000;
constexpr size_t kScratchBytes = 64 * 1024;
Mmu mmu(nullptr, wa_softmmu_destroy);
Dbt dbt(nullptr, wa_dbt_destroy);
std::span<const uint8_t> guest_elf;

int64_t ReadElf(void*, uint32_t file, void* data, size_t size, uint64_t offset) {
    if (file != 1 || offset > guest_elf.size() || size > guest_elf.size() - offset) return WA_ERR_FAULT;
    std::memcpy(data, guest_elf.data() + offset, size);
    return size;
}

int Call(const char* symbol, std::initializer_list<uint64_t> args) {
    uint64_t pc = 0, value = 0;
    int status = wa_dbt_find_symbol(dbt.get(), symbol, &pc);
    if (status == WA_OK) status = wa_dbt_call(dbt.get(), pc, args.begin(), args.size(), &value);
    if (status == WA_OK) return static_cast<int32_t>(value);
    std::fprintf(stderr, "%s failed in DBT (%d)\n", symbol, status);
    return -10000 + status;
}

int SocketCall(std::string_view symbol, std::initializer_list<uint64_t> args) {
    using namespace wa::dbt;
    const std::array needed{std::string_view("libc.so")};
    uint64_t entry = 0, result = 0;
    if (ResolveImport(*dbt, MakeImportScope(*dbt, needed), symbol, entry) &&
        wa_dbt_call(dbt.get(), entry, args.begin(), args.size(), &result) == WA_OK)
        return static_cast<int32_t>(result);
    std::fprintf(stderr, "UDP test could not call %.*s\n", int(symbol.size()), symbol.data());
    return -10000;
}

template <class T> bool Store(uint64_t address, const T& value) {
    return wa_softmmu_write(mmu.get(), address, &value, sizeof(value)) == WA_OK;
}

template <class T> T Load(uint64_t address) {
    T value{};
    wa_softmmu_read(mmu.get(), address, &value, sizeof(value));
    return value;
}

int TestDatagrams() {
#define UDP_CHECK(expression) do { if (!(expression)) return __LINE__; } while (false)
    constexpr auto local = kGuestScratch + 0x100, source = local + 0x40, address_size = local + 0x80;
    constexpr auto bytes = kGuestScratch + 0x200, received = bytes + 0x10, option = bytes + 0x20;
    constexpr auto pollfd = kGuestScratch + 0x400, iov = pollfd + 0x80, messages = iov + 0x80;
    constexpr auto readset = kGuestScratch + 0x800;
    struct PollFd { int32_t fd; int16_t events, returned; };
    struct IoVec { uint64_t base, size; };
    struct Message {
        uint64_t name;
        uint32_t name_size, pad;
        uint64_t iov, iov_count, control, control_size;
        int32_t flags;
        uint32_t padding, received, stride_padding;
    };
    static_assert(sizeof(Message) == 64);
    for (const int family : {2, 10}) {
        const int a = SocketCall("socket", {uint64_t(family), 2, 0});
        const int b = SocketCall("socket", {uint64_t(family), 2, 17});
        UDP_CHECK(a >= 0 && b >= 0);
        const uint64_t receiver = a, sender = b;
        UDP_CHECK(Store(option, int32_t{1}) && SocketCall("setsockopt", {receiver, 1, 2, option, 4}) == 0);
        UDP_CHECK(Store(address_size, uint32_t{4}) && SocketCall("getsockopt", {receiver, 1, 3, option, address_size}) == 0);
        UDP_CHECK(Load<int32_t>(option) == 2);
        UDP_CHECK(Store(option, int32_t{8192}) && SocketCall("setsockopt", {receiver, 1, 8, option, 4}) == 0);
        UDP_CHECK(SocketCall("getsockopt", {receiver, 1, 8, option, address_size}) == 0 && Load<int32_t>(option) == 8192);
        UDP_CHECK(Store(option, int32_t{8192}) && SocketCall("setsockopt", {sender, 1, 7, option, 4}) == 0);

        sockaddr_in6 loop6{.sin6_family = AF_INET6, .sin6_addr = IN6ADDR_LOOPBACK_INIT};
        sockaddr_in loop4{.sin_family = AF_INET, .sin_addr = {htonl(INADDR_LOOPBACK)}};
        const uint32_t length = family == 2 ? sizeof(loop4) : sizeof(loop6);
        UDP_CHECK((family == 2 ? Store(local, loop4) : Store(local, loop6)) && Store(address_size, length));
        UDP_CHECK(SocketCall("bind", {receiver, local, length}) == 0);
        UDP_CHECK(SocketCall("getsockname", {receiver, local, address_size}) == 0);
        UDP_CHECK(Load<uint32_t>(address_size) == length && Load<uint16_t>(local + 2) != 0);
        UDP_CHECK(SocketCall("getpeername", {sender, source, address_size}) == -1);

        const std::array<uint8_t, 5> payload{0, 1, 255, 3, 4};
        UDP_CHECK(Store(bytes, payload) && Store(pollfd, PollFd{int32_t(sender), 4, 0}));
        UDP_CHECK(SocketCall("poll", {pollfd, 1, 0}) == 1 && (Load<PollFd>(pollfd).returned & 4));
        UDP_CHECK(SocketCall("sendto", {sender, bytes, 5, 0x40, local, length}) == 5);
        UDP_CHECK(SocketCall("sendto", {sender, bytes, 0, 0, local, length}) == 0);
        UDP_CHECK(Store(address_size, length) && SocketCall("getsockname", {sender, source, address_size}) == 0);
        const auto source_port = Load<uint16_t>(source + 2);
        UDP_CHECK(source_port != 0 && Store(pollfd, PollFd{int32_t(receiver), 1, 0}));
        UDP_CHECK(SocketCall("poll", {pollfd, 1, 3000}) == 1 && (Load<PollFd>(pollfd).returned & 1));
        std::array<uint64_t, 16> readers{};
        UDP_CHECK(receiver < readers.size() * 64);
        readers[receiver / 64] = uint64_t{1} << (receiver % 64);
        UDP_CHECK(Store(readset, readers) && Store(option, std::array<int64_t, 2>{2, 0}));
        UDP_CHECK(SocketCall("select", {receiver + 1, readset, 0, 0, option}) == 1);
        UDP_CHECK(Load<decltype(readers)>(readset) == readers);
        UDP_CHECK(SocketCall("recvfrom", {receiver, received, 1, 0x62, source, address_size}) == 5);
        UDP_CHECK(Load<uint16_t>(source + 2) == source_port && Load<uint32_t>(address_size) == length);
        if (family == 2) UDP_CHECK(Load<sockaddr_in>(source).sin_addr.s_addr == loop4.sin_addr.s_addr);
        else {
            const auto actual = Load<sockaddr_in6>(source);
            UDP_CHECK(!std::memcmp(&actual.sin6_addr, &loop6.sin6_addr, sizeof(loop6.sin6_addr)));
        }
        UDP_CHECK(SocketCall("recv", {receiver, received, 2, 0}) == 2 && Load<uint16_t>(received) == 0x100);
        UDP_CHECK(SocketCall("poll", {pollfd, 1, 3000}) == 1);
        UDP_CHECK(SocketCall("recvfrom", {receiver, received, 0, 0, source, address_size}) == 0);
        UDP_CHECK(Load<uint16_t>(source + 2) == source_port);
        UDP_CHECK(SocketCall("recv", {receiver, received, 1, 0x40}) == -1);

        UDP_CHECK(SocketCall("connect", {sender, local, length}) == 0);
        UDP_CHECK(SocketCall("getpeername", {sender, source, address_size}) == 0);
        UDP_CHECK(Load<uint16_t>(source + 2) == Load<uint16_t>(local + 2));
        UDP_CHECK(SocketCall("send", {sender, bytes, 1, 0}) == 1);
        UDP_CHECK(SocketCall("recv", {receiver, received, 5, 0}) == 1);

        UDP_CHECK(Store(iov, std::array{IoVec{bytes, 2}, IoVec{bytes + 2, 3}}));
        const Message message{.name = local, .name_size = length, .iov = iov, .iov_count = 2};
        UDP_CHECK(Store(messages, std::array{message, message}));
        UDP_CHECK(SocketCall("sendmmsg", {sender, messages, 2, 0}) == 2);
        UDP_CHECK(Load<Message>(messages).received == 5 && Load<Message>(messages + sizeof(Message)).received == 5);
        UDP_CHECK(Store(iov, std::array{IoVec{received, 1}, IoVec{received + 1, 2}}));
        const Message incoming{.name = source, .name_size = length, .iov = iov, .iov_count = 2};
        UDP_CHECK(Store(messages, std::array{incoming, incoming}));
        const int batch = SocketCall("recvmmsg", {receiver, messages, 2, 0x20, 0});
        UDP_CHECK(batch >= 1 && batch <= 2);
        if (batch == 1) UDP_CHECK(SocketCall("recvmmsg", {receiver, messages + sizeof(Message), 1, 0x20, 0}) == 1);
        UDP_CHECK(Load<Message>(messages).received == 5 && (Load<Message>(messages).flags & 0x20));
        UDP_CHECK(Load<Message>(messages + sizeof(Message)).received == 5 && Load<uint16_t>(source + 2) == source_port);
        UDP_CHECK(Load<uint8_t>(received + 2) == 255);

        UDP_CHECK(Store(iov, std::array{IoVec{bytes, 2}, IoVec{bytes + 2, 3}}) && Store(messages, message));
        UDP_CHECK(SocketCall("sendmsg", {sender, messages, 0}) == 5);
        UDP_CHECK(Store(iov, std::array{IoVec{received, 1}, IoVec{received + 1, 2}}) && Store(messages, incoming));
        UDP_CHECK(SocketCall("recvmsg", {receiver, messages, 0}) == 3 && (Load<Message>(messages).flags & 0x20));

        UDP_CHECK(Store(option, std::array<int64_t, 2>{0, 25'000}));
        UDP_CHECK(SocketCall("setsockopt", {receiver, 1, 20, option, 16}) == 0);
        const auto start = wa::dbt::Clock::now();
        UDP_CHECK(SocketCall("recv", {receiver, received, 1, 0}) == -1);
        UDP_CHECK(wa::dbt::Clock::now() - start >= std::chrono::milliseconds(15));
        // A wildcard-bound socket must report the source of the route,
        // including when an IPv6 descriptor connects to an IPv4 address.
        const sockaddr_in alternate{.sin_family = AF_INET, .sin_port = Load<uint16_t>(local + 2),
                                    .sin_addr = {htonl(0x7f000002)}};
        UDP_CHECK(Store(local, alternate) && SocketCall("connect", {sender, local, sizeof(alternate)}) == 0);
        UDP_CHECK(Store(address_size, length) && SocketCall("getsockname", {sender, source, address_size}) == 0);
        UDP_CHECK(Load<uint32_t>(address_size) == length && Load<uint16_t>(source + 2) == source_port);
        if (family == 2) {
            UDP_CHECK(Load<sockaddr_in>(source).sin_addr.s_addr == loop4.sin_addr.s_addr);
        } else {
            in6_addr mapped{};
            UDP_CHECK(inet_pton(AF_INET6, "::ffff:127.0.0.1", &mapped) == 1);
            const auto actual = Load<sockaddr_in6>(source);
            UDP_CHECK(!std::memcmp(&actual.sin6_addr, &mapped, sizeof(mapped)));
        }
        UDP_CHECK(SocketCall("close", {sender}) == 0 && SocketCall("close", {receiver}) == 0);
    }
    return 0;
#undef UDP_CHECK
}

bool TestFirstReactorWait() {
    using namespace wa::dbt;
    uint64_t routine = 0;
    if (wa_dbt_find_symbol(dbt.get(), "wa_guest_return_argument", &routine) != WA_OK) return false;
    auto& state = *dbt->bionic;
    const std::array ids{state.next_thread++, state.next_thread++, state.next_thread++, state.next_thread++};
    for (const auto id : ids) {
        auto& worker = state.threads[id];
        worker.id = id;
        if (StartThread(*dbt, worker, routine, id) != WA_OK) return false;
    }
    auto& reactor = state.threads.at(ids[0]);
    auto& playback = state.threads.at(ids[1]);
    auto& relay = state.threads.at(ids[2]);
    auto& producer = state.threads.at(ids[3]);
    const auto epoll = wa_kern_fd_table_epoll_create(state.fds.get(), 0);
    if (epoll < 0) return false;
    reactor.fd_wait = wa::fd::get(state.fds.get(), epoll);
    reactor.epoll_wait_set = reactor.fd_wait;
    reactor.fd_epoch = reactor.fd_wait->epoch.load();
    reactor.wait = {WaitKind::Epoll, reinterpret_cast<uintptr_t>(reactor.fd_wait.get())};
    playback.audio_queue_worker = true;
    {
        ScopedCurrentThread current(*dbt, reactor);
        NoteWorkerWake(*dbt, playback);
        NoteWorkerWake(*dbt, relay);
    }
    {
        ScopedCurrentThread current(*dbt, relay);
        NoteWorkerWake(*dbt, producer);
    }

    // The reactor has already posted work and parked when the first waiter
    // arrives. There is no producer history for this condition yet.
    NoteBrowserSocketRead(*dbt);
    const auto deadline = Clock::now() + std::chrono::milliseconds(1200);
    state.main.resumable = true;
    dbt->defer_callbacks = true;
    bool parked = false;
    try {
        Park(*dbt, WaitKind::Cond, kGuestScratch, deadline);
    } catch (const GuestFault& fault) {
        parked = fault.status == kThreadParked;
    }
    dbt->defer_callbacks = false;
    const bool promoted = parked && state.main.wait.reactor_condition && !state.main.wait.wake_dependency &&
        relay.notification_deadline == deadline && producer.notification_deadline == deadline &&
        playback.notification_deadline == kNoDeadline;
    const bool serviced = promoted && RunReadyWorker(*dbt, WorkerSelection::Deadline) &&
        RunReadyWorker(*dbt, WorkerSelection::Deadline) && relay.exited && producer.exited && !playback.exited;
    state.main.wait = {};
    state.main.resumable = false;
    for (const auto id : ids) {
        auto& worker = state.threads.at(id);
        if (!worker.exited) ReleaseThread(*dbt, worker);
        state.threads.erase(id);
    }
    return wa_kern_fd_table_close(state.fds.get(), epoll) == WA_OK && serviced;
}

} // namespace

extern "C" {

EMSCRIPTEN_KEEPALIVE int wa_m21_net_load(const uint8_t* elf, size_t size) {
    dbt.reset();
    guest_elf = {elf, size};
    mmu.reset(wa_softmmu_create(ReadElf, nullptr));
    if (!mmu) return WA_ERR_NOMEM;
    dbt.reset(wa_dbt_create(WA_ARCH_ARM64, mmu.get()));
    if (!dbt) return WA_ERR_NOMEM;
    const int status = wa_softmmu_map_anon(mmu.get(), kGuestScratch, kScratchBytes, WA_PROT_READ | WA_PROT_WRITE);
    if (status != WA_OK) return status;
    uint64_t base = 0;
    return wa_dbt_load_elf(dbt.get(), 1, elf, size, 0x12000000, &base);
}

EMSCRIPTEN_KEEPALIVE int wa_m21_net_http(uint32_t port, uint32_t unused_port) {
    const int status = Call("wa_guest_http", {port, unused_port});
    if (status) return status;
    if (!TestFirstReactorWait()) {
        std::fprintf(stderr, "The first reactor wait did not prioritize its notified workers\n");
        return WA_ERR_INTERNAL;
    }
    const int udp = TestDatagrams();
    if (udp) std::fprintf(stderr, "Guest UDP check failed at line %d\n", udp);
    return udp;
}

EMSCRIPTEN_KEEPALIVE int wa_m21_net_open(uint32_t port) { return Call("wa_guest_open", {port}); }

EMSCRIPTEN_KEEPALIVE int wa_m21_net_dns(const char* name, size_t length, uint8_t* ipv4) {
    if (!length || length > 256 || name[length - 1] ||
        wa_softmmu_write(mmu.get(), kGuestScratch, name, length) != WA_OK) return WA_ERR_FAULT;
    const uint64_t address = kGuestScratch + 256;
    const int status = Call("wa_guest_dns", {kGuestScratch, address});
    if (status == 0 && wa_softmmu_read(mmu.get(), address, ipv4, 4) != WA_OK) return WA_ERR_FAULT;
    return status;
}

EMSCRIPTEN_KEEPALIVE int wa_m21_net_send(uint32_t fd, const void* data, size_t size) {
    if (size > kScratchBytes || wa_softmmu_write(mmu.get(), kGuestScratch, data, size) != WA_OK) return -10000;
    return Call("wa_guest_send", {fd, kGuestScratch, size});
}

EMSCRIPTEN_KEEPALIVE int wa_m21_net_recv(uint32_t fd, void* data, size_t size) {
    if (size > kScratchBytes) return -10000;
    const int received = Call("wa_guest_recv", {fd, kGuestScratch, size});
    if (received > 0 && wa_softmmu_read(mmu.get(), kGuestScratch, data, received) != WA_OK) return -10000;
    return received;
}

EMSCRIPTEN_KEEPALIVE int wa_m21_net_close(uint32_t fd) { return Call("wa_guest_close", {fd}); }

EMSCRIPTEN_KEEPALIVE void wa_m21_net_destroy() {
    dbt.reset();
    mmu.reset();
    guest_elf = {};
}

}
