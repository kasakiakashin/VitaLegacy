// VitaLegacy - ad-hoc tunnel end-to-end test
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

// Two processes join a room through their tunnels and talk the way the game's P2P sockets do:
//   adhoc-tunnel-test <relay host:port> listen   -> waits for a datagram and a stream, answers
//   adhoc-tunnel-test <relay host:port> connect  -> broadcasts, sends a datagram, opens a stream
// Exit code 0 when everything arrived.

#include <net/adhoc_tunnel.h>

#include <adhoc_relay/protocol.h>
#include <adhoc_relay/sockets.h>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

using namespace relay;

static int fail(const char *what) {
    std::printf("FAIL: %s\n", what);
    adhoc::tunnel_stop();
    return 1;
}

// A "game" datagram socket bound to vport through the tunnel
struct GameDgram {
    sock_t s;
    uint16_t vport;
    explicit GameDgram(uint16_t vport)
        : s(socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP))
        , vport(vport) {
        const uint16_t local = bind_loopback(s);
        adhoc::tunnel_register_dgram(vport, local);
    }
    void send(uint32_t vip, uint16_t port, const std::string &msg) const {
        std::vector<uint8_t> out(LOOPBACK_HEADER_SIZE + msg.size());
        const LoopbackHeader h{ vip, port, vport };
        std::memcpy(out.data(), &h, sizeof(h));
        std::memcpy(out.data() + LOOPBACK_HEADER_SIZE, msg.data(), msg.size());
        const auto to = make_addr(htonl(INADDR_LOOPBACK), adhoc::tunnel_dgram_port());
        sendto(s, reinterpret_cast<const char *>(out.data()), static_cast<int>(out.size()), 0, reinterpret_cast<const sockaddr *>(&to), sizeof(to));
    }
    bool recv(std::string &msg, uint32_t &from_vip, uint16_t &from_port, int timeout_ms) const {
        if (wait_readable(s, timeout_ms) != 1)
            return false;
        char buf[2048];
        const int n = ::recv(s, buf, sizeof(buf), 0);
        if (n < static_cast<int>(LOOPBACK_HEADER_SIZE))
            return false;
        LoopbackHeader h;
        std::memcpy(&h, buf, sizeof(h));
        from_vip = h.addr;
        from_port = h.port;
        msg.assign(buf + LOOPBACK_HEADER_SIZE, n - LOOPBACK_HEADER_SIZE);
        return true;
    }
};

int main(int argc, char **argv) {
    if (argc < 3)
        return std::printf("usage: %s <relay host:port> listen|connect\n", argv[0]), 2;
    const std::string role = argv[2];
    std::string error;
    adhoc::TunnelConfig cfg{ argv[1], "tunnel-test", role };
    if (!adhoc::tunnel_start(cfg, 5000, error))
        return std::printf("FAIL: tunnel_start: %s\n", error.c_str()), 1;
    std::printf("[%s] joined as %s\n", role.c_str(), ip_to_string(adhoc::tunnel_vip()).c_str());

    constexpr uint16_t GAME_PORT = 3658 + 0x10;
    constexpr uint16_t STREAM_PORT = 3658 + 0x20;
    GameDgram game(GAME_PORT);

    if (role == "listen") {
        // a listening stream socket
        const sock_t listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        const uint16_t lport = bind_loopback(listener);
        listen(listener, 4);
        adhoc::tunnel_register_listener(STREAM_PORT, lport);

        std::string msg;
        uint32_t peer_vip = 0;
        uint16_t peer_port = 0;
        // broadcast first, then the unicast
        if (!game.recv(msg, peer_vip, peer_port, 15000) || msg != "anyone there?")
            return fail("broadcast not received");
        std::printf("[listen] broadcast from %s:%u\n", ip_to_string(peer_vip).c_str(), peer_port);
        if (!game.recv(msg, peer_vip, peer_port, 5000) || msg != "hello listener")
            return fail("datagram not received");
        game.send(peer_vip, peer_port, "hello connector");
        std::printf("[listen] datagram ok, replied\n");

        if (wait_readable(listener, 10000) != 1)
            return fail("no stream connection");
        sockaddr_in from{};
        socklen_t from_len = sizeof(from);
        const sock_t conn = accept(listener, reinterpret_cast<sockaddr *>(&from), &from_len);
        uint32_t svip = 0;
        uint16_t sport = 0;
        if (!adhoc::tunnel_lookup_accepted(ntohs(from.sin_port), svip, sport) || svip != peer_vip)
            return fail("accepted stream peer unknown");
        char buf[64] = {};
        if (!recv_all(conn, buf, 11, 5000) || std::memcmp(buf, "stream ping", 11) != 0)
            return fail("stream data");
        send_all(conn, "stream pong", 11);
        std::printf("[listen] stream ok from %s:%u\n", ip_to_string(svip).c_str(), sport);
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        close_sock(conn);
        close_sock(listener);
    } else {
        // wait for the listener in the member list
        uint32_t peer = 0;
        for (int i = 0; i < 100 && !peer; i++) {
            for (const auto &m : adhoc::tunnel_members()) {
                if (m.vip != adhoc::tunnel_vip())
                    peer = m.vip;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        if (!peer)
            return fail("listener not in the room");
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        game.send(adhoc::tunnel_broadcast(), GAME_PORT, "anyone there?");
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        game.send(peer, GAME_PORT, "hello listener");
        std::string msg;
        uint32_t from_vip;
        uint16_t from_port;
        if (!game.recv(msg, from_vip, from_port, 5000) || msg != "hello connector" || from_vip != peer)
            return fail("reply not received");
        std::printf("[connect] datagram round trip ok\n");

        const sock_t s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        const auto to = make_addr(htonl(INADDR_LOOPBACK), adhoc::tunnel_stream_port());
        if (::connect(s, reinterpret_cast<const sockaddr *>(&to), sizeof(to)) != 0)
            return fail("connect to tunnel");
        const StreamConnectHeader h{ peer, STREAM_PORT, 0xC123 };
        send_all(s, &h, sizeof(h));
        send_all(s, "stream ping", 11);
        char buf[64] = {};
        if (!recv_all(s, buf, 11, 10000) || std::memcmp(buf, "stream pong", 11) != 0)
            return fail("stream reply");
        std::printf("[connect] stream round trip ok\n");
        close_sock(s);
    }
    adhoc::tunnel_stop();
    std::printf("[%s] ALL OK\n", role.c_str());
    return 0;
}
