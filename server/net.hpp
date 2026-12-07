// Thin portability layer over BSD sockets / Winsock2.
#pragma once

#include <cstdint>
#include <string>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace net {

#ifdef _WIN32
using socket_t = SOCKET;
inline constexpr socket_t kInvalidSocket = INVALID_SOCKET;
using pollfd_t = WSAPOLLFD;
inline int poll_fds(pollfd_t* fds, std::size_t n, int timeout_ms) {
    return WSAPoll(fds, static_cast<ULONG>(n), timeout_ms);
}
inline void close_socket(socket_t s) { closesocket(s); }
inline bool would_block() {
    const int e = WSAGetLastError();
    return e == WSAEWOULDBLOCK || e == WSAEINTR;
}
inline int last_error() { return WSAGetLastError(); }
#else
using socket_t = int;
inline constexpr socket_t kInvalidSocket = -1;
using pollfd_t = ::pollfd;
inline int poll_fds(pollfd_t* fds, std::size_t n, int timeout_ms) {
    return ::poll(fds, static_cast<nfds_t>(n), timeout_ms);
}
inline void close_socket(socket_t s) { ::close(s); }
inline bool would_block() { return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR; }
inline int last_error() { return errno; }
#endif

// RAII process-wide socket library init.
struct System {
    System() {
#ifdef _WIN32
        WSADATA d;
        WSAStartup(MAKEWORD(2, 2), &d);
#else
        std::signal(SIGPIPE, SIG_IGN);
#endif
    }
    ~System() {
#ifdef _WIN32
        WSACleanup();
#endif
    }
};

inline bool set_nonblocking(socket_t s) {
#ifdef _WIN32
    u_long one = 1;
    return ioctlsocket(s, FIONBIO, &one) == 0;
#else
    const int flags = fcntl(s, F_GETFL, 0);
    return flags >= 0 && fcntl(s, F_SETFL, flags | O_NONBLOCK) == 0;
#endif
}

inline void set_nodelay(socket_t s) {
    int one = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof(one));
}

// Bind + listen on host:port. Returns kInvalidSocket on failure.
inline socket_t listen_tcp(const std::string& host, std::uint16_t port) {
    socket_t s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == kInvalidSocket) return s;
    int one = 1;
#ifdef _WIN32
    setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&one), sizeof(one));
#else
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
#endif
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (inet_pton(AF_INET, host.c_str(), &addr.sin_addr) != 1 ||
        ::bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 || ::listen(s, 64) != 0 ||
        !set_nonblocking(s)) {
        close_socket(s);
        return kInvalidSocket;
    }
    return s;
}

inline std::string peer_name(const sockaddr_in& a) {
    char buf[INET_ADDRSTRLEN] = {0};
    inet_ntop(AF_INET, &a.sin_addr, buf, sizeof(buf));
    return std::string(buf) + ":" + std::to_string(ntohs(a.sin_port));
}

}  // namespace net
