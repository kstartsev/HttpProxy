#include "net.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <sys/time.h>

#include <cerrno>
#include <charconv>
#include <chrono>
#include <csignal>
#include <memory>
#include <system_error>

namespace net {
namespace {
#ifdef MSG_NOSIGNAL
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;
#endif

}

std::string error_string(int err) { return std::generic_category().message(err); }

void ignore_sigpipe() {
    if (std::signal(SIGPIPE, SIG_IGN) == SIG_ERR) {
        throw std::system_error(errno, std::generic_category(), "signal SIGPIPE");
    }
}

bool parse_port(std::string_view text, std::uint16_t& port) {
    unsigned value = 0;
    const char* end = text.data() + text.size();
    auto [ptr, ec] = std::from_chars(text.data(), end, value);
    if (text.empty() || ec != std::errc() || ptr != end || value == 0 || value > 65535) {
        return false;
    }
    port = static_cast<std::uint16_t>(value);
    return true;
}

bool parse_ipv4_endpoint(std::string_view text, sockaddr_in& out) {
    const auto colon = text.rfind(':');
    if (colon == std::string_view::npos) return false;

    std::uint16_t port = 0;
    if (!parse_port(text.substr(colon + 1), port)) return false;

    const std::string host(text.substr(0, colon));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (::inet_pton(AF_INET, host.c_str(), &addr.sin_addr) != 1) return false;

    out = addr;
    return true;
}

std::string addr_to_string(const sockaddr* addr) {
    char buf[INET6_ADDRSTRLEN] = {};
    if (addr->sa_family == AF_INET) {
        const auto* in = reinterpret_cast<const sockaddr_in*>(addr);
        ::inet_ntop(AF_INET, &in->sin_addr, buf, sizeof buf);
        return std::string(buf) + ":" + std::to_string(ntohs(in->sin_port));
    }
    if (addr->sa_family == AF_INET6) {
        const auto* in6 = reinterpret_cast<const sockaddr_in6*>(addr);
        ::inet_ntop(AF_INET6, &in6->sin6_addr, buf, sizeof buf);
        return "[" + std::string(buf) + "]:" + std::to_string(ntohs(in6->sin6_port));
    }
    return "?";
}

Fd listen_tcp(std::uint16_t port, int backlog) {
    Fd fd(::socket(AF_INET, SOCK_STREAM, 0));
    if (!fd.valid()) throw std::system_error(errno, std::generic_category(), "socket");

    const int one = 1;
    if (::setsockopt(fd.get(), SOL_SOCKET, SO_REUSEADDR, &one, sizeof one) < 0) {
        throw std::system_error(errno, std::generic_category(), "setsockopt SO_REUSEADDR");
    }

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(port);
    if (::bind(fd.get(), reinterpret_cast<sockaddr*>(&addr), sizeof addr) < 0) {
        throw std::system_error(errno, std::generic_category(), "bind");
    }
    if (::listen(fd.get(), backlog) < 0) {
        throw std::system_error(errno, std::generic_category(), "listen");
    }
    return fd;
}

bool set_nonblocking(int fd, bool enabled) {
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags < 0) return false;
    const int wanted = enabled ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK);
    return wanted == flags || ::fcntl(fd, F_SETFL, wanted) == 0;
}

bool set_timeouts(int fd, int timeout_sec) {
    timeval tv{};
    tv.tv_sec = timeout_sec;
    return ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv) == 0 &&
           ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv) == 0;
}

using Clock = std::chrono::steady_clock;

static bool connect_with_timeout(int fd, const sockaddr* addr, socklen_t len,
                                 Clock::time_point deadline, int cancel_fd, int& err) {
    if (!set_nonblocking(fd, true)) {
        err = errno;
        return false;
    }
    if (::connect(fd, addr, len) < 0) {
        if (errno != EINPROGRESS) {
            err = errno;
            return false;
        }
        pollfd fds[] = {{fd, POLLOUT, 0}, {cancel_fd, POLLIN, 0}};
        int rc;
        do {
            int remaining = -1;
            if (deadline != Clock::time_point::max()) {
                const auto left = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now());
                if (left.count() <= 0) {
                    err = ETIMEDOUT;
                    return false;
                }
                remaining = static_cast<int>(left.count());
            }
            rc = ::poll(fds, 2, remaining);
        } while (rc < 0 && errno == EINTR);
        if (fds[1].revents) {
            err = ECANCELED;
            return false;
        }
        if (rc == 0) {
            err = ETIMEDOUT;
            return false;
        }
        if (rc < 0) {
            err = errno;
            return false;
        }
        int so_error = 0;
        socklen_t so_len = sizeof so_error;
        if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_error, &so_len) < 0) {
            err = errno;
            return false;
        }
        if (so_error != 0) {
            err = so_error;
            return false;
        }
    }
    if (!set_nonblocking(fd, false)) {
        err = errno;
        return false;
    }
    return true;
}

Fd connect_tcp(const std::string& host, const std::string& port, int timeout_sec,
               std::string& error, int* status, int cancel_fd) {
    if (status) *status = 502;
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_ADDRCONFIG;

    addrinfo* result = nullptr;
    const int rc = ::getaddrinfo(host.c_str(), port.c_str(), &hints, &result);
    if (rc != 0) {
        if (status && rc == EAI_MEMORY) *status = 500;
        error = "cannot resolve " + host + ": " + ::gai_strerror(rc);
        return {};
    }
    std::unique_ptr<addrinfo, decltype(&::freeaddrinfo)> guard(result, &::freeaddrinfo);

    const auto deadline = timeout_sec > 0 ? Clock::now() + std::chrono::seconds(timeout_sec)
                                         : Clock::time_point::max();
    error = "no addresses for " + host;
    for (const addrinfo* ai = result; ai != nullptr; ai = ai->ai_next) {
        Fd fd(::socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol));
        if (!fd.valid()) {
            if (status) *status = 500;
            error = "socket: " + error_string(errno);
            continue;
        }
        int err = 0;
        if (!connect_with_timeout(fd.get(), ai->ai_addr, ai->ai_addrlen, deadline, cancel_fd, err)) {
            if (status) {
                if (err == ETIMEDOUT) *status = 504;
                else if (err == ECANCELED || err == ENOMEM || err == ENOBUFS ||
                         err == EBADF || err == EFAULT) *status = 500;
                else *status = 502;
            }
            error = "connect to " + addr_to_string(ai->ai_addr) + ": " + error_string(err);
            if (err == ETIMEDOUT || err == ECANCELED) break;
            continue;
        }
        if (timeout_sec > 0 && !set_timeouts(fd.get(), timeout_sec)) {
            if (status) *status = 500;
            error = "socket timeouts: " + error_string(errno);
            return {};
        }
        return fd;
    }
    return {};
}

bool send_all(int fd, const char* data, std::size_t len) {
    while (len > 0) {
        const ssize_t n = ::send(fd, data, len, kSendFlags);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) {
            errno = EPIPE;
            return false;
        }
        data += n;
        len -= static_cast<std::size_t>(n);
    }
    return true;
}

ssize_t recv_some(int fd, char* buf, std::size_t len) {
    ssize_t n;
    do {
        n = ::recv(fd, buf, len, 0);
    } while (n < 0 && errno == EINTR);
    return n;
}

}
