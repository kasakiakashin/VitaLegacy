// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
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

#include <net/adhoc_tunnel.h>
#include <net/socket.h>

#include <adhoc_relay/protocol.h>
#include <adhoc_relay/sockets.h>

#include <cstring>
#include <vector>

#include <bit>

static SceNetSockaddr convertP2PToPosix(const SceNetSockaddr *addr) {
    if (!addr) {
        return SceNetSockaddr{};
    }
    SceNetSockaddrIn result = *reinterpret_cast<const SceNetSockaddrIn *>(addr);
    // Convert ports from network to host order
    const uint16_t port = ntohs(result.sin_port);
    const uint16_t vport = ntohs(result.sin_vport);

    // Combine the two ports in host order, then convert back to network order
    result.sin_port = htons(port + vport);
    result.sin_vport = 0; // Clear virtual port since it's not used in Posix
    return std::bit_cast<SceNetSockaddr>(result);
}

static SceNetSockaddr convertPosixToP2P(const SceNetSockaddr *addr) {
    if (!addr) {
        return SceNetSockaddr{};
    }
    SceNetSockaddrIn result = *reinterpret_cast<const SceNetSockaddrIn *>(addr);
    // Attempt to recover original port and virtual port if port was previously combined
    const uint16_t port = ntohs(result.sin_port);
    if (port > SCE_NET_ADHOC_PORT) {
        const uint16_t vport = port - SCE_NET_ADHOC_PORT;
        result.sin_port = htons(SCE_NET_ADHOC_PORT);
        result.sin_vport = htons(vport);
    } else {
        result.sin_port = htons(port);
        result.sin_vport = 0;
    }
    return std::bit_cast<SceNetSockaddr>(result);
}

static int p2pSocketTypeToPosixSocketType(int type) {
    int hostSockType;
    switch (type) {
    case SCE_NET_SOCK_DGRAM_P2P:
        hostSockType = SOCK_DGRAM;
        break;
    case SCE_NET_SOCK_STREAM_P2P:
        hostSockType = SOCK_STREAM;
        break;
    default:
        hostSockType = -1;
    }
    return hostSockType;
}

P2PSocket::P2PSocket(int domain, int type, int protocol)
    : PosixSocket(domain, p2pSocketTypeToPosixSocketType(type), protocol) {
    sce_type = type;
    tunneled = adhoc::tunnel_active();
}

// A P2P address: (virtual IP, virtual port) once converted to its host form
static void p2p_to_virtual(const SceNetSockaddr *addr, uint32_t &vip, uint16_t &vport) {
    const auto posix = convertP2PToPosix(addr);
    const auto &in = *reinterpret_cast<const SceNetSockaddrIn *>(&posix);
    vip = in.sin_addr.s_addr;
    vport = ntohs(in.sin_port);
}

static SceNetSockaddr virtual_to_p2p(uint32_t vip, uint16_t vport) {
    SceNetSockaddrIn in{};
    in.sin_len = sizeof(in);
    in.sin_family = AF_INET;
    in.sin_port = htons(vport);
    in.sin_addr.s_addr = vip;
    const auto posix = std::bit_cast<SceNetSockaddr>(in);
    return convertPosixToP2P(&posix);
}

static SceNetSockaddr loopback_addr(uint16_t port) {
    SceNetSockaddrIn in{};
    in.sin_len = sizeof(in);
    in.sin_family = AF_INET;
    in.sin_port = htons(port);
    in.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    return std::bit_cast<SceNetSockaddr>(in);
}

int P2PSocket::tunnel_bind(uint16_t vport) {
    if (tunnel_vport)
        return SCE_NET_ERROR_EINVAL;
    if (vport == 0)
        vport = adhoc::tunnel_alloc_port();
    if (vport == 0)
        return SCE_NET_ERROR_EADDRNOTAVAIL;
    const uint16_t port = relay::bind_loopback(sock);
    if (!port)
        return translate_return_value(-1);
    if (sce_type == SCE_NET_SOCK_DGRAM_P2P && !adhoc::tunnel_register_dgram(vport, port))
        return SCE_NET_ERROR_EADDRINUSE;
    tunnel_vport = vport;
    tunnel_local_port = port;
    return 0;
}

int P2PSocket::close() {
    if (tunneled && tunnel_vport) {
        if (sce_type == SCE_NET_SOCK_DGRAM_P2P)
            adhoc::tunnel_unregister_dgram(tunnel_vport, tunnel_local_port);
        else if (tunnel_listening)
            adhoc::tunnel_unregister_listener(tunnel_vport, tunnel_local_port);
    }
    return PosixSocket::close();
}

SocketPtr P2PSocket::accept(SceNetSockaddr *addr, unsigned int *addrlen, int &err) {
    const auto res = std::dynamic_pointer_cast<PosixSocket>(PosixSocket::accept(addr, addrlen, err));
    if (!res)
        return nullptr;

    auto out = std::make_shared<P2PSocket>(res->sock, res->sce_type);
    if (tunneled) {
        // the tunnel connected from a loopback port it keeps the real peer for
        const auto &in = *reinterpret_cast<const SceNetSockaddrIn *>(addr);
        uint32_t vip = 0;
        uint16_t vport = 0;
        adhoc::tunnel_lookup_accepted(ntohs(in.sin_port), vip, vport);
        out->tunneled = true;
        out->tunnel_vport = tunnel_vport;
        out->tunnel_has_peer = true;
        out->tunnel_peer_vip = vip;
        out->tunnel_peer_vport = vport;
        *addr = virtual_to_p2p(vip, vport);
    } else {
        *addr = convertPosixToP2P(addr);
    }
    return out;
}

int P2PSocket::listen(int backlog) {
    if (!tunneled)
        return PosixSocket::listen(backlog);
    if (!tunnel_vport) {
        if (const int err = tunnel_bind(0))
            return err;
    }
    const int res = PosixSocket::listen(backlog);
    if (res < 0)
        return res;
    if (!tunnel_listening) {
        if (!adhoc::tunnel_register_listener(tunnel_vport, tunnel_local_port))
            return SCE_NET_ERROR_EADDRINUSE;
        tunnel_listening = true;
    }
    return res;
}

int P2PSocket::connect(const SceNetSockaddr *addr, unsigned int addrlen) {
    if (!tunneled) {
        const auto p2p_addr = convertP2PToPosix(addr);
        return PosixSocket::connect(&p2p_addr, addrlen);
    }
    if (!addr)
        return SCE_NET_ERROR_EINVAL;
    uint32_t vip;
    uint16_t vport;
    p2p_to_virtual(addr, vip, vport);
    if (!tunnel_vport) {
        if (const int err = tunnel_bind(0))
            return err;
    }
    tunnel_has_peer = true;
    tunnel_peer_vip = vip;
    tunnel_peer_vport = vport;
    if (sce_type == SCE_NET_SOCK_DGRAM_P2P)
        return 0; // just the default destination

    // a stream: connect to the tunnel, which opens the relayed connection, then say where to
    const bool nbio = sockopt_so_nbio != 0;
    if (nbio)
        relay::set_nonblocking(sock, false);
    const auto tunnel_addr = loopback_addr(adhoc::tunnel_stream_port());
    int res = PosixSocket::connect(&tunnel_addr, sizeof(tunnel_addr));
    if (res == 0) {
        const relay::StreamConnectHeader h{ vip, vport, tunnel_vport };
        if (!relay::send_all(sock, &h, sizeof(h)))
            res = SCE_NET_ERROR_ECONNREFUSED;
    }
    if (nbio)
        relay::set_nonblocking(sock, true);
    return res;
}

int P2PSocket::recv_packet(void *buf, unsigned int len, int flags, SceNetSockaddr *from, unsigned int *fromlen) {
    if (!tunneled || sce_type != SCE_NET_SOCK_DGRAM_P2P) {
        const auto res = PosixSocket::recv_packet(buf, len, flags, from, fromlen);
        if ((res >= 0) && from) {
            if (tunneled && tunnel_has_peer)
                *from = virtual_to_p2p(tunnel_peer_vip, tunnel_peer_vport);
            else if (res > 0)
                *from = convertPosixToP2P(from);
        }
        return res;
    }

    if (!tunnel_vport) {
        // never bound: nothing can reach it
        if (const int err = tunnel_bind(0))
            return err;
    }
    // every datagram from the tunnel starts with who sent it
    std::vector<uint8_t> tmp(static_cast<size_t>(len) + relay::LOOPBACK_HEADER_SIZE);
    SceNetSockaddr loop_from{};
    unsigned int loop_from_len = sizeof(loop_from);
    const auto res = PosixSocket::recv_packet(tmp.data(), static_cast<unsigned int>(tmp.size()), flags, &loop_from, &loop_from_len);
    if (res < 0)
        return res;
    if (static_cast<size_t>(res) < relay::LOOPBACK_HEADER_SIZE)
        return SCE_NET_ERROR_EAGAIN;
    relay::LoopbackHeader h;
    std::memcpy(&h, tmp.data(), sizeof(h));
    const size_t payload = static_cast<size_t>(res) - relay::LOOPBACK_HEADER_SIZE;
    if (buf && len)
        std::memcpy(buf, tmp.data() + relay::LOOPBACK_HEADER_SIZE, std::min<size_t>(payload, len));
    if (from) {
        *from = virtual_to_p2p(h.addr, h.port);
        if (fromlen)
            *fromlen = sizeof(SceNetSockaddrIn);
    }
    return static_cast<int>(payload);
}

int P2PSocket::send_packet(const void *msg, unsigned int len, int flags, const SceNetSockaddr *to, unsigned int tolen) {
    if (!tunneled) {
        const auto p2p_to = convertP2PToPosix(to);
        return PosixSocket::send_packet(msg, len, flags, &p2p_to, tolen);
    }
    if (sce_type != SCE_NET_SOCK_DGRAM_P2P)
        return PosixSocket::send_packet(msg, len, flags, nullptr, 0); // a relayed stream

    uint32_t vip;
    uint16_t vport;
    if (to) {
        p2p_to_virtual(to, vip, vport);
    } else if (tunnel_has_peer) {
        vip = tunnel_peer_vip;
        vport = tunnel_peer_vport;
    } else {
        return SCE_NET_ERROR_ENOTCONN;
    }
    if (!tunnel_vport) {
        if (const int err = tunnel_bind(0))
            return err;
    }
    std::vector<uint8_t> out(relay::LOOPBACK_HEADER_SIZE + len);
    const relay::LoopbackHeader h{ vip, vport, tunnel_vport };
    std::memcpy(out.data(), &h, sizeof(h));
    if (len)
        std::memcpy(out.data() + relay::LOOPBACK_HEADER_SIZE, msg, len);
    const auto tunnel_addr = loopback_addr(adhoc::tunnel_dgram_port());
    const auto res = PosixSocket::send_packet(out.data(), static_cast<unsigned int>(out.size()), flags, &tunnel_addr, sizeof(sockaddr_in));
    if (res < 0)
        return res;
    return std::max(0, res - static_cast<int>(relay::LOOPBACK_HEADER_SIZE));
}

int P2PSocket::bind(const SceNetSockaddr *addr, unsigned int addrlen) {
    if (!tunneled) {
        const auto p2p_addr = convertP2PToPosix(addr);
        return PosixSocket::bind(&p2p_addr, addrlen);
    }
    uint32_t vip = 0;
    uint16_t vport = 0;
    if (addr)
        p2p_to_virtual(addr, vip, vport);
    return tunnel_bind(vport);
}

int P2PSocket::get_peer_address(SceNetSockaddr *addr, unsigned int *addrlen) {
    if (tunneled) {
        if (!addr || !addrlen)
            return SCE_NET_EINVAL;
        if (!tunnel_has_peer)
            return SCE_NET_ERROR_ENOTCONN;
        *addr = virtual_to_p2p(tunnel_peer_vip, tunnel_peer_vport);
        *addrlen = sizeof(SceNetSockaddrIn);
        return 0;
    }
    const auto res = PosixSocket::get_peer_address(addr, addrlen);
    if (res == 0)
        *addr = convertPosixToP2P(addr);

    return res;
}

int P2PSocket::get_socket_address(SceNetSockaddr *addr, unsigned int *addrlen) {
    if (tunneled) {
        if (!addr || !addrlen)
            return SCE_NET_EINVAL;
        *addr = virtual_to_p2p(adhoc::tunnel_vip(), tunnel_vport);
        *addrlen = sizeof(SceNetSockaddrIn);
        return 0;
    }
    const auto res = PosixSocket::get_socket_address(addr, addrlen);
    if (res == 0)
        *addr = convertPosixToP2P(addr);

    return res;
}
