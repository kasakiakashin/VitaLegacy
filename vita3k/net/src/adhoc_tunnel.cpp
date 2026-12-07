// VitaLegacy - Ad-hoc over the internet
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

#include <net/adhoc_tunnel.h>

#include <adhoc_relay/protocol.h>
#include <adhoc_relay/server.h>
#include <adhoc_relay/sockets.h>

#include <util/log.h>

#include <atomic>
#include <chrono>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <set>
#include <thread>

namespace adhoc {

using namespace relay;
using Clock = std::chrono::steady_clock;

namespace {

struct Tunnel {
    TunnelConfig config;
    sockaddr_in server{};
    uint32_t token = 0;
    std::atomic<uint32_t> vip{ 0 };

    sock_t remote = INVALID_SOCK; // UDP to the relay
    sock_t local = INVALID_SOCK; // UDP on the loopback, for the game sockets
    sock_t stream_acceptor = INVALID_SOCK; // TCP on the loopback, for the game stream sockets
    uint16_t local_port = 0;
    uint16_t stream_port = 0;

    std::atomic<bool> stop{ false };
    volatile bool stop_splice = false;
    std::thread io_thread;
    std::thread accept_thread;

    std::mutex mutex;
    std::map<uint16_t, uint16_t> dgram_ports; // vport -> loopback port of the game socket
    std::map<uint16_t, uint16_t> listeners; // vport -> loopback port of the listening game socket
    std::map<uint16_t, std::pair<uint32_t, uint16_t>> accepted; // loopback port -> (vip, vport)
    std::vector<TunnelMember> members;
    std::deque<uint32_t> seen_conn_ids;
    uint16_t next_port = 0xC000;
    std::string status = "not connected";

    void send_remote(const std::vector<uint8_t> &data) const {
        sendto(remote, reinterpret_cast<const char *>(data.data()), static_cast<int>(data.size()), 0, reinterpret_cast<const sockaddr *>(&server), sizeof(server));
    }

    void send_hello() const {
        send_remote(Writer(Type::HELLO).u16(PROTOCOL_VERSION).u32(token).name(config.room).name(config.nickname).data());
    }

    // Hands a datagram to the game socket bound to vport
    void deliver(uint32_t src_vip, uint16_t src_port, uint16_t dst_port, const uint8_t *payload, size_t len) {
        uint16_t game_port;
        {
            const std::lock_guard<std::mutex> guard(mutex);
            const auto it = dgram_ports.find(dst_port);
            if (it == dgram_ports.end())
                return;
            game_port = it->second;
        }
        std::vector<uint8_t> out(LOOPBACK_HEADER_SIZE + len);
        const LoopbackHeader h{ src_vip, src_port, 0 };
        std::memcpy(out.data(), &h, sizeof(h));
        std::memcpy(out.data() + LOOPBACK_HEADER_SIZE, payload, len);
        const sockaddr_in to = make_addr(htonl(INADDR_LOOPBACK), game_port);
        sendto(local, reinterpret_cast<const char *>(out.data()), static_cast<int>(out.size()), 0, reinterpret_cast<const sockaddr *>(&to), sizeof(to));
    }

    void on_local_datagram(const uint8_t *buf, size_t len) {
        if (len < LOOPBACK_HEADER_SIZE)
            return;
        LoopbackHeader h;
        std::memcpy(&h, buf, sizeof(h));
        const uint8_t *payload = buf + LOOPBACK_HEADER_SIZE;
        const size_t payload_len = len - LOOPBACK_HEADER_SIZE;
        const uint32_t self = vip.load();
        if (h.addr == self) {
            deliver(self, h.port2, h.port, payload, payload_len);
            return;
        }
        Writer w(Type::DATA);
        w.ip(self).u16(h.port2).ip(h.addr).u16(h.port).bytes(payload, payload_len);
        send_remote(w.data());
    }

    void on_remote_packet(const uint8_t *buf, size_t len, const std::shared_ptr<Tunnel> &self_ref) {
        Reader r(buf, len);
        Type type;
        if (!r.header(type))
            return;
        switch (type) {
        case Type::DATA: {
            uint32_t src_vip, dst_vip;
            uint16_t src_port, dst_port;
            if (r.ip(src_vip) && r.u16(src_port) && r.ip(dst_vip) && r.u16(dst_port))
                deliver(src_vip, src_port, dst_port, r.rest(), r.remaining());
            break;
        }
        case Type::WELCOME: {
            uint32_t new_vip, tok;
            uint16_t count;
            if (r.ip(new_vip) && r.u32(tok) && r.u16(count)) {
                const uint32_t old = vip.exchange(new_vip);
                if (old && old != new_vip)
                    LOG_WARN("Ad-hoc tunnel: the relay gave a new virtual IP {} (was {}), the game may need a restart", ip_to_string(new_vip), ip_to_string(old));
            }
            break;
        }
        case Type::MEMBERS: {
            uint16_t count;
            if (!r.u16(count))
                break;
            std::vector<TunnelMember> list;
            for (uint16_t i = 0; i < count; i++) {
                TunnelMember m;
                if (!r.ip(m.vip) || !r.name(m.nickname))
                    break;
                list.push_back(m);
            }
            const std::lock_guard<std::mutex> guard(mutex);
            if (list.size() != members.size())
                LOG_INFO("Ad-hoc tunnel: {} player(s) in room \"{}\"", list.size(), config.room);
            members = std::move(list);
            status = "connected, " + std::to_string(members.size()) + " player(s) in the room";
            break;
        }
        case Type::STREAM_INCOMING: {
            uint32_t conn_id, src_vip;
            uint16_t src_port, dst_port;
            if (!r.u32(conn_id) || !r.ip(src_vip) || !r.u16(src_port) || !r.u16(dst_port))
                break;
            {
                const std::lock_guard<std::mutex> guard(mutex);
                if (std::find(seen_conn_ids.begin(), seen_conn_ids.end(), conn_id) != seen_conn_ids.end())
                    break; // repeated notification
                seen_conn_ids.push_back(conn_id);
                if (seen_conn_ids.size() > 256)
                    seen_conn_ids.pop_front();
            }
            std::thread(accept_relayed_stream, self_ref, conn_id, src_vip, src_port, dst_port).detach();
            break;
        }
        case Type::REFUSED: {
            uint8_t reason = 0;
            r.u8(reason);
            LOG_ERROR("Ad-hoc tunnel: the relay refused us (reason {})", reason);
            const std::lock_guard<std::mutex> guard(mutex);
            status = "refused by the relay";
            break;
        }
        default: break;
        }
    }

    void io_loop(const std::shared_ptr<Tunnel> &self_ref) {
        std::vector<uint8_t> buf(MAX_DATAGRAM + 64);
        auto last_hello = Clock::now();
        while (!stop) {
            fd_set set;
            FD_ZERO(&set);
            FD_SET(remote, &set);
            FD_SET(local, &set);
            timeval tv{ 0, 250 * 1000 };
#ifdef _WIN32
            const int r = select(0, &set, nullptr, nullptr, &tv);
#else
            const int r = select(static_cast<int>(std::max(remote, local)) + 1, &set, nullptr, nullptr, &tv);
#endif
            if (r > 0) {
                if (FD_ISSET(local, &set)) {
                    const int n = recv(local, reinterpret_cast<char *>(buf.data()), static_cast<int>(buf.size()), 0);
                    if (n > 0)
                        on_local_datagram(buf.data(), n);
                }
                if (FD_ISSET(remote, &set)) {
                    sockaddr_in from{};
                    socklen_t from_len = sizeof(from);
                    const int n = recvfrom(remote, reinterpret_cast<char *>(buf.data()), static_cast<int>(buf.size()), 0, reinterpret_cast<sockaddr *>(&from), &from_len);
                    if (n > 0 && from.sin_addr.s_addr == server.sin_addr.s_addr && from.sin_port == server.sin_port)
                        on_remote_packet(buf.data(), n, self_ref);
                }
            }
            // HELLO doubles as keepalive, and rejoins if the relay restarted
            if (Clock::now() - last_hello >= std::chrono::seconds(PING_INTERVAL_SEC)) {
                send_hello();
                last_hello = Clock::now();
            }
        }
        send_remote(Writer(Type::BYE).u32(token).data());
    }

    sock_t connect_relay_tcp() const {
        const sock_t s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (s == INVALID_SOCK)
            return s;
        if (::connect(s, reinterpret_cast<const sockaddr *>(&server), sizeof(server)) != 0) {
            close_sock(s);
            return INVALID_SOCK;
        }
        set_nodelay(s);
        return s;
    }

    // Connects to a listening game socket of ours, as (peer_vip, peer_port)
    sock_t connect_listener(uint16_t dst_port, uint32_t peer_vip, uint16_t peer_port, uint16_t &bound_port) {
        uint16_t listen_port;
        {
            const std::lock_guard<std::mutex> guard(mutex);
            const auto it = listeners.find(dst_port);
            if (it == listeners.end())
                return INVALID_SOCK;
            listen_port = it->second;
        }
        const sock_t s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (s == INVALID_SOCK)
            return s;
        bound_port = bind_loopback(s);
        if (!bound_port) {
            close_sock(s);
            return INVALID_SOCK;
        }
        {
            // known before the game's accept() can return
            const std::lock_guard<std::mutex> guard(mutex);
            accepted[bound_port] = { peer_vip, peer_port };
        }
        const sockaddr_in to = make_addr(htonl(INADDR_LOOPBACK), listen_port);
        if (::connect(s, reinterpret_cast<const sockaddr *>(&to), sizeof(to)) != 0) {
            close_sock(s);
            const std::lock_guard<std::mutex> guard(mutex);
            accepted.erase(bound_port);
            return INVALID_SOCK;
        }
        set_nodelay(s);
        return s;
    }

    void forget_accepted(uint16_t port) {
        const std::lock_guard<std::mutex> guard(mutex);
        accepted.erase(port);
    }

    // The relay says a peer opens a stream to one of our listening sockets
    static void accept_relayed_stream(std::shared_ptr<Tunnel> self, uint32_t conn_id, uint32_t src_vip, uint16_t src_port, uint16_t dst_port) {
        uint16_t bound_port = 0;
        const sock_t game = self->connect_listener(dst_port, src_vip, src_port, bound_port);
        if (game == INVALID_SOCK) {
            LOG_WARN("Ad-hoc tunnel: incoming stream for port {} but nothing listens on it", dst_port);
            return;
        }
        const sock_t relay_conn = self->connect_relay_tcp();
        if (relay_conn == INVALID_SOCK) {
            close_sock(game);
            self->forget_accepted(bound_port);
            return;
        }
        const auto accept_msg = Writer(Type::STREAM_ACCEPT).u32(self->token).u32(conn_id).data();
        if (send_all(relay_conn, accept_msg.data(), accept_msg.size()))
            splice(game, relay_conn, &self->stop_splice);
        close_sock(relay_conn);
        close_sock(game);
        self->forget_accepted(bound_port);
    }

    // A game stream socket connected to our loopback port: open the stream to the peer
    static void open_stream(std::shared_ptr<Tunnel> self, sock_t game) {
        StreamConnectHeader h{};
        if (!recv_all(game, &h, sizeof(h), 5000)) {
            close_sock(game);
            return;
        }
        set_nodelay(game);
        if (h.dst_vip == self->vip.load()) {
            // to ourselves: no need to go through the relay
            uint16_t bound_port = 0;
            const sock_t other = self->connect_listener(h.dst_port, h.dst_vip, h.src_port, bound_port);
            if (other != INVALID_SOCK) {
                splice(game, other, &self->stop_splice);
                close_sock(other);
                self->forget_accepted(bound_port);
            }
            close_sock(game);
            return;
        }
        const sock_t relay_conn = self->connect_relay_tcp();
        if (relay_conn == INVALID_SOCK) {
            close_sock(game);
            return;
        }
        const auto open_msg = Writer(Type::STREAM_OPEN).u32(self->token).ip(h.dst_vip).u16(h.dst_port).u16(h.src_port).data();
        if (send_all(relay_conn, open_msg.data(), open_msg.size()))
            splice(game, relay_conn, &self->stop_splice);
        close_sock(relay_conn);
        close_sock(game);
    }

    static void accept_loop(std::shared_ptr<Tunnel> self) {
        while (!self->stop) {
            if (wait_readable(self->stream_acceptor, 250) != 1)
                continue;
            const sock_t game = accept(self->stream_acceptor, nullptr, nullptr);
            if (game == INVALID_SOCK)
                continue;
            std::thread(open_stream, self, game).detach();
        }
    }

    void close_sockets() {
        close_sock(remote);
        close_sock(local);
        close_sock(stream_acceptor);
        remote = local = stream_acceptor = INVALID_SOCK;
    }
};

std::mutex g_mutex;
std::shared_ptr<Tunnel> g_tunnel;
std::unique_ptr<Server> g_host;

std::shared_ptr<Tunnel> current() {
    const std::lock_guard<std::mutex> guard(g_mutex);
    return g_tunnel;
}

} // namespace

bool tunnel_start(const TunnelConfig &config, int timeout_ms, std::string &error) {
    tunnel_stop();
    if (!init_sockets()) {
        error = "socket library init failed";
        return false;
    }

    auto t = std::make_shared<Tunnel>();
    t->config = config;
    if (t->config.room.empty())
        t->config.room = "vitalegacy";

    // "host[:port]"
    std::string host = config.server;
    uint16_t port = DEFAULT_PORT;
    if (const auto colon = host.rfind(':'); colon != std::string::npos) {
        port = static_cast<uint16_t>(std::atoi(host.c_str() + colon + 1));
        host.resize(colon);
    }
    const auto ip = resolve_ipv4(host);
    if (!ip || !port) {
        error = "could not resolve the relay server \"" + config.server + "\"";
        return false;
    }
    t->server = make_addr(*ip, port);

    std::random_device rd;
    do {
        t->token = rd();
    } while (t->token == 0);

    t->remote = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    t->local = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    t->stream_acceptor = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (t->remote == INVALID_SOCK || t->local == INVALID_SOCK || t->stream_acceptor == INVALID_SOCK) {
        error = "could not create sockets";
        t->close_sockets();
        return false;
    }
    int size = 1 << 20;
    for (const sock_t s : { t->remote, t->local }) {
        setsockopt(s, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char *>(&size), sizeof(size));
        setsockopt(s, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char *>(&size), sizeof(size));
    }
    t->local_port = bind_loopback(t->local);
    t->stream_port = bind_loopback(t->stream_acceptor);
    if (!t->local_port || !t->stream_port || listen(t->stream_acceptor, 16) != 0) {
        error = "could not bind the loopback ports";
        t->close_sockets();
        return false;
    }

    // Join the room: say hello until the relay answers
    std::vector<uint8_t> buf(MAX_DATAGRAM + 64);
    const auto deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
    auto next_hello = Clock::now();
    while (!t->vip.load() && Clock::now() < deadline) {
        if (Clock::now() >= next_hello) {
            t->send_hello();
            next_hello = Clock::now() + std::chrono::milliseconds(500);
        }
        if (wait_readable(t->remote, 100) != 1)
            continue;
        sockaddr_in from{};
        socklen_t from_len = sizeof(from);
        const int n = recvfrom(t->remote, reinterpret_cast<char *>(buf.data()), static_cast<int>(buf.size()), 0, reinterpret_cast<sockaddr *>(&from), &from_len);
        if (n <= 0)
            continue;
        Reader r(buf.data(), n);
        Type type;
        if (!r.header(type))
            continue;
        if (type == Type::REFUSED) {
            uint8_t reason = 0;
            r.u8(reason);
            error = reason == static_cast<uint8_t>(RefuseReason::ROOM_FULL) ? "the room is full"
                : reason == static_cast<uint8_t>(RefuseReason::BAD_VERSION) ? "the relay runs another VitaLegacy version"
                                                                            : "the relay refused the connection";
            t->close_sockets();
            return false;
        }
        if (type == Type::WELCOME) {
            uint32_t vip;
            if (r.ip(vip))
                t->vip = vip;
        }
    }
    if (!t->vip.load()) {
        error = "no answer from the relay server " + addr_to_string(t->server) + " (is it running and reachable?)";
        t->close_sockets();
        return false;
    }

    t->status = "connected";
    t->io_thread = std::thread([t] { t->io_loop(t); });
    t->accept_thread = std::thread(Tunnel::accept_loop, t);
    {
        const std::lock_guard<std::mutex> guard(g_mutex);
        g_tunnel = t;
    }
    LOG_INFO("Ad-hoc tunnel: joined room \"{}\" on {} as {} ({})", t->config.room, addr_to_string(t->server), t->config.nickname, ip_to_string(t->vip));
    return true;
}

void tunnel_stop() {
    std::shared_ptr<Tunnel> t;
    {
        const std::lock_guard<std::mutex> guard(g_mutex);
        t = std::move(g_tunnel);
    }
    if (!t)
        return;
    t->stop = true;
    t->stop_splice = true;
    if (t->io_thread.joinable())
        t->io_thread.join();
    if (t->accept_thread.joinable())
        t->accept_thread.join();
    t->close_sockets();
    LOG_INFO("Ad-hoc tunnel stopped");
}

bool tunnel_active() {
    return current() != nullptr;
}

uint32_t tunnel_vip() {
    const auto t = current();
    return t ? t->vip.load() : 0;
}

uint32_t tunnel_broadcast() {
    return htonl(VIRTUAL_BROADCAST);
}

std::vector<TunnelMember> tunnel_members() {
    const auto t = current();
    if (!t)
        return {};
    const std::lock_guard<std::mutex> guard(t->mutex);
    return t->members;
}

std::string tunnel_status() {
    const auto t = current();
    if (!t)
        return "not connected";
    const std::lock_guard<std::mutex> guard(t->mutex);
    return t->status;
}

uint16_t tunnel_dgram_port() {
    const auto t = current();
    return t ? t->local_port : 0;
}

uint16_t tunnel_stream_port() {
    const auto t = current();
    return t ? t->stream_port : 0;
}

bool tunnel_register_dgram(uint16_t vport, uint16_t local_port) {
    const auto t = current();
    if (!t)
        return false;
    const std::lock_guard<std::mutex> guard(t->mutex);
    return t->dgram_ports.emplace(vport, local_port).second;
}

void tunnel_unregister_dgram(uint16_t vport, uint16_t local_port) {
    const auto t = current();
    if (!t)
        return;
    const std::lock_guard<std::mutex> guard(t->mutex);
    const auto it = t->dgram_ports.find(vport);
    if (it != t->dgram_ports.end() && it->second == local_port)
        t->dgram_ports.erase(it);
}

bool tunnel_register_listener(uint16_t vport, uint16_t local_port) {
    const auto t = current();
    if (!t)
        return false;
    const std::lock_guard<std::mutex> guard(t->mutex);
    return t->listeners.emplace(vport, local_port).second;
}

void tunnel_unregister_listener(uint16_t vport, uint16_t local_port) {
    const auto t = current();
    if (!t)
        return;
    const std::lock_guard<std::mutex> guard(t->mutex);
    const auto it = t->listeners.find(vport);
    if (it != t->listeners.end() && it->second == local_port)
        t->listeners.erase(it);
}

uint16_t tunnel_alloc_port() {
    const auto t = current();
    if (!t)
        return 0;
    const std::lock_guard<std::mutex> guard(t->mutex);
    for (int tries = 0; tries < 0x4000; tries++) {
        const uint16_t p = t->next_port;
        t->next_port = t->next_port >= 0xFFF0 ? 0xC000 : t->next_port + 1;
        if (!t->dgram_ports.contains(p) && !t->listeners.contains(p))
            return p;
    }
    return 0;
}

bool tunnel_lookup_accepted(uint16_t local_peer_port, uint32_t &vip, uint16_t &vport) {
    const auto t = current();
    if (!t)
        return false;
    const std::lock_guard<std::mutex> guard(t->mutex);
    const auto it = t->accepted.find(local_peer_port);
    if (it == t->accepted.end())
        return false;
    vip = it->second.first;
    vport = it->second.second;
    return true;
}

bool relay_host_start(uint16_t port, std::string &error) {
    const std::lock_guard<std::mutex> guard(g_mutex);
    if (g_host && g_host->running())
        return true;
    g_host = std::make_unique<Server>();
    Server::Options options;
    options.port = port;
    options.log = [](const std::string &msg) { LOG_INFO("Relay host: {}", msg); };
    if (!g_host->start(options, error)) {
        g_host.reset();
        return false;
    }
    return true;
}

void relay_host_stop() {
    std::unique_ptr<Server> host;
    {
        const std::lock_guard<std::mutex> guard(g_mutex);
        host = std::move(g_host);
    }
    if (host)
        host->stop();
}

bool relay_host_running() {
    const std::lock_guard<std::mutex> guard(g_mutex);
    return g_host && g_host->running();
}

} // namespace adhoc
