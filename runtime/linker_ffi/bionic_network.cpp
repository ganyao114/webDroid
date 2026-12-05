#include "bionic_internal.h"

#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <charconv>
#include <deque>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/uio.h>
#include <unistd.h>

#ifdef __EMSCRIPTEN__
#include "native_workers.h"

#include <emscripten.h>
#endif

namespace wa::dbt {
namespace {

constexpr size_t kPacketLimit = INT32_MAX & ~(WA_PAGE_SIZE - 1u);

#ifdef __EMSCRIPTEN__
EM_JS_DEPS(wa_bionic_net_bridge, "$FS,$UTF8ToString");

EM_JS(int, BrowserNetworkAvailable, (), { return Module['waNetBridge'] ? 1 : 0; });
EM_JS(int, BrowserNetworkConnected, (), { return Module['waNetBridge']?.connected ? 1 : 0; });
EM_JS(int, BrowserNetworkIsClosed, (), { return Module['waNetBridge']?.closed ? 1 : 0; });

EM_JS(int32_t, LoadClientSignal, (), { return Module['waNetBridge'].clientSignal(); });

EM_JS(void, WaitOnClientSignal, (int32_t observed, double milliseconds), {
    Module['waNetBridge'].waitForClientSignal(observed, milliseconds);
});

// The foreground loader supplies a suspending import when JSPI is available.
EM_JS(void, WaitOnClientSignalAsync, (int32_t observed, double milliseconds,
                                     const uint32_t* foreground, uint32_t foreground_observed), {});

// The foreground worker replaces just this import with a suspending function.
EM_JS(void, YieldForegroundToBrowser, (), {});
constexpr auto kBrowserTurn = std::chrono::milliseconds(8);
thread_local Deadline yield_to_browser_at = kNoDeadline;

EM_JS(int, AttachBrowserSocket, (int fd, int family, const int* errors, int nonblock,
                                  int fionread, int fionbio, int listener), {
    const start = errors >>> 2;
    return Module['waNetBridge'].attach(FS.getStream(fd), family, {
        nonblocking: nonblock, fionread, fionbio, words: () => HEAP32,
        error: code => new FS.ErrnoError(HEAP32[start + code] || HEAP32[start + 5]),
    }, listener < 0 ? undefined : FS.getStream(listener).waNetSocket);
});

EM_JS(int, IsBrowserSocket, (int fd), { return FS.getStream(fd)?.waNetSocket ? 1 : 0; });

EM_JS(void, SetBrowserFdNotifier, (int fd, void* context, int enable), {
    FS.getStream(fd)?.waNetSocket?.setKernelNotifier(context, enable
        ? (events, pulses, local) => Module['_wa_bionic_browser_socket_ready'](context, events, pulses, local)
        : undefined);
});

EM_JS(void, PumpBrowserReadiness, (), { Module['waNetBridge']?.pump(); });

EM_JS(int, BrowserSetAddress, (int fd, int family, const char* host, int port, int bind), {
    const file = FS.getStream(fd);
    if (bind) return file.waNetSocket.bind(family, UTF8ToString(host), port);
    return file.waNetSocket.connect(family, UTF8ToString(host), port);
});

EM_JS(int, BrowserListen, (int fd, int backlog), { return FS.getStream(fd).waNetSocket.listen(backlog); });

EM_JS(int, BrowserSend, (int fd, const void* data, size_t size, unsigned flags, int nonblock), {
    const file = FS.getStream(fd);
    const start = data >>> 0;
    return file.waNetSocket.send(HEAPU8.subarray(start, start + (size >>> 0)), flags,
                                 Boolean(file.flags & nonblock), true);
});

EM_JS(int, BrowserReceive, (int fd, void* data, size_t size, unsigned flags, int nonblock), {
    const file = FS.getStream(fd);
    const start = data >>> 0;
    const socket = file.waNetSocket;
    return socket.receive(HEAPU8.subarray(start, start + (size >>> 0)), flags,
                          Boolean(file.flags & nonblock), true);
});

EM_JS(int, BrowserEndpoint, (int fd, int peer, char* host, size_t capacity, int* family), {
    const socket = FS.getStream(fd).waNetSocket;
    socket.bridge.pump();
    const address = peer ? socket.peer : socket.local;
    if (!address) return -107; // Bionic ENOTCONN.
    if (address.host.length >= (capacity >>> 0)) return -22;
    const start = host >>> 0;
    for (let i = 0; i < address.host.length; ++i) HEAPU8[start + i] = address.host.charCodeAt(i);
    HEAPU8[start + address.host.length] = 0;
    HEAP32[family >>> 2] = socket.family;
    return address.port;
});

EM_JS(int, JsBrowserShutdown, (int fd, int how), { return FS.getStream(fd).waNetSocket.shutdown(how); });

EM_JS(int, JsBrowserOption, (int fd, int set, int level, int option, int32_t* values, int count), {
    const socket = FS.getStream(fd).waNetSocket;
    const data = HEAP32.subarray(values >>> 2, (values >>> 2) + count);
    const result = socket.option(level, option, set ? Array.from(data) : undefined);
    if (typeof result === 'number') return result;
    data.set(result);
    return 0;
});

EM_JS(int, JsBrowserTimeout, (int fd, int set, int index, double* values), {
    const data = HEAPF64.subarray(values >>> 3, (values >>> 3) + 2);
    const result = FS.getStream(fd).waNetSocket.timeout(index, set ? Array.from(data) : undefined);
    if (typeof result === 'number') return result;
    data.set(result);
    return 0;
});

EM_JS(int, BrowserResolve, (const char* host, int port, int family, char* output, size_t length), {
    const start = output >>> 0;
    return Module['waNetBridge'].resolve(UTF8ToString(host), port, family,
                                        HEAPU8.subarray(start, start + (length >>> 0)));
});

int BrowserResult(int result) {
    if (result >= 0) return result;
    errno = HostErrno(-result);
    return -1;
}

const auto kBrowserErrors = [] {
    std::array<int, 134> errors{};
    for (size_t i = 1; i < errors.size(); ++i) errors[i] = HostErrno(i);
    return errors;
}();
#endif

// ConnectivityManager exposes this same hosted network to Java and NDK clients.
constexpr uint32_t kHostedNetworkId = 100;
constexpr uint64_t kHostedNetworkHandle = (uint64_t{kHostedNetworkId} << 32) | UINT64_C(0xcafed00d);

bool SupportedNetwork(uint64_t handle) {
    return !handle || ((handle & ~(UINT64_C(1) << 63)) == kHostedNetworkHandle && HostedNetworkAvailable());
}

int HostFamily(int family) {
    switch (family) {
    case 0:
        return AF_UNSPEC;
    case 1:
        return AF_UNIX;
    case 2:
        return AF_INET;
    case 10:
        return AF_INET6;
    default:
        return -1;
    }
}

int GuestFamily(int family) {
    if (family == AF_INET6)
        return 10;
    if (family == AF_INET)
        return 2;
    if (family == AF_UNIX)
        return 1;
    return 0;
}

int HostType(uint64_t type) {
    switch (type & 0xf) {
    case 0:
        return 0;
    case 1:
        return SOCK_STREAM;
    case 2:
        return SOCK_DGRAM;
    case 3:
        return SOCK_RAW;
    case 5:
        return SOCK_SEQPACKET;
    default:
        return -1;
    }
}

int GuestType(int type) {
    if (type == SOCK_STREAM)
        return 1;
    if (type == SOCK_DGRAM)
        return 2;
    if (type == SOCK_RAW)
        return 3;
    if (type == SOCK_SEQPACKET)
        return 5;
    return 0;
}

void SocketFlags(int fd, unsigned flags) {
    if (fd < 0)
        return;
    if (flags & 0x80000)
        fcntl(fd, F_SETFD, FD_CLOEXEC);
    if (flags & 0x800)
        fcntl(fd, F_SETFL, O_NONBLOCK);
#if defined(__APPLE__)
    const int enabled = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled));
#endif
}

#ifdef __EMSCRIPTEN__
int OpenBrowserSocket(int family, unsigned flags, int listener = -1) {
    // SOCKFS allocates the fd and inode. The bridge supplies its stream operations.
    const auto fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd < 0) return -1;
    SocketFlags(fd, flags);
    const int result = AttachBrowserSocket(fd, GuestFamily(family), kBrowserErrors.data(),
                                           O_NONBLOCK, FIONREAD, FIONBIO, listener);
    if (result >= 0) return fd;
    close(fd);
    return BrowserResult(result);
}
#endif

int MessageFlags(unsigned flags) {
    int result = 0;
    if (flags & 1)
        result |= MSG_OOB;
    if (flags & 2)
        result |= MSG_PEEK;
    if (flags & 4)
        result |= MSG_DONTROUTE;
    if (flags & 0x20)
        result |= MSG_TRUNC;
    if (flags & 0x40)
        result |= MSG_DONTWAIT;
    if (flags & 0x80)
        result |= MSG_EOR;
    if (flags & 0x100)
        result |= MSG_WAITALL;
#ifdef MSG_NOSIGNAL
    if (flags & 0x4000)
        result |= MSG_NOSIGNAL;
#endif
    return result;
}

struct Address {
    sockaddr_storage value{};
    socklen_t size = 0;
    sockaddr* data() { return reinterpret_cast<sockaddr*>(&value); }
    const sockaddr* data() const { return reinterpret_cast<const sockaddr*>(&value); }

    bool Read(GuestMemory mem, uint64_t address, uint64_t length) {
        if (length < 2 || length > sizeof(value)) {
            errno = EINVAL;
            return false;
        }
        const auto family = HostFamily(mem.Read<uint16_t>(address));
        if (family < 0) {
            errno = EAFNOSUPPORT;
            return false;
        }
        size = length;
        mem.Read(address + 2, reinterpret_cast<uint8_t*>(&value) + 2, length - 2);
        data()->sa_family = family;
#if defined(__APPLE__)
        data()->sa_len = size;
#endif
        return true;
    }

    static void Write(GuestMemory mem, uint64_t address, const sockaddr* value, size_t size,
                      size_t limit) {
        const auto actual = std::min(limit, size);
        const uint16_t family = GuestFamily(value->sa_family);
        mem.Write(address, &family, std::min(actual, sizeof(family)));
        if (actual > 2)
            mem.Write(address + 2, reinterpret_cast<const uint8_t*>(value) + 2, actual - 2);
    }

    void Write(GuestMemory mem, uint64_t address, uint64_t length) const {
        if (!address)
            return;
        const auto limit = mem.Read<uint32_t>(length);
        Write(mem, address, data(), size, std::min<size_t>(limit, sizeof(value)));
        mem.Write<uint32_t>(length, size);
    }
};

#ifdef __EMSCRIPTEN__
// The WebSocket worker owns the other end of these rings. Guest descriptors
// and both ring cursors on the client side are shared by the Wasm pthreads.
enum class NetOp : uint8_t {
    Resolve = 1, Connect, Send, Close, Shutdown, Credit, Option,
    UdpBind, UdpConnect, UdpSend, UdpClose, UdpCredit, UdpConnectRoute,
    Connected = 0x81, Data, Eof, Error, DnsResult, Written,
    UdpBound, UdpData, UdpError, UdpRouted, UdpRouteError,
};

constexpr uint32_t kGuestId = 0x80000000;
constexpr size_t kNetworkWindow = 512 * 1024, kNetworkFrameCost = 256, kNetworkPayload = 64 * 1024;
constexpr size_t kUdpPayload = 65527, kUdpTarget = 64, kUdpBody = 1 + kUdpTarget + kUdpPayload;
constexpr uint32_t kNetworkRingSize = 1024 * 1024;
constexpr uint32_t kNetworkOpen = 1, kNetworkClosed = 2;
constexpr uint32_t kSocketIn = WA_EPOLLIN | 0x40, kSocketOut = WA_EPOLLOUT | 0x100;

void NotifyNetwork(uint32_t& signal) {
    wa::atomic(signal).fetch_add(1, std::memory_order_release);
    wa_futex_wake(&signal, UINT32_MAX);
}

struct NetworkFrame {
    NetOp op;
    uint32_t id;
    std::vector<uint8_t> body;
};

struct NetworkRing {
    uint32_t read = 0, write = 0;
    std::array<uint8_t, kNetworkRingSize> data{};
    static constexpr uint32_t kMask = kNetworkRingSize - 1;
    static constexpr uint32_t kHeader = 9; // Length, opcode, ID.

    uint32_t Space() {
        return kNetworkRingSize - (write - wa::atomic(read).load(std::memory_order_acquire));
    }

    void CopyIn(uint32_t position, std::span<const uint8_t> bytes) {
        if (bytes.empty()) return;
        const auto offset = position & kMask;
        const auto tail = std::min<size_t>(bytes.size(), kNetworkRingSize - offset);
        std::memcpy(data.data() + offset, bytes.data(), tail);
        if (tail < bytes.size()) std::memcpy(data.data(), bytes.data() + tail, bytes.size() - tail);
    }

    void CopyOut(uint32_t position, std::span<uint8_t> bytes) const {
        if (bytes.empty()) return;
        const auto offset = position & kMask;
        const auto tail = std::min<size_t>(bytes.size(), kNetworkRingSize - offset);
        std::memcpy(bytes.data(), data.data() + offset, tail);
        if (tail < bytes.size()) std::memcpy(bytes.data() + tail, data.data(), bytes.size() - tail);
    }

    bool Push(NetOp op, uint32_t id, std::span<const uint8_t> body) {
        if (body.size() + kHeader > Space()) return false;
        const uint32_t size = body.size() + 5;
        std::array<uint8_t, kHeader> header;
        std::memcpy(header.data(), &size, sizeof(size));
        header[4] = static_cast<uint8_t>(op);
        std::memcpy(header.data() + 5, &id, sizeof(id));
        const auto position = write;
        CopyIn(position, header);
        CopyIn(position + kHeader, body);
        wa::atomic(write).store(position + kHeader + body.size(), std::memory_order_release);
        return true;
    }

    std::optional<NetworkFrame> Pop(uint32_t limit) {
        const auto position = read;
        if (position == limit) return std::nullopt;
        std::array<uint8_t, kHeader> header;
        CopyOut(position, header);
        uint32_t size, id;
        std::memcpy(&size, header.data(), sizeof(size));
        std::memcpy(&id, header.data() + 5, sizeof(id));
        const auto op = static_cast<NetOp>(header[4]);
        const auto max_body = op == NetOp::UdpData ? kUdpBody : kNetworkPayload;
        if (size < 5 || size > max_body + 5 || size + 4 > limit - position || id < kGuestId)
            throw GuestFault{WA_ERR_INTERNAL};
        NetworkFrame frame{op, id, std::vector<uint8_t>(size - 5)};
        CopyOut(position + kHeader, frame.body);
        wa::atomic(read).store(position + size + 4, std::memory_order_release);
        return frame;
    }
};
static_assert(offsetof(NetworkRing, data) == 8);

struct NetworkTransport {
    alignas(64) uint32_t work = 0;
    alignas(64) uint32_t client = 0;
    uint32_t state = 0;
    NetworkRing commands, events;
};

EM_JS(bool, BindGuestTransport, (NetworkRing* commands, NetworkRing* events,
                                 const uint32_t* work, const uint32_t* client, const uint32_t* state,
                                 unsigned capacity), {
    const bridge = Module['waNetBridge'];
    if (typeof bridge?.bindGuestTransport !== 'function') return false;
    bridge.bindGuestTransport({
        memory: wasmMemory, commands: commands >>> 0, events: events >>> 0,
        work: work >>> 0, client: client >>> 0, state: state >>> 0, capacity,
    });
    return true;
});

struct InternetEndpoint {
    std::string host;
    uint16_t port = 0;
};

bool ReadInternetAddress(const Address& address, InternetEndpoint& endpoint);
int WriteInternetAddress(Address& address, int family, const InternetEndpoint& endpoint);

uint8_t WireFamily(int family) { return family == AF_INET6 ? 6 : 4; }

std::vector<uint8_t> TargetBytes(std::string_view host, uint16_t port, uint8_t family = 0) {
    std::vector<uint8_t> bytes{static_cast<uint8_t>(port), static_cast<uint8_t>(port >> 8), family};
    bytes.insert(bytes.end(), host.begin(), host.end());
    return bytes;
}

bool ValidTarget(std::string_view host) {
    return !host.empty() && host.size() <= 253 && std::ranges::all_of(host, [](unsigned char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
               c == '.' || c == '_' || c == ':' || c == '%' || c == '-';
    });
}

std::optional<InternetEndpoint> ReadTarget(std::span<const uint8_t> bytes) {
    if (bytes.size() < 4) return std::nullopt;
    const std::string_view host(reinterpret_cast<const char*>(bytes.data() + 3), bytes.size() - 3);
    if (!ValidTarget(host)) return std::nullopt;
    return InternetEndpoint{std::string(host), static_cast<uint16_t>(bytes[0] | (bytes[1] << 8))};
}

std::string_view Loopback(std::string_view ip) {
    if (ip.starts_with("::ffff:")) ip.remove_prefix(7);
    if (ip.starts_with("127.") || ip == "::1") return ip;
    if (ip == "0.0.0.0") return "127.0.0.1";
    if (ip == "::") return "::1";
    return {};
}

InternetEndpoint MapEndpoint(int family, std::string_view ip, uint16_t port) {
    auto host = std::string(ip);
    if (family == AF_INET6 && ip.find(':') == std::string_view::npos) host.insert(0, "::ffff:");
    return {std::move(host), port};
}

int NetError(int native_errno) { return -GuestErrno(native_errno); }

struct GuestSocket {
    enum class State { New, Connecting, Connected, Failed, Listening };

    const int family;
    const int type;
    uint32_t id = 0;
    InternetEndpoint local, peer;
    std::optional<InternetEndpoint> udp_route_target;
    std::string udp_routed_host;
    int udp_route_error = 0;
    State state = State::New;
    std::weak_ptr<fd::Descriptor> descriptor;
    std::weak_ptr<GuestSocket> pair;
    std::deque<std::shared_ptr<GuestSocket>> pending;
    struct Packet {
        std::vector<uint8_t> bytes;
        InternetEndpoint source;
    };
    std::deque<Packet> received;
    uint16_t bound_port = 0;
    unsigned backlog = 0;
    size_t head = 0, readable = 0, receive_cost = 0, send_credit = kNetworkWindow;
    int error = 0, failure = 0;
    uint32_t mask = 0;
    bool paired = false, remote = false, read_closed = false, write_closed = false, eof = false;
    int send_buffer = kNetworkWindow, receive_buffer = kNetworkWindow, low_water = 1, max_segment = 1460;
    int no_delay = 0, keepalive = 0, reuse_addr = 0, reuse_port = 0, ipv6_only = 0;
    std::array<int32_t, 2> linger{};
    std::array<std::array<double, 2>, 2> timeout{};

    explicit GuestSocket(int family, int type = SOCK_STREAM)
        : family(family), type(type), local{family == AF_INET6 ? "::" : family == AF_INET ? "0.0.0.0" : ""} {}

    bool Datagram() const { return type == SOCK_DGRAM; }

    bool Ended() const { return eof || read_closed || state == State::Failed; }

    void Queue(std::vector<uint8_t> data, InternetEndpoint source = {}) {
        const auto size = data.size();
        received.push_back({std::move(data), std::move(source)});
        readable += size;
        receive_cost += size + kNetworkFrameCost;
    }
};

class GuestNetwork {
    struct DnsRequest {
        std::shared_ptr<fd::Epoch> activity;
        std::vector<uint8_t> result;
        int error = 0;
        bool ready = false;
    };

    // A notification pins the descriptor until after unlocking. Its last pin
    // can run the socket's close callback on this pthread.
    struct Turn {
        fd::DescriptorPtr first_pin;
        std::vector<fd::DescriptorPtr> pins;
        std::unique_lock<wa::FutexMutex> lock;
        explicit Turn(wa::FutexMutex& mutex) : lock(mutex) {}

        fd::DescriptorPtr& Pin(const std::weak_ptr<fd::Descriptor>& descriptor) {
            auto& pin = first_pin ? pins.emplace_back() : first_pin;
            pin = descriptor.lock();
            return pin;
        }
    };

    std::unique_ptr<NetworkTransport> wire_;
    wa::FutexMutex mutex_;
    std::atomic<bool> started_{false};
    std::atomic<uint32_t> observed_{0};
    std::unordered_map<uint32_t, std::weak_ptr<GuestSocket>> remote_;
    std::unordered_map<uint32_t, DnsRequest> dns_;
    std::unordered_map<uint16_t, GuestSocket*> bound_;
    std::deque<NetworkFrame> control_;
    uint32_t next_id_ = kGuestId;
    uint16_t ephemeral_ = 49152;
    bool writable_ = true;
    bool udp_writable_ = true;
    bool stopped_ = false;

    uint32_t NextId() {
        do { next_id_ = (next_id_ + 1) | kGuestId; }
        while (remote_.contains(next_id_) || dns_.contains(next_id_));
        return next_id_;
    }

    bool Closed() const {
        return wa::atomic(wire_->state).load(std::memory_order_acquire) == kNetworkClosed;
    }

    void Stop() {
        wa::atomic(wire_->state).store(kNetworkClosed, std::memory_order_release);
        NotifyNetwork(wire_->work);
        NotifyNetwork(wire_->client);
    }

    size_t SendSpace() {
        // Keep room for receive credit and lifecycle frames during bulk sends.
        constexpr size_t reserve = 16 * 1024 + NetworkRing::kHeader;
        const auto space = wire_->commands.Space();
        return control_.empty() && space > reserve ? space - reserve : 0;
    }

    size_t WriteSize(const GuestSocket& socket) {
        if (socket.send_credit <= kNetworkFrameCost) return 0;
        return std::min({kNetworkPayload, socket.send_credit - kNetworkFrameCost,
                         size_t(socket.send_buffer), socket.paired ? kNetworkPayload : SendSpace()});
    }

    bool CanSendDatagram(const GuestSocket& socket, size_t charge) {
        const auto outstanding = kNetworkWindow - socket.send_credit;
        return !socket.udp_route_target && charge <= socket.send_credit &&
               (!outstanding || outstanding + charge <= size_t(socket.send_buffer)) &&
               SendSpace() >= kUdpBody;
    }

    uint32_t Readiness(const GuestSocket& socket) {
        using State = GuestSocket::State;
        if (socket.state == State::Listening) return socket.pending.empty() ? 0 : kSocketIn;
        if (socket.state == State::Failed)
            return kSocketIn | kSocketOut | WA_EPOLLHUP | WA_EPOLLRDHUP | (socket.error ? WA_EPOLLERR : 0);
        if (socket.Datagram()) {
            return (CanSendDatagram(socket, kNetworkFrameCost) || socket.write_closed ? kSocketOut : 0) |
                   (!socket.received.empty() || socket.read_closed ? kSocketIn : 0) |
                   (socket.error || socket.udp_route_error ? WA_EPOLLERR : 0);
        }
        if (socket.state != State::Connected) return 0;
        const auto peer = socket.pair.lock();
        const bool writable = socket.write_closed || (socket.paired && (!peer || peer->read_closed)) || WriteSize(socket);
        const bool readable = socket.readable >= size_t(socket.low_water) || socket.Ended() ||
                              socket.receive_cost + kNetworkFrameCost >= kNetworkWindow;
        return (writable ? kSocketOut : 0) | (readable ? kSocketIn : 0) |
               (socket.Ended() ? WA_EPOLLRDHUP : 0) | (socket.Ended() && socket.write_closed ? WA_EPOLLHUP : 0);
    }

    void Publish(Turn& turn, GuestSocket& socket, uint32_t pulses = 0, bool local = false, bool initial = false) {
        const auto mask = Readiness(socket);
        const bool changed = mask != socket.mask;
        if (!changed && !pulses && !initial) return;
        if (!socket.descriptor.expired()) {
            const auto& pin = turn.Pin(socket.descriptor);
            if (pin) {
                if (changed || (pulses & mask) || initial) fd::notify(pin, mask, pulses & mask, local);
                else {
                    // A small read can finish before the poll low-water mark.
                    pin->epoch.signal();
                    pin->activity->signal();
                }
            }
        }
        socket.mask = mask;
    }

    void PublishSpace(Turn& turn) {
        const auto space = SendSpace();
        const bool tcp_changed = std::exchange(writable_, space != 0) != (space != 0);
        const bool udp_changed = std::exchange(udp_writable_, space >= kUdpBody) != (space >= kUdpBody);
        if (!tcp_changed && !udp_changed) return;
        for (const auto& [id, weak] : remote_) {
            if (const auto socket = weak.lock(); socket && (socket->Datagram() ? udp_changed : tcp_changed))
                Publish(turn, *socket);
        }
    }

    bool Command(Turn& turn, NetOp op, uint32_t id, std::span<const uint8_t> body = {}) {
        if (Closed()) return false;
        if (control_.empty() && wire_->commands.Push(op, id, body)) NotifyNetwork(wire_->work);
        else control_.push_back({op, id, {body.begin(), body.end()}});
        PublishSpace(turn);
        return true;
    }

    void Fail(Turn& turn, GuestSocket& socket, int error) {
        if (socket.state == GuestSocket::State::Failed) return;
        socket.state = GuestSocket::State::Failed;
        socket.udp_route_target.reset();
        socket.udp_route_error = 0;
        socket.error = socket.failure = error;
        Publish(turn, socket);
    }

    void DatagramCredit(Turn& turn, GuestSocket& socket, uint32_t credit) {
        Command(turn, NetOp::UdpCredit, socket.id,
                {reinterpret_cast<const uint8_t*>(&credit), sizeof(credit)});
    }

    void DatagramEvent(Turn& turn, GuestSocket& socket, NetworkFrame frame) {
        using State = GuestSocket::State;
        const std::span<const uint8_t> body(frame.body);
        uint32_t pulses = 0;
        if (frame.op == NetOp::UdpBound && socket.state == State::Connecting) {
            const auto local = ReadTarget(body);
            if (!local || !local->port || body.size() > kUdpTarget || body[2] != WireFamily(socket.family))
                return Fail(turn, socket, GuestErrno(EIO));
            socket.local = std::move(*local);
            socket.state = State::Connected;
            pulses = kSocketOut;
        } else if (frame.op == NetOp::UdpRouted && socket.udp_route_target) {
            auto local = ReadTarget(body);
            if (!local || body.size() > kUdpTarget || body[2] != WireFamily(socket.family) ||
                !local->port || local->port != socket.local.port)
                return Fail(turn, socket, GuestErrno(EIO));
            socket.udp_routed_host = std::move(local->host);
            socket.peer = *std::exchange(socket.udp_route_target, std::nullopt);
            pulses = kSocketOut;
        } else if (frame.op == NetOp::UdpRouteError && socket.udp_route_target && body.size() == 4) {
            uint32_t error;
            std::memcpy(&error, body.data(), sizeof(error));
            socket.udp_route_error = error ? error : GuestErrno(EIO);
            socket.udp_route_target.reset();
        } else if (frame.op == NetOp::UdpData && socket.state == State::Connected) {
            const auto prefix = body.empty() ? 0u : 1u + body.front();
            if (prefix <= 1 || prefix > body.size() || body[0] > kUdpTarget)
                return Fail(turn, socket, GuestErrno(EIO));
            auto source = ReadTarget(body.subspan(1, prefix - 1));
            const auto size = body.size() - prefix;
            const auto charge = size + kNetworkFrameCost;
            if (!source || !source->port || size > kUdpPayload || socket.receive_cost + charge > kNetworkWindow)
                return Fail(turn, socket, GuestErrno(EIO));
            if (socket.read_closed || (!socket.received.empty() &&
                                       socket.receive_cost + charge > size_t(socket.receive_buffer))) {
                DatagramCredit(turn, socket, charge);
                return;
            }
            frame.body.erase(frame.body.begin(), frame.body.begin() + prefix);
            socket.Queue(std::move(frame.body), MapEndpoint(socket.family, source->host, source->port));
            pulses = kSocketIn;
        } else if (frame.op == NetOp::Written && body.size() == 4) {
            uint32_t credit;
            std::memcpy(&credit, body.data(), sizeof(credit));
            socket.send_credit += std::min<size_t>(credit, kNetworkWindow - socket.send_credit);
            pulses = kSocketOut;
        } else if (frame.op == NetOp::UdpError && body.size() == 4) {
            uint32_t error;
            std::memcpy(&error, body.data(), sizeof(error));
            socket.error = error ? error : GuestErrno(EIO);
            if (socket.state == State::Connecting) {
                remote_.erase(socket.id);
                socket.remote = false;
                socket.state = State::New;
                socket.peer = {};
                socket.udp_route_target.reset();
                socket.send_credit = kNetworkWindow;
            }
        }
        Publish(turn, socket, pulses);
    }

    void Event(Turn& turn, GuestSocket& socket, NetworkFrame frame) {
        if (socket.Datagram()) return DatagramEvent(turn, socket, std::move(frame));
        using State = GuestSocket::State;
        uint32_t pulses = 0;
        if (frame.op == NetOp::Connected && socket.state == State::Connecting) {
            const std::span<const uint8_t> bytes(frame.body);
            const auto split = bytes.empty() ? 0u : 1u + bytes.front();
            if (!split || split > bytes.size()) return Fail(turn, socket, GuestErrno(EIO));
            auto local = ReadTarget(bytes.subspan(1, split - 1));
            auto peer = ReadTarget(bytes.subspan(split));
            if (!local || !peer) return Fail(turn, socket, GuestErrno(EIO));
            socket.local = std::move(*local);
            socket.peer = std::move(*peer);
            socket.state = State::Connected;
        } else if (frame.op == NetOp::Data && !socket.read_closed) {
            if (frame.body.empty() || socket.receive_cost + frame.body.size() + kNetworkFrameCost > kNetworkWindow)
                return Fail(turn, socket, GuestErrno(EIO));
            socket.Queue(std::move(frame.body));
            pulses = kSocketIn;
        } else if (frame.op == NetOp::Written && frame.body.size() == 4) {
            uint32_t credit;
            std::memcpy(&credit, frame.body.data(), sizeof(credit));
            socket.send_credit += std::min<size_t>(credit, kNetworkWindow - socket.send_credit);
            pulses = kSocketOut;
        } else if (frame.op == NetOp::Eof) {
            socket.eof = true;
        } else if (frame.op == NetOp::Error && frame.body.size() == 4) {
            uint32_t error;
            std::memcpy(&error, frame.body.data(), sizeof(error));
            return Fail(turn, socket, error ? error : GuestErrno(EIO));
        }
        Publish(turn, socket, pulses);
    }

    void FinishDns(DnsRequest& request, int error) {
        request.error = error;
        request.ready = true;
        request.activity->signal();
    }

    void Drain(Turn& turn, uint32_t signal) {
        const auto limit = wa::atomic(wire_->events.write).load(std::memory_order_acquire);
        const auto start = wire_->events.read;
        while (auto frame = wire_->events.Pop(limit)) {
            if (const auto request = dns_.find(frame->id); request != dns_.end()) {
                auto& dns = request->second;
                if (frame->op == NetOp::DnsResult) {
                    dns.result = std::move(frame->body);
                    FinishDns(dns, 0);
                } else if (frame->op == NetOp::Error && frame->body.size() == 4) {
                    uint32_t error;
                    std::memcpy(&error, frame->body.data(), sizeof(error));
                    FinishDns(dns, error ? error : GuestErrno(EIO));
                }
            } else if (const auto it = remote_.find(frame->id); it != remote_.end()) {
                if (const auto socket = it->second.lock()) Event(turn, *socket, std::move(*frame));
            }
        }
        bool advanced = wire_->events.read != start;
        while (!Closed() && !control_.empty()) {
            const auto& frame = control_.front();
            if (!wire_->commands.Push(frame.op, frame.id, frame.body)) break;
            control_.pop_front();
            advanced = true;
        }
        if (advanced) NotifyNetwork(wire_->work);
        PublishSpace(turn);
        if (Closed() && !stopped_) {
            control_.clear();
            for (const auto& [id, weak] : remote_)
                if (const auto socket = weak.lock()) Fail(turn, *socket, GuestErrno(ENETDOWN));
            for (auto& [id, request] : dns_)
                if (!request.ready) FinishDns(request, GuestErrno(ENETDOWN));
            stopped_ = true;
        }
        observed_.store(signal, std::memory_order_release);
    }

    int TakeError(Turn& turn, GuestSocket& socket, int fallback) {
        const auto error = socket.udp_route_error ? std::exchange(socket.udp_route_error, 0)
                                                  : std::exchange(socket.error, 0);
        Publish(turn, socket);
        return error ? error : fallback;
    }

    int BindLocked(GuestSocket& socket, std::string_view host, uint16_t port) {
        if (socket.state != GuestSocket::State::New || socket.local.port) return NetError(EINVAL);
        if (Loopback(host).empty()) return NetError(EADDRNOTAVAIL);
        if (!port) {
            for (unsigned i = 0; i < 16384; ++i) {
                const auto candidate = ephemeral_;
                ephemeral_ = candidate == UINT16_MAX ? 49152 : candidate + 1;
                if (!bound_.contains(candidate)) { port = candidate; break; }
            }
            if (!port) return NetError(EADDRNOTAVAIL);
        }
        auto name = std::string(host);
        if (!bound_.emplace(port, &socket).second) return NetError(EADDRINUSE);
        socket.local = {std::move(name), port};
        socket.bound_port = port;
        return 0;
    }

    int BindDatagram(Turn& turn, const std::shared_ptr<GuestSocket>& handle, std::string_view host, uint16_t port) {
        auto& socket = *handle;
        if (Closed()) return NetError(ENETDOWN);
        if (Loopback(host).empty()) return NetError(EADDRNOTAVAIL);
        auto body = TargetBytes(host, port, WireFamily(socket.family));
        body.insert(body.begin(), uint8_t(bool(socket.reuse_addr) | (bool(socket.ipv6_only) << 1)));
        socket.id = NextId();
        remote_.emplace(socket.id, handle);
        socket.remote = true;
        socket.state = GuestSocket::State::Connecting;
        if (Command(turn, NetOp::UdpBind, socket.id, body)) return 0;
        Fail(turn, socket, GuestErrno(ENETDOWN));
        return NetError(ENETDOWN);
    }

    int DatagramTarget(const GuestSocket& socket, const Address& address, InternetEndpoint& target) {
        const auto family = address.data()->sa_family;
        if (family != socket.family && (socket.family != AF_INET6 || family != AF_INET))
            return NetError(EAFNOSUPPORT);
        if (!ReadInternetAddress(address, target)) return NetError(errno);
        target = MapEndpoint(socket.family, target.host, target.port);
        if (socket.ipv6_only && target.host.starts_with("::ffff:")) return NetError(ENETUNREACH);
        if (!target.port) return NetError(EINVAL);
        if (target.host == "0.0.0.0") target.host = "127.0.0.1";
        if (target.host == "::") target.host = "::1";
        return 0;
    }

    int SendDatagram(Turn& turn, const std::shared_ptr<GuestSocket>& handle, std::span<const uint8_t> bytes,
                     const Address* to) {
        auto& socket = *handle;
        if (socket.error || socket.state == GuestSocket::State::Failed)
            return -TakeError(turn, socket, socket.failure);
        if (Closed()) return NetError(ENETDOWN);
        if (socket.write_closed) return NetError(EPIPE);
        if (socket.udp_route_target) return WA_ERR_AGAIN;
        InternetEndpoint target;
        if (to) {
            if (const auto status = DatagramTarget(socket, *to, target); status < 0) return status;
        } else if (socket.peer.host.empty()) return NetError(EDESTADDRREQ);
        const auto& host = to ? target.host : socket.peer.host;
        if (bytes.size() > (socket.family == AF_INET || host.starts_with("::ffff:") ? 65507 : kUdpPayload))
            return NetError(EMSGSIZE);
        const auto charge = bytes.size() + kNetworkFrameCost;
        if (!socket.remote) {
            if (const auto status = BindDatagram(turn, handle, socket.local.host, 0); status < 0) return status;
        }
        if (!CanSendDatagram(socket, charge)) return WA_ERR_AGAIN;
        auto body = to ? TargetBytes(target.host, target.port, WireFamily(socket.family)) : std::vector<uint8_t>{};
        body.insert(body.begin(), uint8_t(body.size()));
        body.insert(body.end(), bytes.begin(), bytes.end());
        if (!control_.empty() || !wire_->commands.Push(NetOp::UdpSend, socket.id, body)) return WA_ERR_AGAIN;
        socket.send_credit -= charge;
        NotifyNetwork(wire_->work);
        PublishSpace(turn);
        Publish(turn, socket);
        return bytes.size();
    }

    int ReceiveDatagram(Turn& turn, GuestSocket& socket, std::span<uint8_t> bytes, unsigned flags,
                        Address* from, bool* truncated) {
        if (socket.received.empty()) {
            if (socket.error || socket.state == GuestSocket::State::Failed)
                return -TakeError(turn, socket, socket.failure);
            if (Closed()) return NetError(ENETDOWN);
            return socket.read_closed ? 0 : WA_ERR_AGAIN;
        }
        const auto& packet = socket.received.front();
        if (from && WriteInternetAddress(*from, socket.family, packet.source) < 0) return NetError(errno);
        const auto size = packet.bytes.size();
        const auto copied = std::min(bytes.size(), size);
        if (copied) std::memcpy(bytes.data(), packet.bytes.data(), copied);
        if (truncated) *truncated = copied < size;
        if (!(flags & 2)) {
            const auto charge = size + kNetworkFrameCost;
            socket.receive_cost -= charge;
            socket.readable -= size;
            socket.received.pop_front();
            DatagramCredit(turn, socket, charge);
            Publish(turn, socket);
        }
        return (flags & 0x20) ? size : copied;
    }

    int ConnectLocal(Turn& turn, GuestSocket& client, GuestSocket& listener, std::string_view host, uint16_t port,
                     const std::shared_ptr<GuestSocket>& client_pin) {
        const bool ipv6 = host.find(':') != std::string_view::npos;
        const auto& bound = listener.local.host;
        const bool matches = bound == "0.0.0.0" ? !ipv6 : bound == "::" ? ipv6 || !listener.ipv6_only
                                                                           : Loopback(bound) == host;
        if (listener.state != GuestSocket::State::Listening || !matches ||
            listener.pending.size() >= listener.backlog) return NetError(ECONNREFUSED);
        const auto& local = client.local.host;
        const auto source = local == "::" || local == "0.0.0.0" ? (ipv6 ? "::1" : "127.0.0.1") : Loopback(local);
        auto from = MapEndpoint(client.family, source, client.local.port);
        auto destination = MapEndpoint(client.family, host, port);
        auto peer = std::make_shared<GuestSocket>(listener.family);
        peer->local = MapEndpoint(peer->family, host, port);
        peer->peer = MapEndpoint(peer->family, source, client.local.port);
        if (!from.port) {
            if (const auto result = BindLocked(client, from.host, 0); result < 0) return result;
            from.port = peer->peer.port = client.local.port;
        }
        listener.pending.push_back(peer);
        client.local = std::move(from);
        client.peer = std::move(destination);
        client.pair = peer;
        peer->pair = client_pin;
        client.paired = peer->paired = true;
        client.state = peer->state = GuestSocket::State::Connected;
        Publish(turn, listener, kSocketIn, true);
        Publish(turn, client, kSocketOut, true);
        return 0;
    }

    void CloseLocked(Turn& turn, GuestSocket& socket) {
        if (socket.bound_port) bound_.erase(socket.bound_port);
        for (const auto& pending : socket.pending) CloseLocked(turn, *pending);
        socket.pending.clear();
        if (auto peer = socket.pair.lock()) {
            socket.read_closed = socket.write_closed = true;
            peer->eof = true;
            Publish(turn, *peer, kSocketOut, true);
        }
        if (socket.remote) {
            remote_.erase(socket.id);
            Command(turn, socket.Datagram() ? NetOp::UdpClose : NetOp::Close, socket.id);
        }
    }

  public:
    void Start() {
        if (started_.load(std::memory_order_acquire)) return;
        std::lock_guard lock(mutex_);
        if (wire_) return;
        auto wire = std::make_unique<NetworkTransport>();
        if (!BindGuestTransport(&wire->commands, &wire->events,
                                &wire->work, &wire->client, &wire->state, kNetworkRingSize)) return;
        wire_ = std::move(wire);
        started_.store(true, std::memory_order_release);
    }

    const uint32_t* Signal() const {
        return started_.load(std::memory_order_acquire) ? &wire_->client : nullptr;
    }

    bool Connected() const {
        return wa::atomic(wire_->state).load(std::memory_order_acquire) == kNetworkOpen;
    }

    void Pump() {
        if (!started_.load(std::memory_order_acquire)) return;
        const auto signal = wa::atomic(wire_->client).load(std::memory_order_acquire);
        if (observed_.load(std::memory_order_acquire) == signal) return;
        Turn turn(mutex_);
        const auto latest = wa::atomic(wire_->client).load(std::memory_order_acquire);
        if (observed_.load(std::memory_order_relaxed) == latest) return;
        try {
            Drain(turn, latest);
        } catch (const std::bad_alloc&) {
            Stop();
        } catch (const GuestFault&) {
            wa::atomic(wire_->events.read).store(wa::atomic(wire_->events.write).load(), std::memory_order_release);
            Stop();
        }
    }

    void Attach(GuestSocket& socket, const fd::DescriptorPtr& descriptor) {
        Turn turn(mutex_);
        socket.descriptor = descriptor;
        Publish(turn, socket, 0, false, true);
    }

    void Pair(const std::shared_ptr<GuestSocket>& a, const std::shared_ptr<GuestSocket>& b) {
        Turn turn(mutex_);
        a->pair = b;
        b->pair = a;
        a->paired = b->paired = true;
        a->state = b->state = GuestSocket::State::Connected;
        Publish(turn, *a, kSocketOut, true);
        Publish(turn, *b, kSocketOut, true);
    }

    int Bind(const std::shared_ptr<GuestSocket>& handle, int family, const char* host, uint16_t port) {
        auto& socket = *handle;
        if (socket.family != family) return NetError(EAFNOSUPPORT);
        if (socket.Datagram()) Pump();
        Turn turn(mutex_);
        if (socket.Datagram()) {
            if (socket.state == GuestSocket::State::Failed) return -socket.failure;
            if (socket.state != GuestSocket::State::New) return NetError(EINVAL);
            socket.error = 0;
            const auto status = BindDatagram(turn, handle, host, port);
            return status < 0 ? status : NetError(EINPROGRESS);
        }
        return BindLocked(socket, host, port);
    }

    int Listen(GuestSocket& socket, int backlog) {
        Turn turn(mutex_);
        using State = GuestSocket::State;
        if (socket.Datagram()) return NetError(EOPNOTSUPP);
        if (socket.family == AF_UNIX || (socket.state != State::New && socket.state != State::Listening))
            return NetError(EINVAL);
        if (!socket.local.port) {
            const auto result = BindLocked(socket, socket.local.host, 0);
            if (result < 0) return result;
        }
        socket.backlog = std::max(1, backlog);
        socket.state = State::Listening;
        Publish(turn, socket);
        return 0;
    }

    int Accept(GuestSocket& socket, std::shared_ptr<GuestSocket>& accepted) {
        Turn turn(mutex_);
        if (socket.state != GuestSocket::State::Listening) return NetError(EINVAL);
        if (socket.pending.empty()) return WA_ERR_AGAIN;
        accepted = std::move(socket.pending.front());
        socket.pending.pop_front();
        Publish(turn, socket);
        return 0;
    }

    int ConnectDatagram(const std::shared_ptr<GuestSocket>& handle, const Address& address) {
        auto& socket = *handle;
        Pump();
        Turn turn(mutex_);
        if (Closed()) return NetError(ENETDOWN);
        if (socket.udp_route_target) return NetError(EALREADY);
        InternetEndpoint endpoint;
        const bool disconnect = address.data()->sa_family == AF_UNSPEC;
        if (!disconnect) {
            if (const auto status = DatagramTarget(socket, address, endpoint); status < 0) return status;
        }
        if (!socket.remote) {
            if (disconnect) return 0;
            socket.error = 0;
            if (const auto status = BindDatagram(turn, handle, socket.local.host, 0); status < 0) return status;
        }
        const auto target = disconnect ? std::vector<uint8_t>{} :
                                        TargetBytes(endpoint.host, endpoint.port, WireFamily(socket.family));
        const auto& local = socket.local.host;
        const bool route = !disconnect && (local == "0.0.0.0" || local == "::" || local == "::ffff:0.0.0.0");
        if (!Command(turn, route ? NetOp::UdpConnectRoute : NetOp::UdpConnect, socket.id, target))
            return NetError(ENETDOWN);
        socket.udp_route_error = 0;
        if (route) {
            socket.udp_route_target = std::move(endpoint);
        } else {
            socket.peer = std::move(endpoint);
            socket.udp_routed_host.clear();
        }
        Publish(turn, socket);
        return route || socket.state == GuestSocket::State::Connecting ? NetError(EINPROGRESS) : 0;
    }

    int Connect(const std::shared_ptr<GuestSocket>& handle, int family, const char* name, uint16_t port) {
        auto& socket = *handle;
        using State = GuestSocket::State;
        Pump();
        Turn turn(mutex_);
        if (socket.state == State::Connected) return NetError(EISCONN);
        if (socket.state == State::Connecting) return NetError(EALREADY);
        if (socket.state == State::Failed) return -socket.failure;
        if (socket.state != State::New) return NetError(EINVAL);
        if (socket.family != family && (socket.family != AF_INET6 || family != AF_INET))
            return NetError(EAFNOSUPPORT);
        const auto endpoint = MapEndpoint(socket.family, name, port);
        if (socket.family == AF_INET6 && socket.ipv6_only && endpoint.host.starts_with("::ffff:"))
            return NetError(ENETUNREACH);
        const auto local = Loopback(endpoint.host);
        if (const auto it = bound_.find(port); !local.empty() && it != bound_.end())
            return ConnectLocal(turn, socket, *it->second, local, port, handle);
        if (Closed()) return NetError(ENETDOWN);
        if (!port || !ValidTarget(endpoint.host)) return NetError(EINVAL);
        const auto target = TargetBytes(endpoint.host, port);
        socket.id = NextId();
        remote_.emplace(socket.id, handle);
        socket.remote = true;
        if (!Command(turn, NetOp::Connect, socket.id, target)) {
            Fail(turn, socket, GuestErrno(ENETDOWN));
            return NetError(ENETDOWN);
        }
        socket.state = State::Connecting;
        constexpr std::array<uint8_t, 2> nodelay{1, 1}, keepalive{2, 1};
        if (socket.no_delay) Command(turn, NetOp::Option, socket.id, nodelay);
        if (socket.keepalive) Command(turn, NetOp::Option, socket.id, keepalive);
        return NetError(EINPROGRESS);
    }

    int FinishConnect(GuestSocket& socket) {
        Pump();
        Turn turn(mutex_);
        if (socket.state == GuestSocket::State::Connecting || socket.udp_route_target) return 0;
        if (socket.udp_route_error) return -TakeError(turn, socket, 0);
        if (socket.state == GuestSocket::State::Connected) return 1;
        return -TakeError(turn, socket, socket.failure ? socket.failure : GuestErrno(ENOTCONN));
    }

    int Send(const std::shared_ptr<GuestSocket>& handle, std::span<const uint8_t> bytes, unsigned flags,
             const Address* to = nullptr) {
        if (flags & 1) return NetError(EOPNOTSUPP);
        auto& socket = *handle;
        if (bytes.empty() && !socket.Datagram()) return 0;
        Pump();
        Turn turn(mutex_);
        if (socket.Datagram()) return SendDatagram(turn, handle, bytes, to);
        using State = GuestSocket::State;
        if (socket.state == State::Connecting) return WA_ERR_AGAIN;
        if (socket.state == State::Failed) return -TakeError(turn, socket, GuestErrno(EPIPE));
        if (socket.state != State::Connected) return NetError(ENOTCONN);
        const auto other = socket.pair.lock();
        if (socket.write_closed || (socket.paired && (!other || other->read_closed))) return NetError(EPIPE);
        const auto count = std::min(bytes.size(), WriteSize(socket));
        if (!count) return WA_ERR_AGAIN;
        if (other) {
            other->Queue({bytes.begin(), bytes.begin() + count});
            Publish(turn, *other, kSocketIn, true);
        } else {
            if (!wire_->commands.Push(NetOp::Send, socket.id, bytes.first(count))) return WA_ERR_AGAIN;
            NotifyNetwork(wire_->work);
            PublishSpace(turn);
        }
        socket.send_credit -= count + kNetworkFrameCost;
        Publish(turn, socket);
        return count;
    }

    int Receive(GuestSocket& socket, std::span<uint8_t> bytes, unsigned flags, bool nonblocking,
                Address* from = nullptr, bool* truncated = nullptr) {
        if (flags & 1) return NetError(EOPNOTSUPP);
        if (bytes.empty() && !socket.Datagram()) return 0;
        Pump();
        Turn turn(mutex_);
        if (socket.Datagram()) return ReceiveDatagram(turn, socket, bytes, flags, from, truncated);
        using State = GuestSocket::State;
        if (socket.state == State::New || socket.state == State::Listening) return NetError(ENOTCONN);
        const bool peek = flags & 2, immediate = nonblocking || (flags & 0x40);
        const bool wait_all = !immediate && (flags & 0x100);
        if (peek || wait_all) bytes = bytes.first(std::min(bytes.size(), kNetworkWindow - 2 * kNetworkFrameCost));
        const auto minimum = wait_all ? bytes.size() : std::min(bytes.size(), size_t(socket.low_water));
        if (!socket.readable || (!immediate && !socket.Ended() && socket.readable < minimum &&
                                 socket.receive_cost + kNetworkFrameCost < kNetworkWindow)) {
            if (socket.state == State::Failed && !socket.readable) return -TakeError(turn, socket, socket.failure);
            return socket.Ended() && !socket.readable ? 0 : WA_ERR_AGAIN;
        }

        uint32_t credit = 0;
        size_t copied = 0, chunks = 0, head = socket.head;
        for (const auto& packet : socket.received) {
            const auto& chunk = packet.bytes;
            const auto count = std::min(bytes.size() - copied, chunk.size() - head);
            std::memcpy(bytes.data() + copied, chunk.data() + head, count);
            copied += count;
            credit += count;
            head += count;
            if (head == chunk.size()) {
                ++chunks;
                credit += kNetworkFrameCost;
                head = 0;
            }
            if (copied == bytes.size()) break;
        }
        if (peek) return copied;
        for (; chunks; --chunks) socket.received.pop_front();
        socket.head = head;
        socket.readable -= copied;
        socket.receive_cost -= credit;
        if (auto peer = socket.pair.lock()) {
            peer->send_credit += credit;
            Publish(turn, *peer, kSocketOut, true);
        } else if (!socket.eof && socket.state == State::Connected && socket.remote) {
            const std::span body(reinterpret_cast<const uint8_t*>(&credit), sizeof(credit));
            Command(turn, NetOp::Credit, socket.id, body);
        }
        Publish(turn, socket);
        return copied;
    }

    int Endpoint(GuestSocket& socket, bool peer, char* host, size_t capacity, int* family) {
        Pump();
        std::lock_guard lock(mutex_);
        if (peer && !socket.paired && socket.peer.host.empty()) return NetError(ENOTCONN);
        const auto& endpoint = peer ? socket.peer : socket.local;
        std::string_view ip = endpoint.host;
        if (!peer && !socket.udp_routed_host.empty()) ip = socket.udp_routed_host;
        if (capacity <= ip.size()) return NetError(EINVAL);
        std::memcpy(host, ip.data(), ip.size());
        host[ip.size()] = '\0';
        *family = GuestFamily(socket.family);
        return endpoint.port;
    }

    int Shutdown(GuestSocket& socket, int how) {
        if (how < 0 || how > 2) return NetError(EINVAL);
        Pump();
        Turn turn(mutex_);
        if (socket.state != GuestSocket::State::Connected || (socket.Datagram() && socket.peer.host.empty()))
            return NetError(ENOTCONN);
        const uint8_t value = how;
        if (socket.remote && !socket.Datagram() && !Command(turn, NetOp::Shutdown, socket.id, {&value, 1}))
            return NetError(ENETDOWN);
        if (how != SHUT_WR) {
            socket.read_closed = true;
            socket.received.clear();
            if (socket.Datagram() && socket.receive_cost) DatagramCredit(turn, socket, socket.receive_cost);
            socket.head = socket.readable = socket.receive_cost = 0;
        }
        if (how != SHUT_RD) socket.write_closed = true;
        if (auto peer = socket.pair.lock()) {
            if (socket.write_closed) peer->eof = true;
            Publish(turn, *peer, kSocketOut, true);
        }
        Publish(turn, socket);
        return 0;
    }

    int Option(GuestSocket& socket, bool set, int level, int option, int32_t* values) {
        Pump();
        Turn turn(mutex_);
        if (socket.family == AF_UNIX && level != 1) return NetError(ENOPROTOOPT);
        int* field = nullptr;
        uint8_t remote = 0;
        bool bounded = false;
        if (level == 1) {
            switch (option) {
            case 2: field = &socket.reuse_addr; break;
            case 7: field = &socket.send_buffer; bounded = true; break;
            case 8: field = &socket.receive_buffer; bounded = true; break;
            case 9: field = &socket.keepalive; remote = 2; break;
            case 15: field = &socket.reuse_port; break;
            case 18: field = &socket.low_water; bounded = true; break;
            case 13:
                if (set) std::copy_n(values, 2, socket.linger.begin());
                else std::ranges::copy(socket.linger, values);
                return 0;
            case 3: case 4: case 19: case 30:
                if (set) return NetError(ENOPROTOOPT);
                *values = option == 4 ? TakeError(turn, socket, 0) : option == 3 ? GuestType(socket.type) :
                          option == 30 ? socket.state == GuestSocket::State::Listening : 1;
                return 0;
            }
        } else if (level == 6 && !socket.Datagram()) {
            if (option == 1) { field = &socket.no_delay; remote = 1; }
            else if (option == 2) field = &socket.max_segment;
        } else if (level == 41 && option == 26 && socket.family == AF_INET6) field = &socket.ipv6_only;
        if (!field) return NetError(ENOPROTOOPT);
        if (!set) {
            *values = *field;
            return 0;
        }
        if (*values < 0) return NetError(EINVAL);
        const std::array body{remote, uint8_t(*values != 0)};
        if (remote && socket.remote && !socket.Datagram() && !Command(turn, NetOp::Option, socket.id, body))
            return NetError(ENETDOWN);
        *field = bounded ? std::clamp(*values, 1, int(kNetworkWindow - 4 * kNetworkFrameCost)) : *values;
        Publish(turn, socket);
        return 0;
    }

    int Timeout(GuestSocket& socket, bool set, bool sending, double* values) {
        std::lock_guard lock(mutex_);
        auto& timeout = socket.timeout[sending];
        if (!set) std::ranges::copy(timeout, values);
        else if (values[0] < 0 || values[1] < 0 || values[1] >= 1'000'000) return NetError(EINVAL);
        else std::copy_n(values, 2, timeout.begin());
        return 0;
    }

    int Available(const GuestSocket& socket) {
        Pump();
        std::lock_guard lock(mutex_);
        if (socket.Datagram()) return socket.received.empty() ? 0 : socket.received.front().bytes.size();
        return socket.readable;
    }

    bool DatagramAddressPending(const GuestSocket& socket) {
        Pump();
        std::lock_guard lock(mutex_);
        return socket.Datagram() && (socket.state == GuestSocket::State::Connecting || socket.udp_route_target);
    }

    void Close(GuestSocket& socket) noexcept {
        Turn turn(mutex_);
        try {
            CloseLocked(turn, socket);
        } catch (const std::bad_alloc&) {
            Stop();
        }
    }

    int64_t Resolve(std::string_view host, uint16_t port, uint8_t family, std::shared_ptr<fd::Epoch> activity) {
        if (!ValidTarget(host)) return NetError(ENOENT);
        const auto target = TargetBytes(host, port, family);
        Turn turn(mutex_);
        if (Closed()) return NetError(ENETDOWN);
        const auto id = NextId();
        dns_.emplace(id, DnsRequest{std::move(activity)});
        try {
            if (Command(turn, NetOp::Resolve, id, target)) return id;
        } catch (...) {
            dns_.erase(id);
            throw;
        }
        dns_.erase(id);
        return NetError(ENETDOWN);
    }

    bool DnsReady(uint32_t id) {
        std::lock_guard lock(mutex_);
        const auto it = dns_.find(id);
        return it == dns_.end() || it->second.ready;
    }

    int ReadDns(uint32_t id, std::span<char> output) {
        std::lock_guard lock(mutex_);
        const auto it = dns_.find(id);
        if (it == dns_.end()) return NetError(ENOENT);
        const auto& request = it->second;
        if (request.error) return -request.error;
        if (!request.ready) return WA_ERR_AGAIN;
        if (request.result.size() > output.size()) return NetError(ENOBUFS);
        std::ranges::copy(request.result, output.begin());
        return request.result.size();
    }

    void CancelDns(uint32_t id) {
        std::lock_guard lock(mutex_);
        dns_.erase(id);
    }
};

GuestNetwork& Network() {
    static GuestNetwork network;
    return network;
}

using SocketHandle = std::shared_ptr<GuestSocket>;

const wa_kern_fd_backend_t kGuestSocketBackend{
    .ops = {
        .read = [](void* context, void* data, size_t size) -> int64_t {
            auto& socket = **static_cast<SocketHandle*>(context);
            const auto pin = socket.descriptor.lock();
            const bool nonblocking = pin && (pin->flags.load(std::memory_order_acquire) & WA_O_NONBLOCK);
            return Network().Receive(socket, {static_cast<uint8_t*>(data), size}, 0, nonblocking);
        },
        .write = [](void* context, const void* data, size_t size) -> int64_t {
            return Network().Send(*static_cast<SocketHandle*>(context), {static_cast<const uint8_t*>(data), size}, 0);
        },
        .ioctl = [](void* context, uint64_t request, uint64_t argument) -> int64_t {
            if (request != 0x541b) return NetError(ENOTTY);
            if (!argument) return WA_ERR_FAULT;
            const auto value = Network().Available(**static_cast<SocketHandle*>(context));
            std::memcpy(reinterpret_cast<void*>(argument), &value, sizeof(value));
            return 0;
        },
        .close = [](void* context) {
            const std::unique_ptr<SocketHandle> handle(static_cast<SocketHandle*>(context));
            Network().Close(**handle);
        },
    },
    .stat = [](void*, wa_stat_t* stat) -> int32_t {
        *stat = {.mode = S_IFSOCK | 0777};
        return 0;
    },
};

const SocketHandle* GuestSocketOf(const fd::DescriptorPtr& fd) {
    if (!fd || !fd->external || fd->external->type != &kGuestSocketBackend) return nullptr;
    return static_cast<const SocketHandle*>(fd->external->context);
}

int AdoptGuestSocket(wa_dbt& dbt, const SocketHandle& socket, uint32_t flags) {
    const auto table = dbt.bionic->fds.get();
    fd::DescriptorPtr descriptor;
    try {
        descriptor = fd::make(table, fd::Kind::External, WA_O_RDWR | flags);
        auto backend = std::make_unique<fd::External>();
        backend->context = new SocketHandle(socket);
        backend->type = &kGuestSocketBackend;
        backend->backend = kGuestSocketBackend;
        descriptor->external = std::move(backend);
        // Finish the socket's back-reference before publishing the fd number.
        Network().Attach(*socket, descriptor);
    } catch (...) {
        if (!descriptor || !descriptor->external) Network().Close(*socket);
        throw;
    }
    return NativeFdResult(fd::insert(table, descriptor, flags));
}

bool IsBrowserSocket(const HostFdRef& fd) {
    return GuestSocketOf(fd.descriptor) || (fd.raw >= 0 && IsBrowserSocket(fd.raw));
}

int BrowserOption(const HostFdRef& fd, bool set, int level, int option, int32_t* values, int count) {
    if (const auto socket = GuestSocketOf(fd.descriptor)) return Network().Option(**socket, set, level, option, values);
    return JsBrowserOption(fd.raw, set, level, option, values, count);
}

int BrowserTimeout(const HostFdRef& fd, bool set, bool sending, double* values) {
    if (const auto socket = GuestSocketOf(fd.descriptor)) return Network().Timeout(**socket, set, sending, values);
    return JsBrowserTimeout(fd.raw, set, sending, values);
}

int BrowserShutdown(const HostFdRef& fd, int how) {
    if (const auto socket = GuestSocketOf(fd.descriptor)) return Network().Shutdown(**socket, how);
    return JsBrowserShutdown(fd.raw, how);
}

template <bool Send> int64_t TransferBrowser(wa_dbt& dbt, const HostFdRef& fd, std::span<uint8_t> bytes,
                                            unsigned flags, const Address* to = nullptr, Address* from = nullptr,
                                            bool* truncated = nullptr) {
    const auto socket = GuestSocketOf(fd.descriptor);
    int result;
    do {
        const auto observed = fd.descriptor->epoch.load();
        if (socket) {
            if constexpr (Send) result = Network().Send(*socket, bytes, flags, to);
            else result = Network().Receive(**socket, bytes, flags,
                                            (fd.descriptor->flags.load(std::memory_order_acquire) & WA_O_NONBLOCK) != 0,
                                            from, truncated);
        } else if constexpr (Send) result = BrowserSend(fd, bytes.data(), bytes.size(), flags, O_NONBLOCK);
        else result = BrowserReceive(fd, bytes.data(), bytes.size(), flags, O_NONBLOCK);
        result = BrowserResult(result);
        if (!RetrySocketIo(dbt, fd, result, Send, flags, observed)) break;
    } while (true);
    return result;
}

int ResolveOnGuestThread(wa_dbt& dbt, const char* node, int port, int family, std::span<char> output) {
    auto& thread = *CurrentThread(dbt);
    auto& request = thread.dns_request;
    if (!request) {
        const auto table = dbt.bionic->fds.get();
        // DNS uses the same scheduler notification channel as descriptor I/O.
        auto activity = fd::make(table, fd::Kind::External, 0)->activity;
        const auto started = Network().Resolve(node, port, family, std::move(activity));
        if (started < 0) return static_cast<int>(started);
        request = static_cast<uint32_t>(started);
    }
    Network().Pump();
    const auto deadline = Clock::now() + std::chrono::seconds(30);
    int error = 0;
    if (thread.wait.kind == WaitKind::Dns || !BrowserDnsReady(request))
        error = Park(dbt, WaitKind::Dns, request, deadline);
    const int result = error ? -error : Network().ReadDns(request, output);
    CancelBrowserDns(std::exchange(request, 0));
    return result;
}

int WriteInternetAddress(Address& address, int family, const InternetEndpoint& endpoint) {
    address.data()->sa_family = family;
    if (family == AF_UNIX) {
        address.size = offsetof(sockaddr_un, sun_path);
        return 0;
    } else if (family == AF_INET) {
        auto* in = reinterpret_cast<sockaddr_in*>(&address.value);
        in->sin_port = htons(endpoint.port);
        address.size = sizeof(*in);
        if (inet_pton(AF_INET, endpoint.host.c_str(), &in->sin_addr) == 1) return 0;
    } else if (family == AF_INET6) {
        auto* in = reinterpret_cast<sockaddr_in6*>(&address.value);
        in->sin6_port = htons(endpoint.port);
        address.size = sizeof(*in);
        const auto zone = endpoint.host.find('%');
        if (zone != std::string::npos) in->sin6_scope_id = if_nametoindex(endpoint.host.c_str() + zone + 1);
        if (inet_pton(AF_INET6, endpoint.host.substr(0, zone).c_str(), &in->sin6_addr) == 1) return 0;
    }
    errno = EAFNOSUPPORT;
    return -1;
}

int ReadBrowserEndpoint(const HostFdRef& fd, bool peer, Address& address) {
    std::array<char, INET6_ADDRSTRLEN + IF_NAMESIZE> host;
    int family;
    const auto socket = GuestSocketOf(fd.descriptor);
    const auto port = BrowserResult(socket ? Network().Endpoint(**socket, peer, host.data(), host.size(), &family)
                                           : BrowserEndpoint(fd, peer, host.data(), host.size(), &family));
    if (port < 0) return -1;
    return WriteInternetAddress(address, HostFamily(family), {host.data(), static_cast<uint16_t>(port)});
}

bool ReadInternetAddress(const Address& address, InternetEndpoint& endpoint) {
    std::array<char, INET6_ADDRSTRLEN + IF_NAMESIZE> host;
    const int family = address.data()->sa_family;
    const void* ip;
    uint16_t port;
    if (family == AF_INET && address.size >= sizeof(sockaddr_in)) {
        const auto* in = reinterpret_cast<const sockaddr_in*>(&address.value);
        ip = &in->sin_addr;
        port = ntohs(in->sin_port);
    } else if (family == AF_INET6 && address.size >= sizeof(sockaddr_in6)) {
        const auto* in = reinterpret_cast<const sockaddr_in6*>(&address.value);
        ip = &in->sin6_addr;
        port = ntohs(in->sin6_port);
    } else {
        errno = family == AF_INET || family == AF_INET6 ? EINVAL : EAFNOSUPPORT;
        return false;
    }
    if (!inet_ntop(family, ip, host.data(), host.size())) return false;
    if (family == AF_INET6) {
        const auto* in = reinterpret_cast<const sockaddr_in6*>(&address.value);
        if (in->sin6_scope_id) {
            const size_t end = std::strlen(host.data());
            host[end] = '%';
            if (!if_indextoname(in->sin6_scope_id, host.data() + end + 1)) return false;
        }
    }
    endpoint = {host.data(), port};
    return true;
}

int SetBrowserAddress(const HostFdRef& fd, const Address& address, bool bind = false) {
    const auto* socket = GuestSocketOf(fd.descriptor);
    if (socket && (*socket)->Datagram() && !bind) return BrowserResult(Network().ConnectDatagram(*socket, address));
    InternetEndpoint endpoint;
    if (!ReadInternetAddress(address, endpoint)) return -1;
    const auto family = address.data()->sa_family;
    if (socket)
        return BrowserResult(bind ? Network().Bind(*socket, family, endpoint.host.c_str(), endpoint.port)
                                  : Network().Connect(*socket, family, endpoint.host.c_str(), endpoint.port));
    return BrowserResult(BrowserSetAddress(fd, GuestFamily(family), endpoint.host.c_str(), endpoint.port, bind));
}

#endif

double SocketTimeout(const HostFdRef& fd, bool sending) {
#ifdef __EMSCRIPTEN__
    if (IsBrowserSocket(fd)) {
        double fields[2]{};
        BrowserTimeout(fd, 0, sending, fields);
        return fields[0] + fields[1] / 1e6;
    }
#endif
    timeval timeout{};
    socklen_t size = sizeof(timeout);
    if (getsockopt(fd, SOL_SOCKET, sending ? SO_SNDTIMEO : SO_RCVTIMEO, &timeout, &size) < 0)
        return 0;
    return timeout.tv_sec + timeout.tv_usec / 1e6;
}

Deadline SocketDeadline(const HostFdRef& fd, bool sending) {
    using namespace std::chrono;
    const auto now = Clock::now();
    const auto timeout = duration<double>(SocketTimeout(fd, sending));
    return timeout.count() > 0 && timeout < kNoDeadline - now
        ? now + duration_cast<Clock::duration>(timeout) : kNoDeadline;
}

HostFdRef SocketDescription([[maybe_unused]] wa_dbt& dbt, fd::DescriptorPtr descriptor) {
    if (!descriptor || descriptor->closed.load(std::memory_order_acquire)) return {};
#ifdef __EMSCRIPTEN__
    if (GuestSocketOf(descriptor)) return {std::move(descriptor), -1};
#endif
    if (const auto* host = fd::posix_fd(descriptor)) {
#ifdef __EMSCRIPTEN__
        if (CurrentNativeWorker(dbt)) throw FileHandoff{DescriptorHandoffReason(descriptor)};
#endif
        return {std::move(descriptor), host->fd};
    }
    return {};
}

HostFdRef NetworkFd(wa_dbt& dbt, uint64_t number) {
#ifdef __EMSCRIPTEN__
    auto fd = SocketDescription(dbt, fd::get(dbt.bionic->fds.get(), static_cast<int32_t>(number)));
    if (!fd.descriptor) errno = EBADF;
    return fd;
#else
    return HostFd(dbt, number);
#endif
}

HostFdRef SocketFd(wa_dbt& dbt, uint64_t number) {
    auto& thread = *CurrentThread(dbt);
    if (thread.fd_wait && (thread.wait.kind == WaitKind::Io || thread.wait.kind == WaitKind::Connect)) {
        auto fd = SocketDescription(dbt, thread.fd_wait);
        if (fd.descriptor) return fd;
        FinishFdWait(thread);
        errno = EBADF;
        return {};
    }
    return NetworkFd(dbt, number);
}

int WaitForConnect(wa_dbt& dbt, const HostFdRef& fd, bool browser, bool datagram) {
    using namespace std::chrono;
    auto& thread = *CurrentThread(dbt);
    bool timeout_as_pending = !datagram;
    if (browser && thread.io_deadline == kNoDeadline) {
        timeout_as_pending = false;
        thread.io_deadline = Clock::now() + seconds(35);
    }

    for (;;) {
        const auto observed = fd.descriptor->epoch.load();
        int connected;
#ifdef __EMSCRIPTEN__
        if (const auto socket = GuestSocketOf(fd.descriptor)) connected = BrowserResult(Network().FinishConnect(**socket));
        else
#endif
        connected = FinishHostedStreamSocket(fd);
        if (connected != 0) {
            FinishFdWait(thread);
            return connected > 0 ? 0 : -1;
        }
        if (Clock::now() >= thread.io_deadline) {
            FinishFdWait(thread);
            errno = timeout_as_pending ? EINPROGRESS : ETIMEDOUT;
            return -1;
        }
        const auto next = browser ? -1 : wa::deadline_ns(fd::kSampleIntervalNs);
        if (const auto error = ParkFd(dbt, WaitKind::Connect, fd.descriptor, observed, thread.io_deadline, next);
            error && error != GuestErrno(ETIMEDOUT)) {
            FinishFdWait(thread);
            errno = HostErrno(error);
            return -1;
        }
    }
}

int ConnectSocket(wa_dbt& dbt, const HostFdRef& fd, const Address& address, bool bind_datagram = false) {
    auto& thread = *CurrentThread(dbt);
#ifdef __EMSCRIPTEN__
    const auto socket = GuestSocketOf(fd.descriptor);
    const bool datagram = socket && (*socket)->Datagram();
    const bool browser = IsBrowserSocket(fd);
#else
    constexpr bool browser = false, datagram = false;
    (void)bind_datagram;
#endif
    if (thread.wait.kind != WaitKind::Connect) {
        int result;
#ifdef __EMSCRIPTEN__
        if (browser) result = SetBrowserAddress(fd, address, bind_datagram);
        else
#endif
        result = connect(fd, address.data(), address.size);
        if (result == 0 || errno != EINPROGRESS ||
            (!datagram && (fd.descriptor->flags.load(std::memory_order_acquire) & WA_O_NONBLOCK))) return result;
        thread.io_deadline = SocketDeadline(fd, true);
    }
    return WaitForConnect(dbt, fd, browser, datagram);
}

void GetInterfaces(wa_host_call_ctx_t& ctx) {
    const GuestMemory mem(ctx);
    const auto result = ctx.args[0];
    if (!result) return Fail(ctx, EFAULT);
    mem.WriteWord(result, 0);
    ifaddrs* first = nullptr;
    if (getifaddrs(&first)) return PosixResult(ctx, -1);
    const std::unique_ptr<ifaddrs, decltype(&freeifaddrs)> addresses(first, freeifaddrs);
    std::vector<const ifaddrs*> list;
    for (auto* item = first; item; item = item->ifa_next) {
        const auto* addr = item->ifa_addr;
        if (item->ifa_name && addr && (addr->sa_family == AF_INET || addr->sa_family == AF_INET6))
            list.push_back(item);
    }
    if (list.empty()) return;

    const auto word = mem.width();
    constexpr auto address_size = sizeof(sockaddr_storage);
    const auto stride = AlignUp(7 * word + IFNAMSIZ + 3 * address_size, word);
    GuestBuffer storage(*ctx.dbt, list.size() * stride);
    for (size_t i = 0; i < list.size(); ++i) {
        const auto& item = *list[i];
        const auto base = storage.address + i * stride;
        const auto name = base + 7 * word;
        const auto length = strnlen(item.ifa_name, IFNAMSIZ - 1);
        mem.Write(name, item.ifa_name, length);
        mem.Write<uint8_t>(name + length, 0);
        mem.WriteWord(base, i + 1 < list.size() ? base + stride : 0);
        mem.WriteWord(base + word, name);
        uint32_t flags = 0;
        constexpr std::pair<unsigned, uint32_t> flag_bits[]{
            {IFF_UP, 1}, {IFF_BROADCAST, 2}, {IFF_LOOPBACK, 8}, {IFF_POINTOPOINT, 16},
            {IFF_RUNNING, 64}, {IFF_NOARP, 128}, {IFF_PROMISC, 256}, {IFF_ALLMULTI, 512},
            {IFF_MULTICAST, 4096},
        };
        for (const auto& [host, guest] : flag_bits)
            if (item.ifa_flags & host) flags |= guest;
        mem.Write<uint32_t>(base + 2 * word, flags);

        const auto write_address = [&](size_t slot, const sockaddr* address) {
            const auto at = name + IFNAMSIZ + (slot - 3) * address_size;
            if (address && (address->sa_family == AF_INET || address->sa_family == AF_INET6)) {
                const auto bytes = address->sa_family == AF_INET ? sizeof(sockaddr_in) : sizeof(sockaddr_in6);
                Address::Write(mem, at, address, bytes, address_size);
                mem.WriteWord(base + slot * word, at);
            } else {
                mem.WriteWord(base + slot * word, 0);
            }
        };
        write_address(3, item.ifa_addr);
        write_address(4, item.ifa_netmask);
        write_address(5, item.ifa_flags & IFF_POINTOPOINT ? item.ifa_dstaddr :
                     item.ifa_flags & IFF_BROADCAST ? item.ifa_broadaddr : nullptr);
        mem.WriteWord(base + 6 * word, 0);
    }
    mem.WriteWord(result, std::exchange(storage.address, 0));
}

void FreeInterfaces(wa_host_call_ctx_t& ctx) { FreeGuest(*ctx.dbt, ctx.args[0]); }

template <bool Pair> void Socket(wa_host_call_ctx_t& ctx) {
    const auto family = HostFamily(ctx.args[0]);
    const auto type = HostType(ctx.args[1]);
    const auto protocol = static_cast<int>(ctx.args[2]);
    if (family < 0)
        return Fail(ctx, EAFNOSUPPORT);
    if (type <= 0 || (ctx.args[1] & ~UINT64_C(0x8080f)))
        return Fail(ctx, EINVAL);
    if constexpr (Pair) {
#ifdef __EMSCRIPTEN__
        if (family == AF_UNIX && type == SOCK_STREAM && protocol == 0 && ctx.dbt->bionic->browser_network) {
            auto& dbt = *ctx.dbt;
            const auto left = std::make_shared<GuestSocket>(family);
            const auto right = std::make_shared<GuestSocket>(family);
            Network().Pair(left, right);
            const auto first = AdoptGuestSocket(dbt, left, ctx.args[1] & ~0xfu);
            if (first < 0) return PosixResult(ctx, -1);
            int second = -1;
            try {
                second = AdoptGuestSocket(dbt, right, ctx.args[1] & ~0xfu);
                if (second < 0) {
                    const auto error = errno;
                    CloseFd(dbt, first);
                    return Fail(ctx, error);
                }
                const int32_t descriptors[]{first, second};
                GuestMemory(ctx).Write(ctx.args[3], descriptors, sizeof(descriptors));
            } catch (...) {
                CloseFd(dbt, first);
                if (second >= 0) CloseFd(dbt, second);
                throw;
            }
            return;
        }
        if (ctx.dbt->bionic->browser_network) return Fail(ctx, EOPNOTSUPP);
        if (CurrentNativeWorker(*ctx.dbt)) throw FileHandoff{"platform-fd"};
#endif
        int descriptors[2];
        if (socketpair(family, type, protocol, descriptors))
            return PosixResult(ctx, -1);
        SocketFlags(descriptors[0], ctx.args[1]);
        SocketFlags(descriptors[1], ctx.args[1]);
        StorePipe(ctx, descriptors[0], descriptors[1], ctx.args[3], ctx.args[1]);
    } else {
#ifdef __EMSCRIPTEN__
        if (ctx.dbt->bionic->browser_network) {
            if (family != AF_INET && family != AF_INET6) return Fail(ctx, EAFNOSUPPORT);
            if ((type != SOCK_STREAM && type != SOCK_DGRAM) ||
                (protocol && protocol != (type == SOCK_DGRAM ? IPPROTO_UDP : IPPROTO_TCP)))
                return Fail(ctx, EPROTONOSUPPORT);
            return PosixResult(ctx, AdoptGuestSocket(*ctx.dbt, std::make_shared<GuestSocket>(family, type),
                                                  ctx.args[1] & ~0xfu));
        }
        if (CurrentNativeWorker(*ctx.dbt)) throw FileHandoff{"platform-fd"};
#endif
        const auto fd = socket(family, type, protocol);
        SocketFlags(fd, ctx.args[1]);
        PosixResult(ctx, AdoptFd(*ctx.dbt, fd, true, -1, ctx.args[1]));
    }
}

template <bool Bind> void SetAddress(wa_host_call_ctx_t& ctx) {
    const GuestMemory mem(ctx);
    Address address;
    if (!address.Read(mem, ctx.args[1], ctx.args[2])) return PosixResult(ctx, -1);
    const auto fd = SocketFd(*ctx.dbt, ctx.args[0]);
    if (!fd.descriptor) return PosixResult(ctx, -1);
    if constexpr (!Bind) {
        PosixResult(ctx, ConnectSocket(*ctx.dbt, fd, address));
    } else {
#ifdef __EMSCRIPTEN__
        if (const auto socket = GuestSocketOf(fd.descriptor); socket && (*socket)->Datagram())
            return PosixResult(ctx, ConnectSocket(*ctx.dbt, fd, address, true));
        if (IsBrowserSocket(fd)) return PosixResult(ctx, SetBrowserAddress(fd, address, true));
#endif
        PosixResult(ctx, bind(fd, address.data(), address.size));
    }
}

enum class Addr { Accept, Accept4, Peer, Local };
template <Addr op> void GetAddress(wa_host_call_ctx_t& ctx) {
    const GuestMemory mem(ctx);
    const auto fd = SocketFd(*ctx.dbt, ctx.args[0]);
    if (!fd.descriptor)
        return PosixResult(ctx, -1);
    Address address;
    address.size = sizeof(address.value);
    int result;
    constexpr bool accepting = op == Addr::Accept || op == Addr::Accept4;
    const auto flags = op == Addr::Accept4 ? ctx.args[3] : 0;
    if constexpr (accepting) {
        if (flags & ~UINT64_C(0x80800)) return Fail(ctx, EINVAL);
    }
#ifdef __EMSCRIPTEN__
    if (IsBrowserSocket(fd)) {
        if constexpr (accepting) {
            auto& dbt = *ctx.dbt;
            if (const auto socket = GuestSocketOf(fd.descriptor)) {
                SocketHandle accepted;
                do { result = BrowserResult(Network().Accept(**socket, accepted)); }
                while (RetrySocketIo(dbt, fd, result, false));
                if (result < 0) return PosixResult(ctx, result);
                const auto number = AdoptGuestSocket(dbt, accepted, flags);
                if (number < 0) return PosixResult(ctx, number);
                try {
                    if (ReadBrowserEndpoint(SocketFd(dbt, number), true, address) < 0) {
                        const auto error = errno;
                        CloseFd(dbt, number);
                        return Fail(ctx, error);
                    }
                    address.Write(mem, ctx.args[1], ctx.args[2]);
                } catch (...) {
                    CloseFd(dbt, number);
                    throw;
                }
                return PosixResult(ctx, number);
            }
            do { result = OpenBrowserSocket(AF_INET, flags, fd); }
            while (RetrySocketIo(dbt, fd, result, false));
            if (result >= 0) {
                try {
                    if (ReadBrowserEndpoint({{}, result}, true, address) < 0) {
                        const auto error = errno;
                        close(result);
                        return Fail(ctx, error);
                    }
                    address.Write(mem, ctx.args[1], ctx.args[2]);
                } catch (...) {
                    close(result);
                    throw;
                }
                result = AdoptFd(dbt, result, true, -1, flags);
            }
        } else {
            if constexpr (op == Addr::Local) {
                auto& dbt = *ctx.dbt;
                auto& thread = *CurrentThread(dbt);
                if (const auto socket = GuestSocketOf(fd.descriptor); socket && (*socket)->Datagram() &&
                    (thread.wait.kind == WaitKind::Connect || Network().DatagramAddressPending(**socket))) {
                    if (thread.wait.kind != WaitKind::Connect) thread.io_deadline = SocketDeadline(fd, true);
                    if (WaitForConnect(dbt, fd, true, true) < 0) return PosixResult(ctx, -1);
                }
            }
            result = ReadBrowserEndpoint(fd, op == Addr::Peer, address);
            if (result == 0) address.Write(mem, ctx.args[1], ctx.args[2]);
        }
        return PosixResult(ctx, result);
    }
#endif
    if constexpr (accepting) {
        do { result = accept(fd, address.data(), &address.size); }
        while (RetrySocketIo(*ctx.dbt, fd, result, false));
        SocketFlags(result, flags);
    } else if constexpr (op == Addr::Peer) {
        result = getpeername(fd, address.data(), &address.size);
    } else {
        result = getsockname(fd, address.data(), &address.size);
    }
    if constexpr (accepting) {
        if (result >= 0) {
            try {
                address.Write(mem, ctx.args[1], ctx.args[2]);
            } catch (...) {
                close(result);
                throw;
            }
            result = AdoptFd(*ctx.dbt, result, true, -1, flags);
        }
    } else if (result == 0) {
        address.Write(mem, ctx.args[1], ctx.args[2]);
    }
    PosixResult(ctx, result);
}

enum class Packet { Send, Receive, SendTo, ReceiveFrom };
template <Packet op> void Transfer(wa_host_call_ctx_t& ctx) {
    const GuestMemory mem(ctx);
    CallReader args(ctx);
    const auto fd = SocketFd(*ctx.dbt, args.Next());
    if (!fd.descriptor)
        return PosixResult(ctx, -1);
    const auto buffer = args.Next(), size = args.Next(), flags = args.Next();
    if (size > kPacketLimit)
        return Fail(ctx, EMSGSIZE);
#ifdef __EMSCRIPTEN__
    const bool browser = IsBrowserSocket(fd);
    const auto socket = GuestSocketOf(fd.descriptor);
    const bool datagram = socket && (*socket)->Datagram();
    if constexpr (op == Packet::Send || op == Packet::SendTo) {
        if (datagram && size > kUdpPayload) return Fail(ctx, EMSGSIZE);
    }
    const auto capacity = datagram ? std::min<uint64_t>(size, kUdpPayload) : size;
#else
    const auto capacity = size;
#endif
    std::vector<uint8_t> bytes(capacity);
    ssize_t result;
    if constexpr (op == Packet::Send || op == Packet::SendTo) {
        mem.Read(buffer, bytes.data(), bytes.size());
        Address to;
        if constexpr (op == Packet::SendTo) {
            const auto address = args.Next(), count = args.Next();
            if (address && !to.Read(mem, address, count))
                return PosixResult(ctx, -1);
        }
#ifdef __EMSCRIPTEN__
        if (browser) {
            result = TransferBrowser<true>(*ctx.dbt, fd, bytes, flags, to.size ? &to : nullptr);
        }
        else
#endif
        do {
            result = sendto(fd, bytes.data(), bytes.size(), MessageFlags(flags),
                            to.size ? to.data() : nullptr, to.size);
        } while (RetrySocketIo(*ctx.dbt, fd, result, true, flags));
    } else {
        Address from;
        uint64_t address = 0, count = 0;
        if constexpr (op == Packet::ReceiveFrom) {
            address = args.Next();
            count = args.Next();
        }
        from.size = sizeof(from.value);
#ifdef __EMSCRIPTEN__
        if (browser) {
            if (datagram) from.size = 0;
            result = TransferBrowser<false>(*ctx.dbt, fd, bytes, flags, nullptr, address ? &from : nullptr);
            if (!datagram && result >= 0 && address && ReadBrowserEndpoint(fd, true, from) < 0) from.size = 0;
        } else
#endif
        do {
            result = recvfrom(fd, bytes.data(), bytes.size(), MessageFlags(flags),
                              address ? from.data() : nullptr, address ? &from.size : nullptr);
        } while (RetrySocketIo(*ctx.dbt, fd, result, false, flags));
        if (result >= 0) {
            mem.Write(buffer, bytes.data(), std::min<uint64_t>(size, result));
            from.Write(mem, address, count);
        }
    }
    PosixResult(ctx, result);
}

struct Option {
    int level, name;
    bool timeval = false;
};

std::optional<Option> SocketOption(int level, int name) {
    if (level == 1) {
        const std::pair<int, int> options[] = {
            {1, SO_DEBUG},       {2, SO_REUSEADDR},  {3, SO_TYPE},      {4, SO_ERROR},
            {5, SO_DONTROUTE},   {6, SO_BROADCAST},  {7, SO_SNDBUF},    {8, SO_RCVBUF},
            {9, SO_KEEPALIVE},   {10, SO_OOBINLINE}, {13, SO_LINGER},   {15, SO_REUSEPORT},
            {18, SO_RCVLOWAT},   {19, SO_SNDLOWAT},  {20, SO_RCVTIMEO}, {21, SO_SNDTIMEO},
            {30, SO_ACCEPTCONN},
        };
        for (const auto& [guest, host] : options)
            if (guest == name)
                return Option{SOL_SOCKET, host, guest == 20 || guest == 21};
    } else if (level == IPPROTO_TCP) {
        if (name == 1)
            return Option{level, TCP_NODELAY};
        if (name == 2)
            return Option{level, TCP_MAXSEG};
    } else if (level == IPPROTO_IP) {
        const std::pair<int, int> options[] = {
            {1, IP_TOS},
            {2, IP_TTL},
            {32, IP_MULTICAST_IF},
            {33, IP_MULTICAST_TTL},
            {34, IP_MULTICAST_LOOP},
            {35, IP_ADD_MEMBERSHIP},
            {36, IP_DROP_MEMBERSHIP},
        };
        for (const auto& [guest, host] : options)
            if (guest == name)
                return Option{level, host};
    } else if (level == IPPROTO_IPV6) {
        const std::pair<int, int> options[] = {
            {16, IPV6_UNICAST_HOPS},   {17, IPV6_MULTICAST_IF}, {18, IPV6_MULTICAST_HOPS},
            {19, IPV6_MULTICAST_LOOP}, {20, IPV6_JOIN_GROUP},   {21, IPV6_LEAVE_GROUP},
            {26, IPV6_V6ONLY},
        };
        for (const auto& [guest, host] : options)
            if (guest == name)
                return Option{level, host};
    }
    return std::nullopt;
}

template <bool Set> void Options(wa_host_call_ctx_t& ctx) {
    const GuestMemory mem(ctx);
    CallReader args(ctx);
    const auto fd = NetworkFd(*ctx.dbt, args.Next());
    if (!fd.descriptor)
        return PosixResult(ctx, -1);
    const auto level = static_cast<int>(args.Next()), name = static_cast<int>(args.Next());
    const auto option = SocketOption(level, name);
    if (!option)
        return Fail(ctx, ENOPROTOOPT);
    const auto address = args.Next(), size_arg = args.Next();
    const auto length = Set ? size_arg : mem.Read<uint32_t>(size_arg);
    if (length > 4096)
        return Fail(ctx, EINVAL);
    if (option->timeval) {
        timeval value{};
        if constexpr (Set) {
            if (length < 2 * mem.width())
                return Fail(ctx, EINVAL);
            value.tv_sec = SignedWord(mem, mem.ReadWord(address));
            value.tv_usec = SignedWord(mem, mem.ReadWord(address + mem.width()));
#ifdef __EMSCRIPTEN__
            if (IsBrowserSocket(fd)) {
                std::array fields{static_cast<double>(value.tv_sec), static_cast<double>(value.tv_usec)};
                return PosixResult(ctx, BrowserResult(BrowserTimeout(fd, true, name == 21, fields.data())));
            }
#endif
            PosixResult(ctx, setsockopt(fd, option->level, option->name, &value, sizeof(value)));
        } else {
            socklen_t size = sizeof(value);
#ifdef __EMSCRIPTEN__
            if (IsBrowserSocket(fd)) {
                std::array<double, 2> fields{};
                if (BrowserResult(BrowserTimeout(fd, false, name == 21, fields.data())) < 0)
                    return PosixResult(ctx, -1);
                value.tv_sec = fields[0];
                value.tv_usec = fields[1];
            } else
#endif
            if (getsockopt(fd, option->level, option->name, &value, &size))
                return PosixResult(ctx, -1);
            if (length < 2 * mem.width())
                return Fail(ctx, EINVAL);
            mem.WriteWord(address, value.tv_sec);
            mem.WriteWord(address + mem.width(), value.tv_usec);
            mem.Write<uint32_t>(size_arg, 2 * mem.width());
        }
    } else {
#ifdef __EMSCRIPTEN__
        if (IsBrowserSocket(fd)) {
            std::array<int32_t, 2> values{};
            const int count = level == 1 && name == 13 ? 2 : 1;
            const auto bytes = count * sizeof(values[0]);
            if (length < bytes) return Fail(ctx, EINVAL);
            if constexpr (Set) mem.Read(address, values.data(), bytes);
            const auto result = BrowserResult(BrowserOption(fd, Set, level, name, values.data(), count));
            if constexpr (!Set) {
                if (result == 0) {
                    mem.Write(address, values.data(), bytes);
                    mem.Write<uint32_t>(size_arg, bytes);
                }
            }
            return PosixResult(ctx, result);
        }
#endif
        std::array<uint8_t, 4096> data{};
        if constexpr (Set) {
            mem.Read(address, data.data(), length);
            PosixResult(ctx, setsockopt(fd, option->level, option->name, data.data(), length));
        } else {
            socklen_t size = length;
            if (getsockopt(fd, option->level, option->name, data.data(), &size))
                return PosixResult(ctx, -1);
            if (level == 1 && (name == 3 || name == 4) && size == 4) {
                int32_t native;
                std::memcpy(&native, data.data(), sizeof(native));
                const int32_t value = name == 3 ? GuestType(native) : GuestErrno(native);
                std::memcpy(data.data(), &value, sizeof(value));
            }
            mem.Write(address, data.data(), size);
            mem.Write<uint32_t>(size_arg, size);
        }
    }
}

int GuestGai(int error) {
    if (!error)
        return 0;
    if (error == EAI_AGAIN)
        return 2;
    if (error == EAI_BADFLAGS)
        return 3;
    if (error == EAI_FAIL)
        return 4;
    if (error == EAI_FAMILY)
        return 5;
    if (error == EAI_MEMORY)
        return 6;
    if (error == EAI_NONAME)
        return 8;
    if (error == EAI_SERVICE)
        return 9;
    if (error == EAI_SOCKTYPE)
        return 10;
    if (error == EAI_SYSTEM)
        return 11;
    if (error == EAI_OVERFLOW)
        return 14;
    return 4;
}

int AiFlags(int flags) {
    int result = 0;
    if (flags & 1)
        result |= AI_PASSIVE;
    if (flags & 2)
        result |= AI_CANONNAME;
    if (flags & 4)
        result |= AI_NUMERICHOST;
    if (flags & 8)
        result |= AI_NUMERICSERV;
    if (flags & 0x400)
        result |= AI_ADDRCONFIG;
    if (flags & 0x800)
        result |= AI_V4MAPPED;
    if (flags & 0x100)
        result |= AI_ALL;
    return result;
}

int LookupAddress(const char* node, const char* service, const addrinfo* hints, addrinfo** result,
                  [[maybe_unused]] wa_dbt* dbt = nullptr) {
#ifdef __EMSCRIPTEN__
    if (dbt ? dbt->bionic->browser_network : BrowserNetworkAvailable()) {
        addrinfo options = hints ? *hints : addrinfo{};
        // The proxy performs DNS in the host's network namespace.
        options.ai_flags &= ~AI_ADDRCONFIG;
        if (options.ai_family != AF_UNSPEC && options.ai_family != AF_INET && options.ai_family != AF_INET6)
            return EAI_FAMILY;
        std::array<uint8_t, 16> numeric{};
        if (!node || (options.ai_flags & AI_NUMERICHOST) ||
            inet_pton(AF_INET, node, numeric.data()) == 1 || inet_pton(AF_INET6, node, numeric.data()) == 1) {
            const int status = getaddrinfo(node, service, &options, result);
            if (!status && *result)
                (*result)->ai_canonname = options.ai_flags & AI_CANONNAME ? const_cast<char*>(node) : nullptr;
            return status;
        }
        uint16_t port = 0;
        if (service) {
            const std::string_view label(service);
            const auto parsed = std::from_chars(label.data(), label.data() + label.size(), port);
            if (parsed.ec != std::errc{} || parsed.ptr != label.data() + label.size()) {
                if (options.ai_flags & AI_NUMERICSERV) return EAI_NONAME;
                if (label == "http") service = "80", port = 80;
                else if (label == "https") service = "443", port = 443;
                else return EAI_SERVICE;
            }
        }
        const bool mapped = options.ai_family == AF_INET6 && (options.ai_flags & AI_V4MAPPED);
        const int family = options.ai_family == AF_INET ? 4 : options.ai_family == AF_INET6 && !mapped ? 6 : 0;
        std::array<char, 32 * (INET6_ADDRSTRLEN + IF_NAMESIZE)> addresses;
        const int length = dbt ? ResolveOnGuestThread(*dbt, node, port, family,
            std::span(addresses).first(addresses.size() - 1))
            : BrowserResolve(node, port, family, addresses.data(), addresses.size() - 1);
        if (length < 0) {
            const auto error = HostErrno(-length);
            if (error == ENOENT) return EAI_NONAME;
            if (error == EAGAIN || error == ETIMEDOUT) return EAI_AGAIN;
            errno = error;
            return EAI_SYSTEM;
        }
        if (!length) return EAI_NONAME;
        const bool only_v6 = mapped && !(options.ai_flags & AI_ALL) &&
                             std::memchr(addresses.data(), ':', length);
        addresses[length] = '\0';
        options.ai_flags |= AI_NUMERICHOST;
        auto** tail = result;
        for (auto* name = addresses.data(); name < addresses.data() + length;) {
            auto* next = std::strchr(name, '\n');
            if (next) *next = '\0';
            if (!only_v6 || std::strchr(name, ':')) {
                addrinfo* info = nullptr;
                const auto status = getaddrinfo(name, service, &options, &info);
                if (status) {
                    if (*result) freeaddrinfo(std::exchange(*result, nullptr));
                    return status;
                }
                info->ai_canonname = tail == result && (options.ai_flags & AI_CANONNAME) ?
                                     const_cast<char*>(node) : nullptr;
                // Emscripten returns one allocation per address.
                *tail = info;
                tail = &info->ai_next;
            }
            if (!next) break;
            name = next + 1;
        }
        return *result ? 0 : EAI_NONAME;
    }
#endif
    return getaddrinfo(node, service, hints, result);
}

enum class ResolverNetwork { Default, Handle, Id };

template <ResolverNetwork Network = ResolverNetwork::Default> void GetAddrInfo(wa_host_call_ctx_t& ctx) {
    auto& dbt = *ctx.dbt;
    const GuestMemory mem(ctx);
    CallReader args(ctx);
    const auto network = Network == ResolverNetwork::Handle ? args.Next(ArgKind::Long) : 0;
    const auto node_pointer = args.Next(), service_pointer = args.Next();
    const auto hints_pointer = args.Next();
    bool supported = SupportedNetwork(network);
    if constexpr (Network == ResolverNetwork::Id) {
        const uint32_t id = args.Next() & UINT32_C(0x7fffffff);
        args.Next(); // Android's per-network routing mark.
        supported = id == 0 || (id == kHostedNetworkId && HostedNetworkAvailable());
    }
    const auto result = args.Next();
    if (!result) {
        ctx.ret0 = GuestGai(EAI_FAIL);
        return;
    }
    if (!supported) {
#ifdef __EMSCRIPTEN__
        if (const auto request = std::exchange(CurrentThread(dbt)->dns_request, 0)) {
            CancelBrowserDns(request);
            CurrentThread(dbt)->wait = {};
        }
#endif
        mem.WriteWord(result, 0);
        SetErrno(dbt, GuestErrno(ENETUNREACH));
        ctx.ret0 = GuestGai(EAI_SYSTEM);
        return;
    }
    const auto node = node_pointer ? mem.String(node_pointer) : "";
    const auto service = service_pointer ? mem.String(service_pointer) : "";
    const auto pointers = AlignUp(20, mem.width());
    addrinfo hints{};
    if (hints_pointer) {
        hints.ai_flags = AiFlags(mem.Read<int32_t>(hints_pointer));
        hints.ai_family = HostFamily(mem.Read<int32_t>(hints_pointer + 4));
        hints.ai_socktype = HostType(mem.Read<int32_t>(hints_pointer + 8));
        hints.ai_protocol = mem.Read<int32_t>(hints_pointer + 12);
    }
    addrinfo* first = nullptr;
    const auto code = LookupAddress(node_pointer ? node.c_str() : nullptr,
        service_pointer ? service.c_str() : nullptr, hints_pointer ? &hints : nullptr, &first, &dbt);
    ctx.ret0 = GuestGai(code);
    if (code == EAI_SYSTEM)
        SetErrno(dbt, GuestErrno(errno));
    mem.WriteWord(result, 0);
    if (code)
        return;
    const std::unique_ptr<addrinfo, decltype(&freeaddrinfo)> release(first, freeaddrinfo);
    const auto struct_size = pointers + 3 * mem.width();
    auto link = result;
    std::vector<uint64_t> allocations;
    try {
        for (auto* item = first; item; item = item->ai_next) {
            const auto name_size = item->ai_canonname ? std::strlen(item->ai_canonname) + 1 : 0;
            GuestBuffer storage(dbt, struct_size + item->ai_addrlen + name_size);
            const auto address = storage.address;
            const auto sockaddr = address + struct_size;
            const auto canon = name_size ? sockaddr + item->ai_addrlen : 0;
            mem.Write<int32_t>(address, hints_pointer ? mem.Read<int32_t>(hints_pointer) : 0);
            mem.Write<int32_t>(address + 4, GuestFamily(item->ai_family));
            mem.Write<int32_t>(address + 8, GuestType(item->ai_socktype));
            mem.Write<int32_t>(address + 12, item->ai_protocol);
            mem.Write<uint32_t>(address + 16, item->ai_addrlen);
            mem.WriteWord(address + pointers, canon);
            mem.WriteWord(address + pointers + mem.width(), sockaddr);
            if (canon)
                mem.Write(canon, item->ai_canonname, name_size);
            Address::Write(mem, sockaddr, item->ai_addr, item->ai_addrlen, item->ai_addrlen);
            mem.WriteWord(address + pointers + 2 * mem.width(), 0);
            mem.WriteWord(link, address);
            link = address + pointers + 2 * mem.width();
            allocations.push_back(address);
            storage.address = 0;
        }
    } catch (...) {
        for (const auto address : allocations)
            FreeGuest(dbt, address);
        mem.WriteWord(result, 0);
        throw;
    }
}

void SetSocketNetwork(wa_host_call_ctx_t& ctx) {
    CallReader args(ctx);
    const auto network = args.Next(ArgKind::Long);
    const auto fd = NetworkFd(*ctx.dbt, args.Next());
    if (!fd.descriptor) return PosixResult(ctx, -1);
    if (!SupportedNetwork(network)) return Fail(ctx, ENETUNREACH);
    // The descriptor already uses the sole hosted route.
#ifdef __EMSCRIPTEN__
    if (IsBrowserSocket(fd)) return;
#endif
    int type;
    socklen_t size = sizeof(type);
    PosixResult(ctx, getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &size));
}

uint64_t HostErrnoAddress(wa_dbt& dbt, const GuestMemory& mem) {
    auto& address = CurrentThread(dbt)->host_errno_address;
    if (!address) {
        address = AllocateGuest(dbt, sizeof(int32_t));
        if (!address) throw GuestFault{WA_ERR_NOMEM};
        mem.Write<int32_t>(address, 0);
    }
    return address;
}

void HostErrno(wa_host_call_ctx_t& ctx) {
    ctx.ret0 = HostErrnoAddress(*ctx.dbt, GuestMemory(ctx));
}

void GetHostByName(wa_host_call_ctx_t& ctx) {
    auto& dbt = *ctx.dbt;
    const GuestMemory mem(ctx);
    const auto name = mem.String(ctx.args[0]);
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_CANONNAME;
    addrinfo* results = nullptr;
    const auto error = LookupAddress(name.c_str(), nullptr, &hints, &results);
    if (error) {
        int32_t host_error = 3; // NO_RECOVERY
        if (error == EAI_AGAIN) host_error = 2;
        if (error == EAI_NONAME) host_error = 1;
#if defined(EAI_NODATA)
        if (error == EAI_NODATA) host_error = 4;
#endif
        if (error == EAI_SYSTEM || error == EAI_MEMORY) {
            SetErrno(dbt, GuestErrno(error == EAI_MEMORY ? ENOMEM : errno));
            host_error = -1; // NETDB_INTERNAL
        }
        mem.Write<int32_t>(HostErrnoAddress(dbt, mem), host_error);
        return;
    }
    const std::unique_ptr<addrinfo, decltype(&freeaddrinfo)> resolved(results, freeaddrinfo);
    std::vector<in_addr> addresses;
    for (auto* item = results; item; item = item->ai_next) {
        if (item->ai_family == AF_INET && item->ai_addrlen >= sizeof(sockaddr_in))
            addresses.push_back(reinterpret_cast<const sockaddr_in*>(item->ai_addr)->sin_addr);
    }
    if (addresses.empty()) {
        mem.Write<int32_t>(HostErrnoAddress(dbt, mem), 4); // NO_DATA
        return;
    }

    const std::string_view canon = results->ai_canonname ? results->ai_canonname : name.c_str();
    const auto word = mem.width();
    const auto header = 3 * word + 2 * sizeof(int32_t);
    const auto pointers = (2 + addresses.size()) * word;
    GuestBuffer entry(dbt, header + pointers + addresses.size() * sizeof(in_addr) + canon.size() + 1);
    const auto aliases = entry.address + header;
    const auto list = aliases + word;
    const auto bytes = list + (addresses.size() + 1) * word;
    const auto label = bytes + addresses.size() * sizeof(in_addr);
    mem.WriteWord(entry.address, label);
    mem.WriteWord(entry.address + word, aliases);
    mem.Write<int32_t>(entry.address + 2 * word, GuestFamily(AF_INET));
    mem.Write<int32_t>(entry.address + 2 * word + sizeof(int32_t), sizeof(in_addr));
    mem.WriteWord(entry.address + header - word, list);
    mem.WriteWord(aliases, 0);
    for (size_t i = 0; i < addresses.size(); ++i)
        mem.WriteWord(list + i * word, bytes + i * sizeof(in_addr));
    mem.WriteWord(list + addresses.size() * word, 0);
    mem.Write(bytes, addresses.data(), addresses.size() * sizeof(in_addr));
    mem.Write(label, canon.data(), canon.size() + 1);
    FreeGuest(dbt, std::exchange(CurrentThread(dbt)->host_entry, entry.address));
    ctx.ret0 = std::exchange(entry.address, 0);
}

void FreeAddrInfo(wa_host_call_ctx_t& ctx) {
    const GuestMemory mem(ctx);
    const auto next = AlignUp(20, mem.width()) + 2 * mem.width();
    for (auto address = ctx.args[0]; address && ctx.dbt->heap.ContainsPageAllocation(address);) {
        const auto link = mem.ReadWord(address + next);
        FreeGuest(*ctx.dbt, address);
        address = link;
    }
}

void GaiError(wa_host_call_ctx_t& ctx) {
    const char* errors[] = {"Success",
                            "Address family for hostname not supported",
                            "Temporary failure in name resolution",
                            "Invalid flags",
                            "Non-recoverable failure in name resolution",
                            "Address family not supported",
                            "Memory allocation failure",
                            "No address associated with hostname",
                            "Name or service not known",
                            "Service not supported for socket type",
                            "Socket type not supported",
                            "System error",
                            "Invalid hints",
                            "Protocol not supported",
                            "Buffer overflow"};
    ctx.ret0 = InternString(*ctx.dbt, ctx.args[0] < std::size(errors) ? errors[ctx.args[0]]
                                                                      : "Unknown address error");
}

void GetNameInfo(wa_host_call_ctx_t& ctx) {
    const GuestMemory mem(ctx);
    CallReader args(ctx);
    const auto addr = args.Next(), length = args.Next(), host = args.Next(), hostlen = args.Next();
    const auto service = args.Next(), servlen = args.Next(), flags = args.Next();
    std::array<char, NI_MAXHOST> host_text;
    std::array<char, NI_MAXSERV> service_text;
    Address address;
    if (!address.Read(mem, addr, length)) {
        ctx.ret0 = 5;
        return;
    }
    int translated = 0;
    if (flags & 1)
        translated |= NI_NOFQDN;
    if (flags & 2)
        translated |= NI_NUMERICHOST;
    if (flags & 4)
        translated |= NI_NAMEREQD;
    if (flags & 8)
        translated |= NI_NUMERICSERV;
    if (flags & 16)
        translated |= NI_DGRAM;
    const int result = getnameinfo(address.data(), address.size, host ? host_text.data() : nullptr,
                                   std::min<uint64_t>(hostlen, host_text.size()),
                                   service ? service_text.data() : nullptr,
                                   std::min<uint64_t>(servlen, service_text.size()), translated);
    ctx.ret0 = GuestGai(result);
    if (result == EAI_SYSTEM)
        SetErrno(*ctx.dbt, GuestErrno(errno));
    if (!result) {
        if (host)
            mem.Write(host, host_text.data(), std::strlen(host_text.data()) + 1);
        if (service)
            mem.Write(service, service_text.data(), std::strlen(service_text.data()) + 1);
    }
}

template <bool Parse> void Inet(wa_host_call_ctx_t& ctx) {
    const GuestMemory mem(ctx);
    const auto family = HostFamily(ctx.args[0]);
    if (family != AF_INET && family != AF_INET6) {
        SetErrno(*ctx.dbt, GuestErrno(EAFNOSUPPORT));
        if constexpr (Parse)
            ctx.ret0 = UINT64_MAX;
        return;
    }
    std::array<uint8_t, 16> numeric{};
    const auto size = family == AF_INET ? 4 : 16;
    if constexpr (Parse) {
        const auto text = mem.String(ctx.args[1]);
        const auto result = inet_pton(family, text.c_str(), numeric.data());
        if (result == 1)
            mem.Write(ctx.args[2], numeric.data(), size);
        PosixResult(ctx, result);
    } else {
        std::array<char, INET6_ADDRSTRLEN> text;
        mem.Read(ctx.args[1], numeric.data(), size);
        if (!inet_ntop(family, numeric.data(), text.data(),
                       std::min<uint64_t>(ctx.args[3], text.size()))) {
            SetErrno(*ctx.dbt, GuestErrno(errno));
            return;
        }
        mem.Write(ctx.args[2], text.data(), std::strlen(text.data()) + 1);
        ctx.ret0 = ctx.args[2];
    }
}

void InetAddr(wa_host_call_ctx_t& ctx) {
    const auto text = GuestMemory(ctx).String(ctx.args[0]);
    ctx.ret0 = inet_addr(text.c_str());
}

void InetAton(wa_host_call_ctx_t& ctx) {
    const GuestMemory mem(ctx);
    const auto text = mem.String(ctx.args[0]);
    in_addr address{};
    ctx.ret0 = inet_aton(text.c_str(), &address);
    if (ctx.ret0 && ctx.args[1]) mem.Write<uint32_t>(ctx.args[1], address.s_addr);
}

void InetNtoa(wa_host_call_ctx_t& ctx) {
    in_addr address{.s_addr = static_cast<uint32_t>(ctx.args[0])};
    std::array<char, INET_ADDRSTRLEN> text;
    if (!inet_ntop(AF_INET, &address, text.data(), text.size()))
        SetErrno(*ctx.dbt, GuestErrno(errno));
    else
        ctx.ret0 = InternString(*ctx.dbt, text.data());
}

void ServiceByPort(wa_host_call_ctx_t& ctx) {
    const GuestMemory mem(ctx);
    const auto protocol = ctx.args[1] ? mem.String(ctx.args[1]) : "";
    const auto* item = getservbyport(ctx.args[0], ctx.args[1] ? protocol.c_str() : nullptr);
    if (!item)
        return;
    std::lock_guard lock(ctx.dbt->runtime_meta_mutex);
    auto& slot = ctx.dbt->bionic->servent;
    if (!slot)
        slot = AllocateGuest(*ctx.dbt, 32 * mem.width());
    if (!slot)
        throw GuestFault{WA_ERR_NOMEM};
    const auto width = mem.width();
    const auto aliases = slot + 4 * width;
    mem.WriteWord(slot, InternString(*ctx.dbt, item->s_name));
    mem.WriteWord(slot + width, aliases);
    mem.Write<int32_t>(slot + 2 * width, item->s_port);
    mem.WriteWord(slot + 3 * width, InternString(*ctx.dbt, item->s_proto));
    size_t count = 0;
    if (item->s_aliases)
        for (; count < 27 && item->s_aliases[count]; ++count)
            mem.WriteWord(aliases + count * width, InternString(*ctx.dbt, item->s_aliases[count]));
    mem.WriteWord(aliases + count * width, 0);
    ctx.ret0 = slot;
}

void InterfaceIndex(wa_host_call_ctx_t& ctx) {
    const auto name = GuestMemory(ctx).String(ctx.args[0]);
    const auto result = if_nametoindex(name.c_str());
    if (!result)
        SetErrno(*ctx.dbt, GuestErrno(errno));
    ctx.ret0 = result;
}

void InterfaceName(wa_host_call_ctx_t& ctx) {
    std::array<char, IF_NAMESIZE> name{};
    if (!if_indextoname(ctx.args[0], name.data())) {
        SetErrno(*ctx.dbt, GuestErrno(errno));
        return;
    }
    GuestMemory(ctx).Write(ctx.args[1], name.data(), std::strlen(name.data()) + 1);
    ctx.ret0 = ctx.args[1];
}

struct GuestMessage {
    wa_host_call_ctx_t& ctx;
    GuestMemory mem;
    uint64_t header;
    Address address;
    std::vector<iovec> vectors;
    std::vector<std::vector<uint8_t>> buffers;
    std::vector<uint64_t> locations;
    msghdr host{};
    uint64_t name, capacity;
    size_t size;

    GuestMessage(wa_host_call_ctx_t& ctx, uint64_t header) : ctx(ctx), mem(ctx), header(header) {}

    bool Load(bool write, size_t packet_limit = kPacketLimit) {
        const auto width = mem.width();
        size = width == 8 ? 56 : 28;
        name = mem.ReadWord(header);
        capacity = mem.Read<uint32_t>(header + width);
        const auto iov = mem.ReadWord(header + 2 * width), count = mem.ReadWord(header + 3 * width);
        const auto control = mem.ReadWord(header + 4 * width),
                   length = mem.ReadWord(header + 5 * width);
        if (count > 1024 || (write && control && length)) {
            errno = count > 1024 ? EINVAL : EOPNOTSUPP;
            return false;
        }
        if (name) {
            if (write && !address.Read(mem, name, capacity))
                return false;
            host.msg_name = address.data();
            host.msg_namelen = write ? address.size : sizeof(address.value);
        }
        vectors.resize(count);
        buffers.resize(count);
        locations.resize(count);
        size_t remaining = kPacketLimit;
        size_t capacity = packet_limit;
        for (size_t i = 0; i < count; ++i) {
            const auto entry = iov + i * 2 * width;
            const auto length = mem.ReadWord(entry + width);
            if (length > remaining || (write && length > capacity)) {
                errno = EMSGSIZE;
                return false;
            }
            remaining -= length;
            locations[i] = mem.ReadWord(entry);
            const auto copied = std::min<uint64_t>(capacity, length);
            capacity -= copied;
            buffers[i].resize(copied);
            vectors[i] = {buffers[i].data(), buffers[i].size()};
            if (write)
                mem.Read(locations[i], vectors[i].iov_base, length);
        }
        host.msg_iov = vectors.data();
        host.msg_iovlen = vectors.size();
        return true;
    }

    void Store(size_t received) {
        if (name) {
            Address::Write(mem, name, address.data(), host.msg_namelen,
                           std::min<uint64_t>(capacity, sizeof(address.value)));
            mem.Write<uint32_t>(header + mem.width(), host.msg_namelen);
        }
        mem.WriteWord(header + 5 * mem.width(), 0);
        int flags = 0;
        if (host.msg_flags & MSG_TRUNC)
            flags |= 0x20;
        if (host.msg_flags & MSG_CTRUNC)
            flags |= 0x8;
        if (host.msg_flags & MSG_EOR)
            flags |= 0x80;
        mem.Write<int32_t>(header + 6 * mem.width(), flags);
        for (size_t i = 0; i < vectors.size() && received; ++i) {
            const auto count = std::min(received, vectors[i].iov_len);
            mem.Write(locations[i], vectors[i].iov_base, count);
            received -= count;
        }
    }
};

template <bool Send, bool Multiple = false> void Message(wa_host_call_ctx_t& ctx) {
    const GuestMemory mem(ctx);
    const auto fd = SocketFd(*ctx.dbt, ctx.args[0]);
    if (!fd.descriptor)
        return PosixResult(ctx, -1);
    const auto flags = MessageFlags(ctx.args[Multiple ? 3 : 2]);
    const auto count = Multiple ? ctx.args[2] : 1;
    const size_t stride = mem.width() == 8 ? 64 : 32;
    if (count > 1024)
        return Fail(ctx, EINVAL);
#ifdef __EMSCRIPTEN__
    const bool browser = IsBrowserSocket(fd);
    const auto socket = GuestSocketOf(fd.descriptor);
    const bool datagram = socket && (*socket)->Datagram();
    const auto packet_limit = datagram ? kUdpPayload : kPacketLimit;
#else
    constexpr auto packet_limit = kPacketLimit;
#endif
    for (uint64_t i = 0; i < count; ++i) {
        const auto header = ctx.args[1] + i * stride;
        GuestMessage message(ctx, header);
        if (!message.Load(Send, packet_limit)) {
            if (!i)
                PosixResult(ctx, -1);
            return;
        }
        ssize_t received;
#ifdef __EMSCRIPTEN__
        if (browser) {
            size_t size = 0;
            for (const auto& buffer : message.buffers) size += buffer.size();
            std::vector<uint8_t> data(size);
            const auto guest_flags = ctx.args[Multiple ? 3 : 2] | (i ? 0x40 : 0);
            if constexpr (Send) {
                auto target = data.begin();
                for (const auto& buffer : message.buffers) target = std::ranges::copy(buffer, target).out;
                received = TransferBrowser<true>(*ctx.dbt, fd, data, guest_flags,
                                                message.name ? &message.address : nullptr);
            } else {
                bool truncated = false;
                received = TransferBrowser<false>(*ctx.dbt, fd, data, guest_flags, nullptr,
                                                 datagram && message.name ? &message.address : nullptr, &truncated);
                if (received >= 0) {
                    const auto* source = data.data();
                    size_t remaining = std::min<size_t>(received, data.size());
                    for (auto& buffer : message.buffers) {
                        if (!remaining) break;
                        const auto copied = std::min(remaining, buffer.size());
                        if (copied) std::memcpy(buffer.data(), source, copied);
                        source += copied;
                        remaining -= copied;
                    }
                    if (datagram) {
                        message.host.msg_namelen = message.address.size;
                        if (truncated) message.host.msg_flags |= MSG_TRUNC;
                    } else if (message.name && ReadBrowserEndpoint(fd, true, message.address) == 0)
                        message.host.msg_namelen = message.address.size;
                    else message.host.msg_namelen = 0;
                }
            }
        } else
#endif
        do {
            received = Send ? sendmsg(fd, &message.host, flags | (i ? MSG_DONTWAIT : 0))
                            : recvmsg(fd, &message.host, flags | (i ? MSG_DONTWAIT : 0));
        } while (RetrySocketIo(*ctx.dbt, fd, received, Send, ctx.args[Multiple ? 3 : 2] | (i ? 0x40 : 0)));
        if (received < 0) {
            if (!i)
                PosixResult(ctx, received);
            return;
        }
        if constexpr (!Send)
            message.Store(received);
        if constexpr (Multiple) {
            mem.Write<uint32_t>(header + message.size, received);
            ++ctx.ret0;
        } else {
            ctx.ret0 = received;
        }
    }
}

void CmsgNext(wa_host_call_ctx_t& ctx) {
    const GuestMemory mem(ctx);
    const auto header = ctx.args[0], current = ctx.args[1];
    const auto width = mem.width();
    const auto control = mem.ReadWord(header + 4 * width);
    const auto size = mem.ReadWord(header + 5 * width);
    const auto minimum = width + 8;
    if (!control || current < control || size > UINT32_MAX || current - control > size ||
        minimum > size - (current - control))
        return;
    const auto length = mem.ReadWord(current);
    if (length < minimum || length > size - (current - control))
        return;
    const auto next = current + AlignUp(length, width);
    if (next - control <= size && minimum <= size - (next - control))
        ctx.ret0 = next;
}

template <auto F> void PairInts(wa_host_call_ctx_t& ctx) {
    const auto fd = NetworkFd(*ctx.dbt, ctx.args[0]);
    if (!fd.descriptor) return PosixResult(ctx, -1);
#ifdef __EMSCRIPTEN__
    if (IsBrowserSocket(fd)) {
        if constexpr (F == ::shutdown)
            return PosixResult(ctx, BrowserResult(BrowserShutdown(fd, ctx.args[1])));
        else if (const auto socket = GuestSocketOf(fd.descriptor))
            return PosixResult(ctx, BrowserResult(Network().Listen(**socket, ctx.args[1])));
        else return PosixResult(ctx, BrowserResult(BrowserListen(fd, ctx.args[1])));
    }
#endif
    PosixResult(ctx, F(fd, ctx.args[1]));
}

} // namespace

#ifdef __EMSCRIPTEN__
bool BrowserSocketsEnabled() {
    if (!BrowserNetworkAvailable()) return false;
    Network().Start();
    return true;
}
bool BrowserNetworkClosed() { return BrowserNetworkIsClosed(); }
const uint32_t* BrowserGuestNetworkSignal() { return Network().Signal(); }

int32_t BrowserNetworkSignal() { return LoadClientSignal(); }

BrowserEventLoopTurn::BrowserEventLoopTurn()
    : previous_(std::exchange(yield_to_browser_at, Clock::now() + kBrowserTurn)) {}

BrowserEventLoopTurn::~BrowserEventLoopTurn() { yield_to_browser_at = previous_; }

bool BrowserEventLoopTurn::Active() noexcept { return yield_to_browser_at != kNoDeadline; }

void YieldToBrowserIfNeeded() {
    if (yield_to_browser_at == kNoDeadline || Clock::now() < yield_to_browser_at) return;
    YieldForegroundToBrowser();
    yield_to_browser_at = Clock::now() + kBrowserTurn;
}

void WaitForBrowserNetwork(wa_dbt& dbt, int32_t observed, Deadline until) {
    using namespace std::chrono;
    auto* workers = dbt.native_workers.get();
    // A handoff can arrive after the scheduler last checked the queue. Observe
    // the sequence first so a later enqueue invalidates the JS wait.
    const auto foreground_observed = workers ? workers->ObserveForegroundSignal() : 0;
    if (workers && workers->HasForegroundWork(!dbt.defer_callbacks)) return;
    YieldToBrowserIfNeeded();
    // Bound the wait so guest timers and codec rings are revisited as well.
    const auto now = Clock::now();
    if (until <= now) return;
    const auto delay = duration<double, std::milli>(std::min(until - now, Clock::duration(8ms))).count();
    if (BrowserEventLoopTurn::Active())
        WaitOnClientSignalAsync(observed, delay, workers ? workers->ForegroundSignal() : nullptr, foreground_observed);
    else if (!wa_kern_is_ui_thread()) WaitOnClientSignal(observed, delay);
}

bool BrowserDnsReady(uint32_t request) { return Network().DnsReady(request); }

void CancelBrowserDns(uint32_t request) { Network().CancelDns(request); }

bool IsBrowserHostFd(int fd) { return IsBrowserSocket(fd); }

void PumpBrowserGuestNetwork() { Network().Pump(); }

void PumpBrowserSocketReadiness() {
    PumpBrowserReadiness();
    PumpBrowserGuestNetwork();
}

Deadline BrowserDescriptorDeadline(const fd::DescriptorPtr& descriptor, bool sending) {
    return GuestSocketOf(descriptor) ? SocketDeadline({descriptor, -1}, sending) : kNoDeadline;
}

extern "C" EMSCRIPTEN_KEEPALIVE void wa_bionic_browser_socket_ready(void* context, uint32_t events,
                                                                      uint32_t pulses, int local) {
    const auto* backend = static_cast<fd::PosixFd*>(context);
    fd::notify(backend->descriptor.lock(), events, pulses, local != 0);
}

void BindBrowserFd(const fd::DescriptorPtr& descriptor) {
    auto* backend = fd::posix_fd(descriptor);
    backend->descriptor = descriptor;
    backend->detach = [](int fd, void* context) { SetBrowserFdNotifier(fd, context, 0); };
    SetBrowserFdNotifier(backend->fd, backend, 1);
}
#endif

bool RetrySocketIo(wa_dbt& dbt, const HostFdRef& fd, int64_t result, bool sending, unsigned flags,
                   std::optional<uint32_t> observed) {
    auto& thread = *CurrentThread(dbt);
    const auto host = fd::posix_fd(fd.descriptor);
#ifdef __EMSCRIPTEN__
    const auto socket = GuestSocketOf(fd.descriptor);
    const bool browser = (host && host->detach) || socket;
    const bool atomic_write = sending && socket && (*socket)->Datagram();
#else
    const bool browser = host && host->detach;
    constexpr bool atomic_write = false;
#endif
#ifdef __EMSCRIPTEN__
    if (result > 0 && browser) {
        if (sending) RefreshEpollNotifications(dbt);
        else if (!(flags & 0x2) && dbt.bionic->browser_network) NoteBrowserSocketRead(dbt);
    }
#endif
    int64_t next = -1;
    if (host && !browser && result >= 0) fd::refresh(*fd.descriptor, next);
    if ((host || browser) && result < 0 && errno == EAGAIN && !(flags & 0x40) &&
        !(fd.descriptor->flags.load(std::memory_order_acquire) & WA_O_NONBLOCK)) {
        if (browser && fd.descriptor->closed.load(std::memory_order_acquire)) {
            FinishFdWait(thread);
            errno = EBADF;
            return false;
        }
        if (thread.io_deadline == Deadline{}) thread.io_deadline = SocketDeadline(fd, sending);
        if (Clock::now() < thread.io_deadline) {
            const auto epoch = observed.value_or(fd.descriptor->epoch.load());
            const auto interest = sending ? WA_EPOLLOUT : WA_EPOLLIN;
            if (browser && !atomic_write && !(flags & 0x100)) {
                std::lock_guard lock(fd.descriptor->ready_mutex);
                if (fd.descriptor->mask & (interest | fd::kAlways)) return true;
            }
            next = browser ? -1 : wa::deadline_ns(fd::kSampleIntervalNs);
            const auto error = ParkFd(dbt, WaitKind::Io, fd.descriptor, epoch, thread.io_deadline, next);
            if (!error) return true;
            const auto host_error = error == GuestErrno(ETIMEDOUT) ? EAGAIN : HostErrno(error);
            FinishFdWait(thread);
            errno = host_error;
            return false;
        }
        errno = EAGAIN;
    }
    FinishFdWait(thread);
    return false;
}

bool HostedNetworkAvailable() {
#ifdef __EMSCRIPTEN__
    return Network().Signal() ? Network().Connected() : BrowserNetworkConnected();
#else
    ifaddrs* first = nullptr;
    if (getifaddrs(&first)) return false;
    const std::unique_ptr<ifaddrs, decltype(&freeifaddrs)> addresses(first, freeifaddrs);
    for (const auto* entry = first; entry; entry = entry->ifa_next) {
        if (!entry->ifa_addr || (entry->ifa_flags & (IFF_UP | IFF_LOOPBACK)) != IFF_UP) continue;
        const auto family = entry->ifa_addr->sa_family;
        if (family == AF_INET || family == AF_INET6) return true;
    }
    return false;
#endif
}

int ResolveHostedAddress(const char* name, const char* service, const addrinfo* hints, addrinfo** result) {
    return LookupAddress(name, service, hints, result);
}

int OpenHostedStreamSocket(const sockaddr* address, size_t size) {
    const int family = address->sa_family;
    int fd;
    int result;
#ifdef __EMSCRIPTEN__
    if (!BrowserNetworkConnected() || size > sizeof(sockaddr_storage)) {
        errno = ENETDOWN;
        return -1;
    }
    fd = OpenBrowserSocket(family, 0x80800);
    if (fd < 0) return -1;
    Address endpoint;
    std::memcpy(&endpoint.value, address, size);
    endpoint.size = size;
    result = SetBrowserAddress({{}, fd}, endpoint);
#else
    fd = socket(family, SOCK_STREAM, IPPROTO_TCP);
    if (fd < 0) return -1;
    SocketFlags(fd, 0x80800);
    result = connect(fd, address, static_cast<socklen_t>(size));
#endif
    if (result == 0 || errno == EINPROGRESS || errno == EALREADY) return fd;
    const int error = errno;
    close(fd);
    errno = error;
    return -1;
}

int FinishHostedStreamSocket(int fd) {
    pollfd ready{.fd = fd, .events = POLLOUT, .revents = 0};
    const int result = poll(&ready, 1, 0);
    if (result <= 0) return result;
    int32_t error = 0;
#ifdef __EMSCRIPTEN__
    if (IsBrowserSocket(fd)) {
        if (BrowserResult(JsBrowserOption(fd, 0, 1, 4, &error, 1)) < 0) return -1;
        if (error) error = HostErrno(error);
    } else
#endif
    {
        socklen_t size = sizeof(error);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &size) < 0) return -1;
    }
    if (error == 0) return 1;
    errno = error;
    return -1;
}

int SetHostedStreamSocketOption(int fd, int level, int option, int value) {
#ifdef __EMSCRIPTEN__
    int guest_level = 1;
    int guest_option;
    if (level == IPPROTO_TCP && option == TCP_NODELAY) {
        guest_level = 6;
        guest_option = 1;
    } else if (level == SOL_SOCKET && option == SO_KEEPALIVE) guest_option = 9;
    else if (level == SOL_SOCKET && option == SO_SNDBUF) guest_option = 7;
    else if (level == SOL_SOCKET && option == SO_RCVBUF) guest_option = 8;
    else if (level == SOL_SOCKET && option == SO_REUSEADDR) guest_option = 2;
    else {
        errno = ENOPROTOOPT;
        return -1;
    }
    return BrowserResult(JsBrowserOption(fd, 1, guest_level, guest_option, &value, 1));
#else
    return setsockopt(fd, level, option, &value, sizeof(value));
#endif
}

int ShutdownHostedStreamSocket(int fd, int how) {
#ifdef __EMSCRIPTEN__
    return BrowserResult(JsBrowserShutdown(fd, how));
#else
    return shutdown(fd, how);
#endif
}

void RegisterNetwork(wa_dbt& dbt) {
    const Builtin c[] = {
        {"socket", Dispatch<Socket<false>>},
        {"socketpair", Dispatch<Socket<true>>},
        {"connect", Dispatch<SetAddress<false>>},
        {"bind", Dispatch<SetAddress<true>>},
        {"listen", Dispatch<PairInts<::listen>>},
        {"shutdown", Dispatch<PairInts<::shutdown>>},
        {"accept", Dispatch<GetAddress<Addr::Accept>>},
        {"accept4", Dispatch<GetAddress<Addr::Accept4>>},
        {"getsockname", Dispatch<GetAddress<Addr::Local>>},
        {"getpeername", Dispatch<GetAddress<Addr::Peer>>},
        {"send", Dispatch<Transfer<Packet::Send>>},
        {"recv", Dispatch<Transfer<Packet::Receive>>},
        {"sendto", Dispatch<Transfer<Packet::SendTo>>},
        {"recvfrom", Dispatch<Transfer<Packet::ReceiveFrom>>},
        {"setsockopt", Dispatch<Options<true>>},
        {"getsockopt", Dispatch<Options<false>>},
        {"getaddrinfo", Dispatch<GetAddrInfo<>>},
        {"android_getaddrinfofornet", Dispatch<GetAddrInfo<ResolverNetwork::Id>>},
        {"gethostbyname", Dispatch<GetHostByName>},
        {"__get_h_errno", Dispatch<HostErrno>},
        {"getifaddrs", Dispatch<GetInterfaces>},
        {"freeifaddrs", Dispatch<FreeInterfaces>},
        {"freeaddrinfo", Dispatch<FreeAddrInfo>},
        {"getnameinfo", Dispatch<GetNameInfo>},
        {"gai_strerror", Dispatch<GaiError>},
        {"inet_addr", Dispatch<InetAddr>},
        {"inet_aton", Dispatch<InetAton>},
        {"inet_ntoa", Dispatch<InetNtoa>},
        {"inet_pton", Dispatch<Inet<true>>},
        {"inet_ntop", Dispatch<Inet<false>>},
        {"getservbyport", Dispatch<ServiceByPort>},
        {"if_nametoindex", Dispatch<InterfaceIndex>},
        {"if_indextoname", Dispatch<InterfaceName>},
        {"sendmsg", Dispatch<Message<true>>},
        {"sendmmsg", Dispatch<Message<true, true>>},
        {"recvmsg", Dispatch<Message<false>>},
        {"recvmmsg", Dispatch<Message<false, true>>},
        {"__cmsg_nxthdr", Dispatch<CmsgNext>},
    };
    Register(dbt, "libc.so", c);
    const Builtin android[] = {
        {"android_getaddrinfofornetwork", Dispatch<GetAddrInfo<ResolverNetwork::Handle>>},
        {"android_setsocknetwork", Dispatch<SetSocketNetwork>},
    };
    Register(dbt, "libandroid.so", android);
    const auto any = AllocateGuest(dbt, 32);
    if (!any)
        throw GuestFault{WA_ERR_NOMEM};
    const std::array<uint8_t, 16> loopback{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
    GuestMemory(dbt.mmu, dbt.arch).Write(any + 16, loopback.data(), loopback.size());
    CheckGuest(RegisterData(dbt, "libc.so", "in6addr_any", any));
    CheckGuest(RegisterData(dbt, "libc.so", "in6addr_loopback", any + 16));
}

} // namespace wa::dbt
