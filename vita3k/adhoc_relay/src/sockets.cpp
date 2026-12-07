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

#include <adhoc_relay/sockets.h>

#ifndef _WIN32
#include <cerrno>
#include <fcntl.h>
#include <poll.h>
#endif

#include <algorithm>
#include <chrono>
#include <cstring>
#include <mutex>

namespace relay {

bool init_sockets() {
#ifdef _WIN32
    static std::once_flag once;
    static bool ok = false;
    std::call_once(once, [] {
        WSADATA data;
        ok = WSAStartup(MAKEWORD(2, 2), &data) == 0;
    });
    return ok;
#else
    return true;
#endif
}

void close_sock(sock_t s) {
    if (s == INVALID_SOCK)
        return;
#ifdef _WIN32
    closesocket(s);
#else
    ::close(s);
#endif
}

bool set_nonblocking(sock_t s, bool enable) {
#ifdef _WIN32
    u_long mode = enable ? 1 : 0;
    return ioctlsocket(s, FIONBIO, &mode) == 0;
#else
    const int flags = fcntl(s, F_GETFL, 0);
    if (flags < 0)
        return false;
    return fcntl(s, F_SETFL, enable ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK)) == 0;
#endif
}

void set_nodelay(sock_t s) {
    int one = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char *>(&one), sizeof(one));
}

void set_reuseaddr(sock_t s) {
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char *>(&one), sizeof(one));
}

int last_error() {
#ifdef _WIN32
    return WSAGetLastError();
#else
    return errno;
#endif
}

bool would_block(int err) {
#ifdef _WIN32
    return err == WSAEWOULDBLOCK || err == WSAEINPROGRESS;
#else
    return err == EWOULDBLOCK || err == EAGAIN || err == EINPROGRESS;
#endif
}

std::optional<uint32_t> resolve_ipv4(const std::string &host) {
    if (host.empty())
        return std::nullopt;
    in_addr direct{};
    if (inet_pton(AF_INET, host.c_str(), &direct) == 1)
        return direct.s_addr;

    addrinfo hints{};
    hints.ai_family = AF_INET;
    addrinfo *res = nullptr;
    if (getaddrinfo(host.c_str(), nullptr, &hints, &res) != 0 || !res)
        return std::nullopt;
    const uint32_t ip = reinterpret_cast<sockaddr_in *>(res->ai_addr)->sin_addr.s_addr;
    freeaddrinfo(res);
    return ip;
}

sockaddr_in make_addr(uint32_t ip_net_order, uint16_t port_host_order) {
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port_host_order);
    addr.sin_addr.s_addr = ip_net_order;
    return addr;
}

std::string ip_to_string(uint32_t ip_net_order) {
    char buf[INET_ADDRSTRLEN] = {};
    in_addr a{};
    a.s_addr = ip_net_order;
    inet_ntop(AF_INET, &a, buf, sizeof(buf));
    return buf;
}

std::string addr_to_string(const sockaddr_in &addr) {
    return ip_to_string(addr.sin_addr.s_addr) + ":" + std::to_string(ntohs(addr.sin_port));
}

int wait_readable(sock_t s, int timeout_ms) {
#ifdef _WIN32
    fd_set set;
    FD_ZERO(&set);
    FD_SET(s, &set);
    timeval tv{ timeout_ms / 1000, (timeout_ms % 1000) * 1000 };
    const int r = select(0, &set, nullptr, nullptr, &tv);
    return r < 0 ? -1 : (r > 0 ? 1 : 0);
#else
    pollfd p{ s, POLLIN, 0 };
    const int r = poll(&p, 1, timeout_ms);
    return r < 0 ? -1 : (r > 0 ? 1 : 0);
#endif
}

bool send_all(sock_t s, const void *data, size_t len) {
    const char *p = static_cast<const char *>(data);
    while (len > 0) {
        const int n = send(s, p, static_cast<int>(std::min<size_t>(len, 1 << 20)), 0);
        if (n <= 0)
            return false;
        p += n;
        len -= n;
    }
    return true;
}

bool recv_all(sock_t s, void *data, size_t len, int timeout_ms) {
    char *p = static_cast<char *>(data);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (len > 0) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
        if (left <= 0 || wait_readable(s, static_cast<int>(left)) != 1)
            return false;
        const int n = recv(s, p, static_cast<int>(len), 0);
        if (n <= 0)
            return false;
        p += n;
        len -= n;
    }
    return true;
}

void splice(sock_t a, sock_t b, const volatile bool *stop) {
    char buf[16384];
    bool a_open = true, b_open = true;
    while ((a_open || b_open) && !(stop && *stop)) {
        fd_set set;
        FD_ZERO(&set);
        if (a_open)
            FD_SET(a, &set);
        if (b_open)
            FD_SET(b, &set);
        timeval tv{ 0, 200 * 1000 };
#ifdef _WIN32
        const int r = select(0, &set, nullptr, nullptr, &tv);
#else
        const int r = select(static_cast<int>(std::max(a, b)) + 1, &set, nullptr, nullptr, &tv);
#endif
        if (r < 0)
            break;
        if (r == 0)
            continue;
        const auto pump = [&](sock_t from, sock_t to, bool &from_open) {
            const int n = recv(from, buf, sizeof(buf), 0);
            if (n <= 0) {
                // half-close: tell the other side nothing more comes
                from_open = false;
#ifdef _WIN32
                shutdown(to, SD_SEND);
#else
                shutdown(to, SHUT_WR);
#endif
                return true;
            }
            return send_all(to, buf, n);
        };
        if (a_open && FD_ISSET(a, &set) && !pump(a, b, a_open))
            break;
        if (b_open && FD_ISSET(b, &set) && !pump(b, a, b_open))
            break;
    }
}

uint16_t local_port(sock_t s) {
    sockaddr_in addr{};
    socklen_t len = sizeof(addr);
    if (getsockname(s, reinterpret_cast<sockaddr *>(&addr), &len) != 0)
        return 0;
    return ntohs(addr.sin_port);
}

uint16_t bind_loopback(sock_t s) {
    const sockaddr_in addr = make_addr(htonl(INADDR_LOOPBACK), 0);
    if (::bind(s, reinterpret_cast<const sockaddr *>(&addr), sizeof(addr)) != 0)
        return 0;
    return local_port(s);
}

} // namespace relay
