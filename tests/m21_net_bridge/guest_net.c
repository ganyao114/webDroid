#define _GNU_SOURCE
#include <android/multinetwork.h>
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

#define CHECK(condition) do { if (!(condition)) return __LINE__; } while (0)

static int poll_for(int fd, short events) {
    struct pollfd poll_fd = { .fd = fd, .events = events };
    return poll(&poll_fd, 1, 3000) == 1 ? poll_fd.revents : 0;
}

static void* wake_reader(void* fd) {
    return write(*(int*)fd, "w", 1) == 1 ? NULL : fd;
}

struct epoll_watch {
    int epoll_fd, read_fd, write_fd;
};

static void* add_epoll_watch(void* arg) {
    const struct epoll_watch* watch = arg;
    struct epoll_event event = { .events = EPOLLIN, .data.fd = watch->read_fd };
    if (epoll_ctl(watch->epoll_fd, EPOLL_CTL_ADD, watch->read_fd, &event) < 0) return arg;
    return write(watch->write_fd, "w", 1) == 1 ? NULL : arg;
}

int wa_guest_http(int port, int unused_port) {
    const net_handle_t hosted_network = (UINT64_C(100) << 32) | UINT64_C(0xcafed00d);
    struct pollfd ignored = { .fd = -1, .events = POLLIN, .revents = POLLNVAL };
    CHECK(poll(&ignored, 1, 0) == 0 && ignored.revents == 0);
    // Cronet uses a local socketpair to wake its poll loop.
    int wakeup[2];
    char token;
    CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, wakeup) == 0);
    CHECK(write(wakeup[0], "w", 1) == 1 && (poll_for(wakeup[1], POLLIN) & POLLIN));
    CHECK(read(wakeup[1], &token, 1) == 1 && token == 'w');
    CHECK(close(wakeup[0]) == 0 && read(wakeup[1], &token, 1) == 0 && close(wakeup[1]) == 0);

    pthread_t writer;
    void* result;
    CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, wakeup) == 0);
    const struct epoll_watch watch = { epoll_create1(0), wakeup[1], wakeup[0] };
    struct epoll_event ready;
    CHECK(watch.epoll_fd >= 0 && pthread_create(&writer, NULL, add_epoll_watch, (void*)&watch) == 0);
    CHECK(epoll_wait(watch.epoll_fd, &ready, 1, 3000) == 1 && ready.data.fd == watch.read_fd);
    CHECK(pthread_join(writer, &result) == 0 && result == NULL);
    CHECK(close(watch.epoll_fd) == 0 && close(wakeup[0]) == 0 && close(wakeup[1]) == 0);

    const struct timeval receive_timeout = { .tv_usec = 100000 };
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, wakeup) == 0);
    CHECK(setsockopt(wakeup[1], SOL_SOCKET, SO_RCVTIMEO, &receive_timeout, sizeof(receive_timeout)) == 0);
    CHECK(pthread_create(&writer, NULL, wake_reader, &wakeup[0]) == 0);
    CHECK(read(wakeup[1], &token, 1) == 1 && token == 'w');
    CHECK(pthread_join(writer, &result) == 0 && result == NULL);
    CHECK(close(wakeup[0]) == 0 && close(wakeup[1]) == 0);

    // A media cache can serve TCP connections to other threads in the guest.
    const int listener = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    struct sockaddr_in local = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    socklen_t local_size = sizeof(local);
    CHECK(listener >= 0 && bind(listener, (struct sockaddr*)&local, local_size) == 0);
    CHECK(getsockname(listener, (struct sockaddr*)&local, &local_size) == 0 && local.sin_port != 0);
    CHECK(listen(listener, 2) == 0);
    CHECK(accept(listener, NULL, NULL) == -1 && errno == EAGAIN);
    const int client = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(client >= 0 && connect(client, (struct sockaddr*)&local, local_size) == 0);
    CHECK(poll_for(listener, POLLIN) & POLLIN);
    const int accepted = accept4(listener, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
    CHECK(accepted >= 0 && (fcntl(accepted, F_GETFL) & O_NONBLOCK));
    CHECK(write(client, "c", 1) == 1 && read(accepted, &token, 1) == 1 && token == 'c');
    CHECK(write(accepted, "s", 1) == 1 && read(client, &token, 1) == 1 && token == 's');
    CHECK(shutdown(client, SHUT_WR) == 0 && read(accepted, &token, 1) == 0);
    CHECK(close(client) == 0 && close(accepted) == 0 && close(listener) == 0);

    char service[8];
    snprintf(service, sizeof(service), "%d", port);
    struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM, .ai_flags = AI_CANONNAME };
    struct addrinfo* address = NULL;
    CHECK(android_getaddrinfofornetwork(hosted_network, "localhost", service, &hints, &address) == 0);
    CHECK(address && address->ai_family == AF_INET && address->ai_canonname);
    struct sockaddr_in peer = *(const struct sockaddr_in*)address->ai_addr;
    CHECK(ntohl(peer.sin_addr.s_addr) == INADDR_LOOPBACK && ntohs(peer.sin_port) == port);
    freeaddrinfo(address);

    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    CHECK(fd >= 0);
    CHECK(android_setsocknetwork(hosted_network, fd) == 0);
    CHECK(android_setsocknetwork(hosted_network + (UINT64_C(1) << 32), fd) == -1 && errno == ENETUNREACH);
    CHECK(fcntl(fd, F_SETFL, O_NONBLOCK) == 0 && (fcntl(fd, F_GETFL) & O_NONBLOCK));
    int one = 1;
    CHECK(setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one)) == 0);
    CHECK(connect(fd, (struct sockaddr*)&peer, sizeof(peer)) == -1 && errno == EINPROGRESS);
    CHECK(poll_for(fd, POLLOUT) & POLLOUT);
    int option = -1;
    socklen_t size = sizeof(option);
    CHECK(getsockopt(fd, SOL_SOCKET, SO_ERROR, &option, &size) == 0 && option == 0);
    CHECK(getsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &option, &size) == 0 && option == 1);
    struct sockaddr_in endpoint;
    size = sizeof(endpoint);
    CHECK(getpeername(fd, (struct sockaddr*)&endpoint, &size) == 0 && size == sizeof(endpoint));
    CHECK(endpoint.sin_addr.s_addr == peer.sin_addr.s_addr && endpoint.sin_port == peer.sin_port);
    size = sizeof(endpoint);
    CHECK(getsockname(fd, (struct sockaddr*)&endpoint, &size) == 0 && endpoint.sin_port != 0);

    const int alias = dup(fd);
    CHECK(alias >= 0 && close(fd) == 0);
    fd = alias;
    char buffer[8192];
    CHECK(recv(fd, buffer, sizeof(buffer), 0) == -1 && errno == EAGAIN);
    int epoll_fd = epoll_create1(0);
    struct epoll_event event = { .events = EPOLLIN | EPOLLONESHOT, .data.u64 = UINT64_C(0x123456789abcdef0) };
    CHECK(epoll_fd >= 0 && epoll_ctl(epoll_fd, EPOLL_CTL_ADD, fd, &event) == 0);
    CHECK(epoll_wait(epoll_fd, &event, 1, 0) == 0);
    static const char request[] = "GET /media HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
    CHECK(sendto(fd, request, 16, MSG_NOSIGNAL, NULL, 0) == 16);
    CHECK(write(fd, request + 16, sizeof(request) - 17) == sizeof(request) - 17);
    CHECK(epoll_wait(epoll_fd, &event, 1, 3000) == 1 && (event.events & EPOLLIN));
    CHECK(event.data.u64 == UINT64_C(0x123456789abcdef0));
    CHECK(epoll_wait(epoll_fd, &event, 1, 0) == 0);
    CHECK(close(epoll_fd) == 0);
    fd_set readers;
    FD_ZERO(&readers);
    FD_SET(fd, &readers);
    struct timeval timeout = { .tv_sec = 3 };
    CHECK(select(fd + 1, &readers, NULL, NULL, &timeout) == 1 && FD_ISSET(fd, &readers));
    int queued = 0;
    CHECK(ioctl(fd, FIONREAD, &queued) == 0 && queued > 0);
    CHECK(recv(fd, buffer, 1, MSG_PEEK) == 1 && buffer[0] == 'H');

    int header_end = 0;
    size_t response = 0;
    const char end[] = "\r\n\r\n";
    unsigned reads = 0;
    for (;;) {
        CHECK(++reads < 10000);
        size = sizeof(endpoint);
        const ssize_t length = recvfrom(fd, buffer, sizeof(buffer), 0, (struct sockaddr*)&endpoint, &size);
        if (!length) break;
        if (length < 0) {
            CHECK(errno == EAGAIN && (poll_for(fd, POLLIN) & POLLIN));
            continue;
        }
        CHECK(endpoint.sin_port == peer.sin_port);
        for (ssize_t i = 0; i < length; ++i) {
            if (header_end < 4) {
                header_end = buffer[i] == end[header_end] ? header_end + 1 : buffer[i] == end[0];
            } else {
                CHECK((unsigned char)buffer[i] == (response & 0xff));
                ++response;
            }
        }
    }
    CHECK(response == 512 * 1024 + 33);
    CHECK(shutdown(fd, SHUT_WR) == 0 && close(fd) == 0);

    fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    CHECK(fd >= 0);
    peer.sin_port = htons(unused_port);
    CHECK(connect(fd, (struct sockaddr*)&peer, sizeof(peer)) == -1 && errno == EINPROGRESS);
    CHECK(poll_for(fd, POLLOUT) & POLLERR);
    size = sizeof(option);
    CHECK(getsockopt(fd, SOL_SOCKET, SO_ERROR, &option, &size) == 0 && option == ECONNREFUSED);
    CHECK(getsockopt(fd, SOL_SOCKET, SO_ERROR, &option, &size) == 0 && option == 0);
    CHECK(close(fd) == 0);
    return 0;
}

int wa_guest_open(int port) {
    const int fd = socket(AF_INET6, SOCK_STREAM, 0);
    if (fd < 0) return -errno;
    struct sockaddr_in6 address = { .sin6_family = AF_INET6, .sin6_port = htons(port) };
    if (inet_pton(AF_INET6, "::ffff:127.0.0.1", &address.sin6_addr) != 1 ||
        connect(fd, (struct sockaddr*)&address, sizeof(address)) < 0 || fcntl(fd, F_SETFL, O_NONBLOCK) < 0) {
        const int error = errno;
        close(fd);
        return -error;
    }
    return fd;
}

int wa_guest_dns(const char* name, struct in_addr* ip) {
    const struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM };
    struct addrinfo* address = NULL;
    const int status = getaddrinfo(name, NULL, &hints, &address);
    if (status) return status;
    const int ipv4 = address && address->ai_family == AF_INET &&
                     address->ai_addrlen == sizeof(struct sockaddr_in);
    if (ipv4) *ip = ((const struct sockaddr_in*)address->ai_addr)->sin_addr;
    freeaddrinfo(address);
    return ipv4 ? 0 : EAI_FAIL;
}

int wa_guest_send(int fd, const void* data, unsigned size) {
    const ssize_t sent = send(fd, data, size, MSG_NOSIGNAL);
    return sent < 0 ? -errno : sent;
}

int wa_guest_recv(int fd, void* data, unsigned size) {
    const ssize_t received = recv(fd, data, size, 0);
    return received < 0 ? -errno : received;
}

int wa_guest_close(int fd) { return close(fd); }

uint64_t wa_guest_return_argument(uint64_t value) { return value; }
