// VitaLegacy - Ad-hoc relay
// Copyright (C) 2026 VitaLegacy contributors
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation; either version 2 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License along
// with this program; if not, write to the Free Software Foundation, Inc.,
// 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.

#pragma once

// Small portable socket layer for the ad-hoc relay (server and tunnel client).
// It has no dependency on the emulator, so the standalone relay server can use it.

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <cstdint>
#include <optional>
#include <string>

namespace relay {

#ifdef _WIN32
using sock_t = SOCKET;
constexpr sock_t INVALID_SOCK = INVALID_SOCKET;
#else
using sock_t = int;
constexpr sock_t INVALID_SOCK = -1;
#endif

// Starts the socket library (WSAStartup on Windows). Safe to call many times.
bool init_sockets();

void close_sock(sock_t s);
bool set_nonblocking(sock_t s, bool enable);
void set_nodelay(sock_t s);
void set_reuseaddr(sock_t s);

// Last socket error, and whether it means "try again later"
int last_error();
bool would_block(int err);

// Resolves "host" to an IPv4 address (network order)
std::optional<uint32_t> resolve_ipv4(const std::string &host);

sockaddr_in make_addr(uint32_t ip_net_order, uint16_t port_host_order);
std::string addr_to_string(const sockaddr_in &addr);
std::string ip_to_string(uint32_t ip_net_order);

// Waits until s is readable (or timeout_ms passes). Returns 1 readable, 0 timeout, -1 error.
int wait_readable(sock_t s, int timeout_ms);

// Sends/receives exactly len bytes on a blocking stream socket. false on error/close.
bool send_all(sock_t s, const void *data, size_t len);
bool recv_all(sock_t s, void *data, size_t len, int timeout_ms);

// Copies data both ways between two connected stream sockets until one side closes
// or *stop becomes true. Closes nothing.
void splice(sock_t a, sock_t b, const volatile bool *stop);

// Binds a socket to 127.0.0.1 on an ephemeral port and returns the port (host order), 0 on error
uint16_t bind_loopback(sock_t s);
uint16_t local_port(sock_t s);

} // namespace relay
