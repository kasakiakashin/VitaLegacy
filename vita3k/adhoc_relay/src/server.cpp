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

#include <adhoc_relay/protocol.h>
#include <adhoc_relay/server.h>
#include <adhoc_relay/sockets.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <map>
#include <mutex>
#include <thread>

namespace relay {

using Clock = std::chrono::steady_clock;

namespace {

struct Member {
    uint32_t token = 0;
    std::string room;
    std::string nickname;
    uint32_t vip = 0; // network order
    sockaddr_in endpoint{};
    Clock::time_point last_seen;
};

// A stream waiting for the other side to accept it
struct PendingStream {
    sock_t acceptor = INVALID_SOCK;
    bool done = false;
};

uint64_t endpoint_key(const sockaddr_in &a) {
    return (uint64_t(a.sin_addr.s_addr) << 16) | a.sin_port;
}

} // namespace

struct Server::Impl {
    Options options;
    uint16_t bound_port = 0;
    sock_t udp = INVALID_SOCK;
    sock_t tcp = INVALID_SOCK;
    std::atomic<bool> stop_flag{ false };
    volatile bool stop_splice = false;
    std::thread udp_thread;
    std::thread tcp_thread;

    mutable std::mutex mutex;
    std::map<uint32_t, Member> members; // by token
    std::map<uint64_t, uint32_t> by_endpoint; // endpoint -> token
    std::mutex udp_send_mutex;

    std::mutex pending_mutex;
    std::condition_variable pending_cv;
    std::map<uint32_t, PendingStream> pending; // by conn id
    uint32_t next_conn_id = 1;

    void log(const std::string &msg) const {
        if (options.log)
            options.log(msg);
    }

    void send_udp(const sockaddr_in &to, const std::vector<uint8_t> &data) {
        const std::lock_guard<std::mutex> guard(udp_send_mutex);
        sendto(udp, reinterpret_cast<const char *>(data.data()), static_cast<int>(data.size()), 0, reinterpret_cast<const sockaddr *>(&to), sizeof(to));
    }

    // A free virtual IP in the room (lock held)
    uint32_t allocate_vip(const std::string &room) const {
        for (uint32_t host = 1; host < 0xFFFE; host++) {
            const uint32_t vip = htonl(VIRTUAL_NET | host);
            if ((host & 0xFF) == 0 || (host & 0xFF) == 0xFF)
                continue; // keep away from .0 and .255 that some games treat specially
            bool used = false;
            for (const auto &[_, m] : members) {
                if (m.room == room && m.vip == vip) {
                    used = true;
                    break;
                }
            }
            if (!used)
                return vip;
        }
        return 0;
    }

    int room_size(const std::string &room) const {
        int n = 0;
        for (const auto &[_, m] : members)
            n += m.room == room;
        return n;
    }

    void remove_member(uint32_t token, const char *why) {
        const auto it = members.find(token);
        if (it == members.end())
            return;
        log("[" + it->second.room + "] " + it->second.nickname + " (" + ip_to_string(it->second.vip) + ") left: " + why);
        by_endpoint.erase(endpoint_key(it->second.endpoint));
        members.erase(it);
    }

    void send_members(const std::string &room) {
        std::vector<std::pair<uint32_t, std::string>> list;
        std::vector<sockaddr_in> targets;
        {
            const std::lock_guard<std::mutex> guard(mutex);
            for (const auto &[_, m] : members) {
                if (m.room != room)
                    continue;
                list.emplace_back(m.vip, m.nickname);
                targets.push_back(m.endpoint);
            }
        }
        Writer w(Type::MEMBERS);
        w.u16(static_cast<uint16_t>(list.size()));
        for (const auto &[vip, nick] : list)
            w.ip(vip).name(nick);
        for (const auto &t : targets)
            send_udp(t, w.data());
    }

    void handle_hello(const sockaddr_in &from, Reader &r) {
        uint16_t version;
        uint32_t token;
        std::string room, nick;
        if (!r.u16(version) || !r.u32(token) || !r.name(room) || !r.name(nick) || token == 0) {
            send_udp(from, Writer(Type::REFUSED).u8(static_cast<uint8_t>(RefuseReason::BAD_REQUEST)).data());
            return;
        }
        if (version != PROTOCOL_VERSION) {
            send_udp(from, Writer(Type::REFUSED).u8(static_cast<uint8_t>(RefuseReason::BAD_VERSION)).data());
            return;
        }
        if (room.empty())
            room = "default";
        if (nick.empty())
            nick = "Player";

        uint32_t vip = 0;
        uint16_t count = 0;
        bool joined = false;
        {
            const std::lock_guard<std::mutex> guard(mutex);
            auto it = members.find(token);
            if (it != members.end() && it->second.room != room) {
                remove_member(token, "changed room");
                it = members.end();
            }
            if (it == members.end()) {
                if (room_size(room) >= options.max_members_per_room) {
                    send_udp(from, Writer(Type::REFUSED).u8(static_cast<uint8_t>(RefuseReason::ROOM_FULL)).data());
                    return;
                }
                Member m;
                m.token = token;
                m.room = room;
                m.nickname = nick;
                m.vip = allocate_vip(room);
                if (!m.vip) {
                    send_udp(from, Writer(Type::REFUSED).u8(static_cast<uint8_t>(RefuseReason::ROOM_FULL)).data());
                    return;
                }
                it = members.emplace(token, m).first;
                joined = true;
            }
            // the endpoint can change (NAT rebinding): follow it
            by_endpoint.erase(endpoint_key(it->second.endpoint));
            it->second.endpoint = from;
            it->second.nickname = nick;
            it->second.last_seen = Clock::now();
            by_endpoint[endpoint_key(from)] = token;
            vip = it->second.vip;
            count = static_cast<uint16_t>(room_size(room));
        }
        if (joined)
            log("[" + room + "] " + nick + " joined from " + addr_to_string(from) + " as " + ip_to_string(vip));
        send_udp(from, Writer(Type::WELCOME).ip(vip).u32(token).u16(count).data());
        if (joined)
            send_members(room);
    }

    void handle_data(const sockaddr_in &from, const uint8_t *packet, size_t len, Reader &r) {
        uint32_t src_vip, dst_vip;
        uint16_t src_port, dst_port;
        if (!r.ip(src_vip) || !r.u16(src_port) || !r.ip(dst_vip) || !r.u16(dst_port))
            return;

        std::vector<sockaddr_in> targets;
        uint32_t real_src = 0;
        {
            const std::lock_guard<std::mutex> guard(mutex);
            const auto e = by_endpoint.find(endpoint_key(from));
            if (e == by_endpoint.end())
                return;
            auto &sender = members.at(e->second);
            sender.last_seen = Clock::now();
            real_src = sender.vip;
            const bool broadcast = dst_vip == htonl(VIRTUAL_BROADCAST) || dst_vip == 0xFFFFFFFFu;
            for (const auto &[_, m] : members) {
                if (m.room != sender.room || m.token == sender.token)
                    continue;
                if (broadcast || m.vip == dst_vip)
                    targets.push_back(m.endpoint);
            }
        }
        if (targets.empty())
            return;

        // forward as is, with the real source vip (no spoofing)
        std::vector<uint8_t> out(packet, packet + len);
        std::memcpy(out.data() + 3, &real_src, 4);
        for (const auto &t : targets)
            send_udp(t, out);
    }

    void udp_loop() {
        std::vector<uint8_t> buf(MAX_DATAGRAM + 64);
        auto last_tick = Clock::now();
        auto last_members = Clock::now();
        while (!stop_flag) {
            if (wait_readable(udp, 500) == 1) {
                sockaddr_in from{};
                socklen_t from_len = sizeof(from);
                const int n = recvfrom(udp, reinterpret_cast<char *>(buf.data()), static_cast<int>(buf.size()), 0, reinterpret_cast<sockaddr *>(&from), &from_len);
                if (n > 0) {
                    Reader r(buf.data(), n);
                    Type type;
                    if (r.header(type)) {
                        switch (type) {
                        case Type::HELLO: handle_hello(from, r); break;
                        case Type::DATA: handle_data(from, buf.data(), n, r); break;
                        case Type::PING: {
                            const std::lock_guard<std::mutex> guard(mutex);
                            const auto e = by_endpoint.find(endpoint_key(from));
                            if (e != by_endpoint.end())
                                members.at(e->second).last_seen = Clock::now();
                            break;
                        }
                        case Type::BYE: {
                            uint32_t token;
                            std::string room;
                            if (r.u32(token)) {
                                const std::lock_guard<std::mutex> guard(mutex);
                                const auto e = by_endpoint.find(endpoint_key(from));
                                if (e != by_endpoint.end() && e->second == token) {
                                    room = members.at(token).room;
                                    remove_member(token, "bye");
                                }
                            }
                            if (!room.empty())
                                send_members(room);
                            break;
                        }
                        default: break;
                        }
                    }
                }
            }

            const auto now = Clock::now();
            if (now - last_tick >= std::chrono::seconds(1)) {
                last_tick = now;
                std::vector<std::string> changed;
                {
                    const std::lock_guard<std::mutex> guard(mutex);
                    std::vector<uint32_t> expired;
                    for (const auto &[token, m] : members) {
                        if (now - m.last_seen > std::chrono::seconds(MEMBER_TIMEOUT_SEC))
                            expired.push_back(token);
                    }
                    for (const auto token : expired) {
                        changed.push_back(members.at(token).room);
                        remove_member(token, "timeout");
                    }
                }
                for (const auto &room : changed)
                    send_members(room);
            }
            if (now - last_members >= std::chrono::seconds(5)) {
                last_members = now;
                std::vector<std::string> rooms;
                {
                    const std::lock_guard<std::mutex> guard(mutex);
                    for (const auto &[_, m] : members) {
                        if (std::find(rooms.begin(), rooms.end(), m.room) == rooms.end())
                            rooms.push_back(m.room);
                    }
                }
                for (const auto &room : rooms)
                    send_members(room);
            }
        }
    }

    static void handle_tcp(std::shared_ptr<Impl> self, sock_t conn) {
        set_nodelay(conn);
        uint8_t head[3];
        Type type;
        Reader hr(head, sizeof(head));
        if (!recv_all(conn, head, sizeof(head), 5000) || !hr.header(type)) {
            close_sock(conn);
            return;
        }

        if (type == Type::STREAM_OPEN) {
            uint8_t body[12];
            if (!recv_all(conn, body, sizeof(body), 5000)) {
                close_sock(conn);
                return;
            }
            Reader r(body, sizeof(body));
            uint32_t token, dst_vip;
            uint16_t dst_port, src_port;
            r.u32(token);
            r.ip(dst_vip);
            r.u16(dst_port);
            r.u16(src_port);

            sockaddr_in target{};
            uint32_t src_vip = 0;
            bool found = false;
            {
                const std::lock_guard<std::mutex> guard(self->mutex);
                const auto it = self->members.find(token);
                if (it != self->members.end()) {
                    src_vip = it->second.vip;
                    for (const auto &[_, m] : self->members) {
                        if (m.room == it->second.room && m.vip == dst_vip && m.token != token) {
                            target = m.endpoint;
                            found = true;
                            break;
                        }
                    }
                }
            }
            if (!found) {
                close_sock(conn);
                return;
            }

            uint32_t conn_id;
            {
                const std::lock_guard<std::mutex> guard(self->pending_mutex);
                conn_id = self->next_conn_id++;
                self->pending[conn_id] = {};
            }
            const auto incoming = Writer(Type::STREAM_INCOMING).u32(conn_id).ip(src_vip).u16(src_port).u16(dst_port).data();

            sock_t acceptor = INVALID_SOCK;
            const auto deadline = Clock::now() + std::chrono::seconds(10);
            auto next_notify = Clock::now();
            {
                std::unique_lock<std::mutex> lock(self->pending_mutex);
                while (!self->pending[conn_id].done && Clock::now() < deadline && !self->stop_flag) {
                    if (Clock::now() >= next_notify) {
                        // UDP can drop it: say it again until the other side answers
                        lock.unlock();
                        self->send_udp(target, incoming);
                        lock.lock();
                        next_notify = Clock::now() + std::chrono::milliseconds(500);
                    }
                    self->pending_cv.wait_for(lock, std::chrono::milliseconds(100));
                }
                acceptor = self->pending[conn_id].acceptor;
                self->pending.erase(conn_id);
            }
            if (acceptor == INVALID_SOCK) {
                close_sock(conn);
                return;
            }
            splice(conn, acceptor, &self->stop_splice);
            close_sock(conn);
            close_sock(acceptor);
            return;
        }

        if (type == Type::STREAM_ACCEPT) {
            uint8_t body[8];
            if (!recv_all(conn, body, sizeof(body), 5000)) {
                close_sock(conn);
                return;
            }
            Reader r(body, sizeof(body));
            uint32_t token, conn_id;
            r.u32(token);
            r.u32(conn_id);
            {
                const std::lock_guard<std::mutex> guard(self->pending_mutex);
                const auto it = self->pending.find(conn_id);
                if (it != self->pending.end() && !it->second.done) {
                    it->second.acceptor = conn;
                    it->second.done = true;
                    self->pending_cv.notify_all();
                    return; // the opener's thread owns it now
                }
            }
            close_sock(conn);
            return;
        }

        close_sock(conn);
    }

    static void tcp_loop(std::shared_ptr<Impl> self) {
        while (!self->stop_flag) {
            if (wait_readable(self->tcp, 500) != 1)
                continue;
            const sock_t conn = accept(self->tcp, nullptr, nullptr);
            if (conn == INVALID_SOCK)
                continue;
            std::thread(handle_tcp, self, conn).detach();
        }
    }
};

Server::Server() = default;

Server::~Server() {
    stop();
}

bool Server::start(const Options &options, std::string &error) {
    stop();
    if (!init_sockets()) {
        error = "socket library init failed";
        return false;
    }
    auto i = std::make_shared<Impl>();
    i->options = options;
    const uint16_t port = options.port ? options.port : DEFAULT_PORT;

    i->udp = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    i->tcp = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (i->udp == INVALID_SOCK || i->tcp == INVALID_SOCK) {
        error = "could not create sockets";
        close_sock(i->udp);
        close_sock(i->tcp);
        return false;
    }
    set_reuseaddr(i->tcp);
    const sockaddr_in addr = make_addr(htonl(INADDR_ANY), port);
    if (::bind(i->udp, reinterpret_cast<const sockaddr *>(&addr), sizeof(addr)) != 0
        || ::bind(i->tcp, reinterpret_cast<const sockaddr *>(&addr), sizeof(addr)) != 0
        || listen(i->tcp, 32) != 0) {
        error = "could not bind port " + std::to_string(port) + " (already in use?)";
        close_sock(i->udp);
        close_sock(i->tcp);
        return false;
    }
    // big buffers: game traffic comes in bursts
    int size = 1 << 20;
    setsockopt(i->udp, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char *>(&size), sizeof(size));
    setsockopt(i->udp, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char *>(&size), sizeof(size));

    i->bound_port = port;
    i->udp_thread = std::thread([i] { i->udp_loop(); });
    i->tcp_thread = std::thread(Impl::tcp_loop, i);
    i->log("VitaLegacy relay listening on UDP/TCP port " + std::to_string(port));
    impl = i;
    return true;
}

void Server::stop() {
    if (!impl)
        return;
    impl->stop_flag = true;
    impl->stop_splice = true;
    impl->pending_cv.notify_all();
    if (impl->udp_thread.joinable())
        impl->udp_thread.join();
    if (impl->tcp_thread.joinable())
        impl->tcp_thread.join();
    close_sock(impl->udp);
    close_sock(impl->tcp);
    impl->log("VitaLegacy relay stopped");
    impl.reset();
}

bool Server::running() const {
    return impl != nullptr;
}

uint16_t Server::port() const {
    return impl ? impl->bound_port : 0;
}

std::vector<Server::RoomInfo> Server::rooms() const {
    std::vector<RoomInfo> out;
    if (!impl)
        return out;
    const std::lock_guard<std::mutex> guard(impl->mutex);
    for (const auto &[_, m] : impl->members) {
        auto it = std::find_if(out.begin(), out.end(), [&](const RoomInfo &r) { return r.name == m.room; });
        if (it == out.end()) {
            out.push_back({ m.room, {} });
            it = out.end() - 1;
        }
        it->members.push_back({ m.nickname, ip_to_string(m.vip), addr_to_string(m.endpoint) });
    }
    return out;
}

} // namespace relay
