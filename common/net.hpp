#pragma once

#include "fd.hpp"

#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/types.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace net {
std::string error_string(int err);

void ignore_sigpipe();

bool parse_port(std::string_view text, std::uint16_t& port);

bool parse_ipv4_endpoint(std::string_view text, sockaddr_in& out);

std::string addr_to_string(const sockaddr* addr);

Fd listen_tcp(std::uint16_t port, int backlog = 128);

Fd connect_tcp(const std::string& host, const std::string& port, int timeout_sec,
               std::string& error, int* status = nullptr, int cancel_fd = -1);

bool set_nonblocking(int fd, bool enabled = true);

bool set_timeouts(int fd, int timeout_sec);

bool send_all(int fd, const char* data, std::size_t len);

ssize_t recv_some(int fd, char* buf, std::size_t len);

}
