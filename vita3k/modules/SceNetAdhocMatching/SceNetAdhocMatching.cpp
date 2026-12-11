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

// SceNetAdhocMatching: the ad-hoc "lobby" library. A parent (host) says hello on a P2P port,
// children ask to join, the parent accepts, and the members then exchange acknowledged data.
// The messages between emulators use their own format over the emulated P2P sockets, so this
// works on a LAN and through the internet ad-hoc tunnel alike (between emulators only).

#include <module/module.h>

#include <cpu/state.h>
#include <kernel/state.h>
#include <net/socket.h>
#include <net/state.h>
#include <net/types.h>

#include <util/lock_and_find.h>
#include <util/log.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

#include <util/tracy.h>
TRACY_MODULE_NAME(SceNetAdhocMatching);

namespace {

enum SceNetAdhocMatchingErrorCode : uint32_t {
    SCE_NET_ADHOC_MATCHING_ERROR_INVALID_MODE = 0x80413101,
    SCE_NET_ADHOC_MATCHING_ERROR_INVALID_PORT = 0x80413102,
    SCE_NET_ADHOC_MATCHING_ERROR_INVALID_MAXNUM = 0x80413103,
    SCE_NET_ADHOC_MATCHING_ERROR_RXBUF_TOO_SHORT = 0x80413104,
    SCE_NET_ADHOC_MATCHING_ERROR_INVALID_OPTLEN = 0x80413105,
    SCE_NET_ADHOC_MATCHING_ERROR_INVALID_ARG = 0x80413106,
    SCE_NET_ADHOC_MATCHING_ERROR_INVALID_ID = 0x80413107,
    SCE_NET_ADHOC_MATCHING_ERROR_ID_NOT_AVAIL = 0x80413108,
    SCE_NET_ADHOC_MATCHING_ERROR_NO_SPACE = 0x80413109,
    SCE_NET_ADHOC_MATCHING_ERROR_IS_RUNNING = 0x8041310a,
    SCE_NET_ADHOC_MATCHING_ERROR_NOT_RUNNING = 0x8041310b,
    SCE_NET_ADHOC_MATCHING_ERROR_UNKNOWN_TARGET = 0x8041310c,
    SCE_NET_ADHOC_MATCHING_ERROR_TARGET_NOT_READY = 0x8041310d,
    SCE_NET_ADHOC_MATCHING_ERROR_EXCEED_MAXNUM = 0x8041310e,
    SCE_NET_ADHOC_MATCHING_ERROR_REQUEST_IN_PROGRESS = 0x8041310f,
    SCE_NET_ADHOC_MATCHING_ERROR_ALREADY_ESTABLISHED = 0x80413110,
    SCE_NET_ADHOC_MATCHING_ERROR_BUSY = 0x80413111,
    SCE_NET_ADHOC_MATCHING_ERROR_ALREADY_INITIALIZED = 0x80413112,
    SCE_NET_ADHOC_MATCHING_ERROR_NOT_INITIALIZED = 0x80413113,
    SCE_NET_ADHOC_MATCHING_ERROR_PORT_IN_USE = 0x80413114,
    SCE_NET_ADHOC_MATCHING_ERROR_STACKSIZE_TOO_SHORT = 0x80413115,
    SCE_NET_ADHOC_MATCHING_ERROR_INVALID_DATALEN = 0x80413116,
    SCE_NET_ADHOC_MATCHING_ERROR_NOT_ESTABLISHED = 0x80413117,
    SCE_NET_ADHOC_MATCHING_ERROR_DATA_BUSY = 0x80413118,
    SCE_NET_ADHOC_MATCHING_ERROR_INVALID_ALIGNMENT = 0x80413119,
};

enum Mode : int {
    MODE_PARENT = 1,
    MODE_CHILD = 2,
    MODE_P2P = 3,
};

// Events given to the handler (same values as the PSP library the Vita one comes from)
enum Event : int {
    EVENT_HELLO = 1,
    EVENT_REQUEST = 2,
    EVENT_LEAVE = 3,
    EVENT_DENY = 4,
    EVENT_CANCEL = 5,
    EVENT_ACCEPT = 6,
    EVENT_ESTABLISHED = 7,
    EVENT_TIMEOUT = 8,
    EVENT_ERROR = 9,
    EVENT_BYE = 10,
    EVENT_DATA = 11,
    EVENT_DATA_ACK = 12,
    EVENT_DATA_TIMEOUT = 13,
};

// Wire messages between emulators: u8 magic 'M', u8 version, u8 opcode, then the fields
enum Op : uint8_t {
    OP_HELLO = 1, // u8 mode, u16 optlen, opt
    OP_REQUEST = 2, // u16 optlen, opt
    OP_ACCEPT = 3, // u16 optlen, opt
    OP_ACK = 4, //
    OP_CANCEL = 5, // u16 optlen, opt
    OP_DATA = 6, // u32 seq, data
    OP_DATA_ACK = 7, // u32 seq
    OP_KEEPALIVE = 8, //
    OP_BYE = 9, //
    OP_MEMBERS = 10, // u8 count, count * u32 addr (parent -> children)
};
constexpr uint8_t WIRE_MAGIC = 'M';
constexpr uint8_t WIRE_VERSION = 1;

enum class PeerState {
    HELLO_SEEN, // we got its hello (child / p2p)
    REQUEST_SENT, // we asked it to match us
    REQUEST_RECEIVED, // it asked us to match it
    ACCEPT_SENT, // we accepted it, waiting for its ack
    ESTABLISHED,
};

using Clock = std::chrono::steady_clock;

struct Peer {
    uint32_t addr = 0; // network order
    PeerState state = PeerState::HELLO_SEEN;
    std::vector<uint8_t> opt; // opt of our last request/accept to it, resent on retransmission
    Clock::time_point last_recv;
    Clock::time_point last_send;
    int retries = 0;

    // data in flight (one at a time)
    bool data_pending = false;
    uint32_t data_seq = 0;
    std::vector<uint8_t> data;
    Clock::time_point data_last_send;
    int data_retries = 0;
    uint32_t last_recv_seq = 0;
    bool has_recv_seq = false;
};

struct PendingEvent {
    int event;
    uint32_t addr;
    std::vector<uint8_t> opt;
};

struct Context {
    int id = 0;
    int mode = 0;
    int max_members = 0;
    uint16_t port = 0;
    int rx_buffer_len = 0;
    std::chrono::microseconds hello_interval{ 0 };
    std::chrono::microseconds keepalive_interval{ 0 };
    int retry_count = 0;
    std::chrono::microseconds rexmt_interval{ 0 };
    Address handler = 0;

    bool running = false;
    std::vector<uint8_t> hello_opt;
    std::shared_ptr<P2PSocket> sock;
    SceUID thread_id = 0;
    Clock::time_point last_hello;
    Clock::time_point last_keepalive;

    std::map<uint32_t, Peer> peers;
    std::vector<uint32_t> parent_members; // child: the member list the parent sent
    std::deque<PendingEvent> events;
    uint32_t next_seq = 1;
};

struct MatchingState {
    std::recursive_mutex mutex;
    bool inited = false;
    int next_id = 1;
    std::map<int, std::shared_ptr<Context>> contexts;
};

MatchingState g_state;

int established_count(const Context &ctx) {
    return static_cast<int>(std::count_if(ctx.peers.begin(), ctx.peers.end(), [](const auto &p) {
        return p.second.state == PeerState::ESTABLISHED || p.second.state == PeerState::ACCEPT_SENT;
    }));
}

void push_event(Context &ctx, int event, uint32_t addr, const uint8_t *opt = nullptr, size_t optlen = 0) {
    PendingEvent e{ event, addr, {} };
    if (opt && optlen)
        e.opt.assign(opt, opt + optlen);
    ctx.events.push_back(std::move(e));
}

void send_to(EmuEnvState &emuenv, Context &ctx, uint32_t addr, const std::vector<uint8_t> &msg) {
    if (!ctx.sock)
        return;
    SceNetSockaddrIn to{};
    to.sin_len = sizeof(to);
    to.sin_family = AF_INET;
    to.sin_port = htons(SCE_NET_ADHOC_PORT);
    to.sin_vport = htons(ctx.port);
    to.sin_addr.s_addr = addr;
    ctx.sock->send_packet(msg.data(), static_cast<unsigned int>(msg.size()), SCE_NET_MSG_DONTWAIT, reinterpret_cast<const SceNetSockaddr *>(&to), sizeof(to));
}

std::vector<uint8_t> make_msg(Op op) {
    return { WIRE_MAGIC, WIRE_VERSION, static_cast<uint8_t>(op) };
}

void put_u16(std::vector<uint8_t> &m, uint16_t v) {
    m.push_back(static_cast<uint8_t>(v >> 8));
    m.push_back(static_cast<uint8_t>(v));
}

void put_u32(std::vector<uint8_t> &m, uint32_t v) {
    for (int i = 3; i >= 0; i--)
        m.push_back(static_cast<uint8_t>(v >> (i * 8)));
}

void put_opt(std::vector<uint8_t> &m, const std::vector<uint8_t> &opt) {
    put_u16(m, static_cast<uint16_t>(opt.size()));
    m.insert(m.end(), opt.begin(), opt.end());
}

std::vector<uint8_t> opt_msg(Op op, const std::vector<uint8_t> &opt) {
    auto m = make_msg(op);
    put_opt(m, opt);
    return m;
}

void send_members(EmuEnvState &emuenv, Context &ctx) {
    if (ctx.mode != MODE_PARENT)
        return;
    auto m = make_msg(OP_MEMBERS);
    std::vector<uint32_t> list;
    for (const auto &[addr, p] : ctx.peers) {
        if (p.state == PeerState::ESTABLISHED)
            list.push_back(addr);
    }
    m.push_back(static_cast<uint8_t>(list.size()));
    for (const auto a : list) {
        const auto *b = reinterpret_cast<const uint8_t *>(&a);
        m.insert(m.end(), b, b + 4);
    }
    for (const auto a : list)
        send_to(emuenv, ctx, a, m);
}

void become_established(EmuEnvState &emuenv, Context &ctx, Peer &peer, const uint8_t *opt, size_t optlen) {
    peer.state = PeerState::ESTABLISHED;
    peer.retries = 0;
    peer.last_recv = Clock::now();
    push_event(ctx, EVENT_ESTABLISHED, peer.addr, opt, optlen);
    send_members(emuenv, ctx);
}

void drop_peer(EmuEnvState &emuenv, Context &ctx, uint32_t addr) {
    const auto it = ctx.peers.find(addr);
    if (it == ctx.peers.end())
        return;
    const bool was_member = it->second.state == PeerState::ESTABLISHED;
    ctx.peers.erase(it);
    if (was_member)
        send_members(emuenv, ctx);
}

// A message from addr (mutex held)
void handle_message(EmuEnvState &emuenv, Context &ctx, uint32_t addr, const uint8_t *buf, size_t len) {
    if (len < 3 || buf[0] != WIRE_MAGIC || buf[1] != WIRE_VERSION)
        return;
    const uint8_t op = buf[2];
    const uint8_t *p = buf + 3;
    const uint8_t *end = buf + len;
    const auto read_opt = [&](const uint8_t *&opt, size_t &optlen) {
        if (end - p < 2)
            return false;
        optlen = (size_t(p[0]) << 8) | p[1];
        p += 2;
        if (static_cast<size_t>(end - p) < optlen)
            return false;
        opt = optlen ? p : nullptr;
        p += optlen;
        return true;
    };

    const auto now = Clock::now();
    auto it = ctx.peers.find(addr);
    if (it != ctx.peers.end())
        it->second.last_recv = now;

    switch (op) {
    case OP_HELLO: {
        if (end - p < 1)
            return;
        const int their_mode = *p++;
        const uint8_t *opt;
        size_t optlen;
        if (!read_opt(opt, optlen))
            return;
        // a child listens to parents, a p2p peer to p2p peers
        const bool wanted = (ctx.mode == MODE_CHILD && their_mode == MODE_PARENT) || (ctx.mode == MODE_P2P && their_mode == MODE_P2P);
        if (!wanted)
            return;
        if (it == ctx.peers.end()) {
            Peer peer;
            peer.addr = addr;
            peer.last_recv = now;
            it = ctx.peers.emplace(addr, std::move(peer)).first;
        }
        if (it->second.state == PeerState::HELLO_SEEN)
            push_event(ctx, EVENT_HELLO, addr, opt, optlen);
        break;
    }
    case OP_REQUEST: {
        const uint8_t *opt;
        size_t optlen;
        if (!read_opt(opt, optlen) || ctx.mode == MODE_CHILD)
            return;
        if (it != ctx.peers.end() && it->second.state != PeerState::HELLO_SEEN) {
            if (it->second.state == PeerState::REQUEST_SENT && ctx.mode == MODE_P2P) {
                // both p2p peers asked each other: match at once
                send_to(emuenv, ctx, addr, opt_msg(OP_ACCEPT, it->second.opt));
                it->second.state = PeerState::ACCEPT_SENT;
                it->second.last_send = now;
                it->second.retries = 0;
            }
            return; // repeated request
        }
        const bool full = ctx.mode == MODE_PARENT ? established_count(ctx) >= ctx.max_members - 1 : established_count(ctx) >= 1;
        if (full) {
            send_to(emuenv, ctx, addr, opt_msg(OP_CANCEL, {}));
            return;
        }
        if (it == ctx.peers.end()) {
            Peer peer;
            peer.addr = addr;
            peer.last_recv = now;
            it = ctx.peers.emplace(addr, std::move(peer)).first;
        }
        it->second.state = PeerState::REQUEST_RECEIVED;
        push_event(ctx, EVENT_REQUEST, addr, opt, optlen);
        break;
    }
    case OP_ACCEPT: {
        const uint8_t *opt;
        size_t optlen;
        if (!read_opt(opt, optlen) || it == ctx.peers.end())
            return;
        auto &peer = it->second;
        if (peer.state == PeerState::ESTABLISHED) {
            send_to(emuenv, ctx, addr, make_msg(OP_ACK)); // our ack got lost
            return;
        }
        if (peer.state != PeerState::REQUEST_SENT && peer.state != PeerState::ACCEPT_SENT)
            return;
        send_to(emuenv, ctx, addr, make_msg(OP_ACK));
        push_event(ctx, EVENT_ACCEPT, addr, opt, optlen);
        become_established(emuenv, ctx, peer, opt, optlen);
        break;
    }
    case OP_ACK: {
        if (it == ctx.peers.end() || it->second.state != PeerState::ACCEPT_SENT)
            return;
        become_established(emuenv, ctx, it->second, nullptr, 0);
        break;
    }
    case OP_CANCEL: {
        const uint8_t *opt;
        size_t optlen;
        if (!read_opt(opt, optlen) || it == ctx.peers.end())
            return;
        int event;
        switch (it->second.state) {
        case PeerState::REQUEST_SENT: event = EVENT_DENY; break;
        case PeerState::REQUEST_RECEIVED:
        case PeerState::ACCEPT_SENT: event = EVENT_CANCEL; break;
        case PeerState::ESTABLISHED: event = EVENT_LEAVE; break;
        default: return;
        }
        push_event(ctx, event, addr, opt, optlen);
        drop_peer(emuenv, ctx, addr);
        break;
    }
    case OP_DATA: {
        if (end - p < 4 || it == ctx.peers.end() || it->second.state != PeerState::ESTABLISHED)
            return;
        const uint32_t seq = (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
        p += 4;
        auto ack = make_msg(OP_DATA_ACK);
        put_u32(ack, seq);
        send_to(emuenv, ctx, addr, ack);
        if (it->second.has_recv_seq && it->second.last_recv_seq == seq)
            return; // a retransmission we already gave
        it->second.has_recv_seq = true;
        it->second.last_recv_seq = seq;
        const size_t datalen = std::min<size_t>(end - p, ctx.rx_buffer_len > 0 ? ctx.rx_buffer_len : end - p);
        push_event(ctx, EVENT_DATA, addr, p, datalen);
        break;
    }
    case OP_DATA_ACK: {
        if (end - p < 4 || it == ctx.peers.end())
            return;
        const uint32_t seq = (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
        if (it->second.data_pending && it->second.data_seq == seq) {
            it->second.data_pending = false;
            it->second.data.clear();
            push_event(ctx, EVENT_DATA_ACK, addr);
        }
        break;
    }
    case OP_KEEPALIVE:
        break;
    case OP_BYE: {
        if (it == ctx.peers.end())
            return;
        if (it->second.state != PeerState::HELLO_SEEN)
            push_event(ctx, EVENT_BYE, addr);
        drop_peer(emuenv, ctx, addr);
        break;
    }
    case OP_MEMBERS: {
        if (ctx.mode != MODE_CHILD || end - p < 1 || it == ctx.peers.end() || it->second.state != PeerState::ESTABLISHED)
            return;
        const int count = *p++;
        if (end - p < count * 4)
            return;
        ctx.parent_members.clear();
        for (int i = 0; i < count; i++) {
            uint32_t a;
            std::memcpy(&a, p + i * 4, 4);
            ctx.parent_members.push_back(a);
        }
        break;
    }
    default: break;
    }
}

// Hellos, keepalives, retransmissions and timeouts (mutex held)
void run_timers(EmuEnvState &emuenv, Context &ctx) {
    const auto now = Clock::now();

    const bool say_hello = (ctx.mode == MODE_PARENT && established_count(ctx) < ctx.max_members - 1)
        || (ctx.mode == MODE_P2P && established_count(ctx) == 0);
    if (say_hello && now - ctx.last_hello >= ctx.hello_interval) {
        auto m = make_msg(OP_HELLO);
        m.push_back(static_cast<uint8_t>(ctx.mode));
        put_opt(m, ctx.hello_opt);
        send_to(emuenv, ctx, emuenv.net.broadcastAddr, m);
        ctx.last_hello = now;
    }

    const bool keepalive_due = now - ctx.last_keepalive >= ctx.keepalive_interval;
    if (keepalive_due)
        ctx.last_keepalive = now;
    const auto member_timeout = ctx.keepalive_interval * std::max(ctx.retry_count, 1) + std::chrono::seconds(2);

    std::vector<uint32_t> to_drop;
    for (auto &[addr, peer] : ctx.peers) {
        switch (peer.state) {
        case PeerState::HELLO_SEEN:
            // a parent that stopped saying hello is gone
            if (now - peer.last_recv > std::max<std::chrono::microseconds>(ctx.hello_interval * 5, std::chrono::seconds(5)))
                to_drop.push_back(addr);
            break;
        case PeerState::REQUEST_SENT:
        case PeerState::ACCEPT_SENT:
            if (now - peer.last_send >= ctx.rexmt_interval) {
                if (peer.retries >= ctx.retry_count) {
                    push_event(ctx, EVENT_TIMEOUT, addr);
                    to_drop.push_back(addr);
                    break;
                }
                send_to(emuenv, ctx, addr, opt_msg(peer.state == PeerState::REQUEST_SENT ? OP_REQUEST : OP_ACCEPT, peer.opt));
                peer.last_send = now;
                peer.retries++;
            }
            break;
        case PeerState::REQUEST_RECEIVED:
            // the game never answered and the peer went quiet
            if (now - peer.last_recv > member_timeout)
                to_drop.push_back(addr);
            break;
        case PeerState::ESTABLISHED:
            if (keepalive_due)
                send_to(emuenv, ctx, addr, make_msg(OP_KEEPALIVE));
            if (now - peer.last_recv > member_timeout) {
                push_event(ctx, EVENT_TIMEOUT, addr);
                to_drop.push_back(addr);
                break;
            }
            if (peer.data_pending && now - peer.data_last_send >= ctx.rexmt_interval) {
                if (peer.data_retries >= ctx.retry_count) {
                    peer.data_pending = false;
                    peer.data.clear();
                    push_event(ctx, EVENT_DATA_TIMEOUT, addr);
                } else {
                    auto m = make_msg(OP_DATA);
                    put_u32(m, peer.data_seq);
                    m.insert(m.end(), peer.data.begin(), peer.data.end());
                    send_to(emuenv, ctx, addr, m);
                    peer.data_last_send = now;
                    peer.data_retries++;
                }
            }
            break;
        }
    }
    for (const auto addr : to_drop)
        drop_peer(emuenv, ctx, addr);
}

// The matching thread of a context: network, timers, and the handler calls
uint32_t matching_thread(EmuEnvState &emuenv, ThreadState &thread, std::shared_ptr<Context> ctx) {
    std::vector<uint8_t> buf(std::max(ctx->rx_buffer_len, 1024) + 64);
    while (true) {
        std::deque<PendingEvent> events;
        {
            const std::lock_guard<std::recursive_mutex> guard(g_state.mutex);
            if (!ctx->running)
                break;
            for (int n = 0; n < 64; n++) {
                SceNetSockaddrIn from{};
                unsigned int from_len = sizeof(from);
                const int res = ctx->sock->recv_packet(buf.data(), static_cast<unsigned int>(buf.size()), SCE_NET_MSG_DONTWAIT, reinterpret_cast<SceNetSockaddr *>(&from), &from_len);
                if (res <= 0)
                    break;
                if (from.sin_addr.s_addr == emuenv.net.netAddr)
                    continue; // our own broadcast
                handle_message(emuenv, *ctx, from.sin_addr.s_addr, buf.data(), res);
            }
            run_timers(emuenv, *ctx);
            events.swap(ctx->events);
        }

        // The handler runs without the lock: it calls the matching functions itself
        for (const auto &e : events) {
            const size_t optlen = e.opt.size();
            const GuestStackAlloc addr_mem(*thread.cpu, 16);
            const GuestStackAlloc opt_mem(*thread.cpu, (optlen + 15) & ~size_t(15));
            *Ptr<uint32_t>(addr_mem.address()).get(emuenv.mem) = e.addr;
            if (optlen)
                std::memcpy(Ptr<uint8_t>(opt_mem.address()).get(emuenv.mem), e.opt.data(), optlen);
            const auto result = thread.call_guest(ctx->handler, { static_cast<uint32_t>(ctx->id), static_cast<uint32_t>(e.event), addr_mem.address(), static_cast<uint32_t>(optlen), optlen ? opt_mem.address() : 0u });
            if (!result)
                return 0; // the app is ending
        }

        if (thread.delay_until(Clock::now() + std::chrono::milliseconds(10), false) != SCE_KERNEL_OK)
            return 0;
    }
    thread.exit_delete(0);
    return 0;
}

std::shared_ptr<Context> find_context(int id) {
    const auto it = g_state.contexts.find(id);
    return it == g_state.contexts.end() ? nullptr : it->second;
}

void stop_context(EmuEnvState &emuenv, Context &ctx) {
    if (!ctx.running)
        return;
    for (const auto &[addr, peer] : ctx.peers) {
        if (peer.state != PeerState::HELLO_SEEN)
            send_to(emuenv, ctx, addr, make_msg(OP_BYE));
    }
    ctx.running = false;
    ctx.peers.clear();
    ctx.parent_members.clear();
    ctx.events.clear();
    if (ctx.sock) {
        ctx.sock->close();
        ctx.sock.reset();
    }
}

} // namespace

EXPORT(int, sceNetAdhocMatchingInit, unsigned int pool_size, Ptr<void> pool_ptr) {
    TRACY_FUNC(sceNetAdhocMatchingInit, pool_size, pool_ptr);
    const std::lock_guard<std::recursive_mutex> guard(g_state.mutex);
    if (g_state.inited)
        return RET_ERROR(SCE_NET_ADHOC_MATCHING_ERROR_ALREADY_INITIALIZED);
    if (pool_size == 0)
        return RET_ERROR(SCE_NET_ADHOC_MATCHING_ERROR_INVALID_ARG);
    g_state.inited = true;
    g_state.next_id = 1;
    g_state.contexts.clear();
    return 0;
}

EXPORT(int, sceNetAdhocMatchingTerm) {
    TRACY_FUNC(sceNetAdhocMatchingTerm);
    const std::lock_guard<std::recursive_mutex> guard(g_state.mutex);
    if (!g_state.inited)
        return RET_ERROR(SCE_NET_ADHOC_MATCHING_ERROR_NOT_INITIALIZED);
    for (auto &[_, ctx] : g_state.contexts)
        stop_context(emuenv, *ctx);
    g_state.contexts.clear();
    g_state.inited = false;
    return 0;
}

EXPORT(int, sceNetAdhocMatchingCreate, int mode, int max_members, SceUShort16 port, int rx_buffer_len, unsigned int hello_interval, unsigned int keep_alive_interval, int retry_count, unsigned int rexmt_interval, Ptr<void> handler) {
    TRACY_FUNC(sceNetAdhocMatchingCreate, mode, max_members, port, rx_buffer_len, hello_interval, keep_alive_interval, retry_count, rexmt_interval, handler);
    const std::lock_guard<std::recursive_mutex> guard(g_state.mutex);
    if (!g_state.inited)
        return RET_ERROR(SCE_NET_ADHOC_MATCHING_ERROR_NOT_INITIALIZED);
    if (mode < MODE_PARENT || mode > MODE_P2P)
        return RET_ERROR(SCE_NET_ADHOC_MATCHING_ERROR_INVALID_MODE);
    if (mode != MODE_P2P && (max_members < 2 || max_members > 16))
        return RET_ERROR(SCE_NET_ADHOC_MATCHING_ERROR_INVALID_MAXNUM);
    if (port == 0)
        return RET_ERROR(SCE_NET_ADHOC_MATCHING_ERROR_INVALID_PORT);
    if (rx_buffer_len <= 0)
        return RET_ERROR(SCE_NET_ADHOC_MATCHING_ERROR_RXBUF_TOO_SHORT);
    if (!handler)
        return RET_ERROR(SCE_NET_ADHOC_MATCHING_ERROR_INVALID_ARG);
    for (const auto &[_, c] : g_state.contexts) {
        if (c->port == port)
            return RET_ERROR(SCE_NET_ADHOC_MATCHING_ERROR_PORT_IN_USE);
    }

    auto ctx = std::make_shared<Context>();
    ctx->id = g_state.next_id++;
    ctx->mode = mode;
    ctx->max_members = mode == MODE_P2P ? 2 : max_members;
    ctx->port = port;
    ctx->rx_buffer_len = rx_buffer_len;
    // sane floors: some games pass 0 for intervals they do not use
    ctx->hello_interval = std::chrono::microseconds(std::max(hello_interval, 100'000u));
    ctx->keepalive_interval = std::chrono::microseconds(std::max(keep_alive_interval, 100'000u));
    ctx->retry_count = std::max(retry_count, 1);
    ctx->rexmt_interval = std::chrono::microseconds(std::max(rexmt_interval, 50'000u));
    ctx->handler = handler.address();
    g_state.contexts[ctx->id] = ctx;
    LOG_INFO("Ad-hoc matching {} created: mode {}, max {}, port {}", ctx->id, mode, max_members, port);
    return ctx->id;
}

EXPORT(int, sceNetAdhocMatchingDelete, int id) {
    TRACY_FUNC(sceNetAdhocMatchingDelete, id);
    const std::lock_guard<std::recursive_mutex> guard(g_state.mutex);
    if (!g_state.inited)
        return RET_ERROR(SCE_NET_ADHOC_MATCHING_ERROR_NOT_INITIALIZED);
    const auto ctx = find_context(id);
    if (!ctx)
        return RET_ERROR(SCE_NET_ADHOC_MATCHING_ERROR_INVALID_ID);
    stop_context(emuenv, *ctx);
    g_state.contexts.erase(id);
    return 0;
}

EXPORT(int, sceNetAdhocMatchingStart, int id, int thread_priority, int thread_stack_size, int thread_cpu_affinity_mask, int hello_opt_len, const void *hello_opt) {
    TRACY_FUNC(sceNetAdhocMatchingStart, id, thread_priority, thread_stack_size, thread_cpu_affinity_mask, hello_opt_len, hello_opt);
    std::shared_ptr<Context> ctx;
    {
        const std::lock_guard<std::recursive_mutex> guard(g_state.mutex);
        if (!g_state.inited)
            return RET_ERROR(SCE_NET_ADHOC_MATCHING_ERROR_NOT_INITIALIZED);
        ctx = find_context(id);
        if (!ctx)
            return RET_ERROR(SCE_NET_ADHOC_MATCHING_ERROR_INVALID_ID);
        if (ctx->running)
            return RET_ERROR(SCE_NET_ADHOC_MATCHING_ERROR_IS_RUNNING);
        if (hello_opt_len < 0 || (hello_opt_len > 0 && !hello_opt))
            return RET_ERROR(SCE_NET_ADHOC_MATCHING_ERROR_INVALID_OPTLEN);

        ctx->hello_opt.assign(static_cast<const uint8_t *>(hello_opt), static_cast<const uint8_t *>(hello_opt) + hello_opt_len);

        auto sock = std::make_shared<P2PSocket>(AF_INET, SCE_NET_SOCK_DGRAM_P2P, 0);
        int one = 1;
        sock->set_socket_options(SCE_NET_SOL_SOCKET, SCE_NET_SO_BROADCAST, &one, sizeof(one));
        SceNetSockaddrIn addr{};
        addr.sin_len = sizeof(addr);
        addr.sin_family = AF_INET;
        addr.sin_port = htons(SCE_NET_ADHOC_PORT);
        addr.sin_vport = htons(ctx->port);
        if (const int err = sock->bind(reinterpret_cast<const SceNetSockaddr *>(&addr), sizeof(addr)); err < 0) {
            LOG_ERROR("Ad-hoc matching {}: could not bind port {}: {}", id, ctx->port, log_hex(err));
            sock->close();
            return RET_ERROR(SCE_NET_ADHOC_MATCHING_ERROR_PORT_IN_USE);
        }
        ctx->sock = sock;
        ctx->peers.clear();
        ctx->events.clear();
        ctx->last_hello = Clock::time_point{};
        ctx->last_keepalive = Clock::now();
        ctx->running = true;
    }

    const HostEntry entry = [&emuenv, ctx](ThreadState &thread) { return matching_thread(emuenv, thread, ctx); };
    const int priority = thread_priority > 0 ? thread_priority : SCE_KERNEL_DEFAULT_PRIORITY_USER;
    const auto created = emuenv.kernel.create_thread(emuenv.mem, "SceNetAdhocMatching", entry, priority,
        thread_cpu_affinity_mask ? thread_cpu_affinity_mask : SCE_KERNEL_THREAD_CPU_AFFINITY_MASK_DEFAULT,
        std::max(thread_stack_size, 0x4000), 0);
    const ThreadStateRef thread = created ? *created : ThreadStateRef{};
    if (!thread) {
        const std::lock_guard<std::recursive_mutex> guard(g_state.mutex);
        stop_context(emuenv, *ctx);
        return RET_ERROR(SCE_NET_ADHOC_MATCHING_ERROR_NO_SPACE);
    }
    ctx->thread_id = thread->id;
    if (const int err = thread->start(0, Ptr<void>()); err < 0) {
        const std::lock_guard<std::recursive_mutex> guard(g_state.mutex);
        stop_context(emuenv, *ctx);
        return err;
    }
    LOG_INFO("Ad-hoc matching {} started", id);
    return 0;
}

EXPORT(int, sceNetAdhocMatchingStop, int id) {
    TRACY_FUNC(sceNetAdhocMatchingStop, id);
    const std::lock_guard<std::recursive_mutex> guard(g_state.mutex);
    if (!g_state.inited)
        return RET_ERROR(SCE_NET_ADHOC_MATCHING_ERROR_NOT_INITIALIZED);
    const auto ctx = find_context(id);
    if (!ctx)
        return RET_ERROR(SCE_NET_ADHOC_MATCHING_ERROR_INVALID_ID);
    if (!ctx->running)
        return RET_ERROR(SCE_NET_ADHOC_MATCHING_ERROR_NOT_RUNNING);
    stop_context(emuenv, *ctx);
    return 0;
}

EXPORT(int, sceNetAdhocMatchingSelectTarget, int id, SceNetInAddr *target, int opt_len, const void *opt) {
    TRACY_FUNC(sceNetAdhocMatchingSelectTarget, id, target, opt_len, opt);
    const std::lock_guard<std::recursive_mutex> guard(g_state.mutex);
    if (!g_state.inited)
        return RET_ERROR(SCE_NET_ADHOC_MATCHING_ERROR_NOT_INITIALIZED);
    const auto ctx = find_context(id);
    if (!ctx)
        return RET_ERROR(SCE_NET_ADHOC_MATCHING_ERROR_INVALID_ID);
    if (!ctx->running)
        return RET_ERROR(SCE_NET_ADHOC_MATCHING_ERROR_NOT_RUNNING);
    if (!target)
        return RET_ERROR(SCE_NET_ADHOC_MATCHING_ERROR_INVALID_ARG);
    if (opt_len < 0 || (opt_len > 0 && !opt))
        return RET_ERROR(SCE_NET_ADHOC_MATCHING_ERROR_INVALID_OPTLEN);

    const auto it = ctx->peers.find(target->s_addr);
    if (it == ctx->peers.end())
        return RET_ERROR(SCE_NET_ADHOC_MATCHING_ERROR_UNKNOWN_TARGET);
    auto &peer = it->second;
    std::vector<uint8_t> opt_bytes(static_cast<const uint8_t *>(opt), static_cast<const uint8_t *>(opt) + opt_len);
    const auto now = Clock::now();

    switch (peer.state) {
    case PeerState::HELLO_SEEN:
        // ask it to match us
        if (ctx->mode == MODE_PARENT)
            return RET_ERROR(SCE_NET_ADHOC_MATCHING_ERROR_TARGET_NOT_READY);
        if (std::any_of(ctx->peers.begin(), ctx->peers.end(), [](const auto &p) { return p.second.state == PeerState::REQUEST_SENT; }))
            return RET_ERROR(SCE_NET_ADHOC_MATCHING_ERROR_REQUEST_IN_PROGRESS);
        if (established_count(*ctx) >= 1)
            return RET_ERROR(SCE_NET_ADHOC_MATCHING_ERROR_ALREADY_ESTABLISHED);
        peer.state = PeerState::REQUEST_SENT;
        peer.opt = std::move(opt_bytes);
        peer.retries = 0;
        peer.last_send = now;
        send_to(emuenv, *ctx, peer.addr, opt_msg(OP_REQUEST, peer.opt));
        return 0;
    case PeerState::REQUEST_RECEIVED:
        // accept its request
        if (ctx->mode == MODE_PARENT ? established_count(*ctx) >= ctx->max_members - 1 : established_count(*ctx) >= 1)
            return RET_ERROR(SCE_NET_ADHOC_MATCHING_ERROR_EXCEED_MAXNUM);
        peer.state = PeerState::ACCEPT_SENT;
        peer.opt = std::move(opt_bytes);
        peer.retries = 0;
        peer.last_send = now;
        send_to(emuenv, *ctx, peer.addr, opt_msg(OP_ACCEPT, peer.opt));
        return 0;
    case PeerState::REQUEST_SENT:
    case PeerState::ACCEPT_SENT:
        return RET_ERROR(SCE_NET_ADHOC_MATCHING_ERROR_REQUEST_IN_PROGRESS);
    case PeerState::ESTABLISHED:
        return RET_ERROR(SCE_NET_ADHOC_MATCHING_ERROR_ALREADY_ESTABLISHED);
    }
    return 0;
}

static int cancel_target(EmuEnvState &emuenv, const char *export_name, int id, SceNetInAddr *target, int opt_len, const void *opt) {
    const std::lock_guard<std::recursive_mutex> guard(g_state.mutex);
    if (!g_state.inited)
        return RET_ERROR(SCE_NET_ADHOC_MATCHING_ERROR_NOT_INITIALIZED);
    const auto ctx = find_context(id);
    if (!ctx)
        return RET_ERROR(SCE_NET_ADHOC_MATCHING_ERROR_INVALID_ID);
    if (!ctx->running)
        return RET_ERROR(SCE_NET_ADHOC_MATCHING_ERROR_NOT_RUNNING);
    if (!target)
        return RET_ERROR(SCE_NET_ADHOC_MATCHING_ERROR_INVALID_ARG);
    if (opt_len < 0 || (opt_len > 0 && !opt))
        return RET_ERROR(SCE_NET_ADHOC_MATCHING_ERROR_INVALID_OPTLEN);
    const auto it = ctx->peers.find(target->s_addr);
    if (it == ctx->peers.end())
        return RET_ERROR(SCE_NET_ADHOC_MATCHING_ERROR_UNKNOWN_TARGET);
    if (it->second.state != PeerState::HELLO_SEEN) {
        const std::vector<uint8_t> opt_bytes(static_cast<const uint8_t *>(opt), static_cast<const uint8_t *>(opt) + opt_len);
        send_to(emuenv, *ctx, it->first, opt_msg(OP_CANCEL, opt_bytes));
    }
    // a parent we only saw stays known: it keeps saying hello
    if (it->second.state == PeerState::HELLO_SEEN)
        return 0;
    if (ctx->mode == MODE_CHILD || ctx->mode == MODE_P2P) {
        it->second.state = PeerState::HELLO_SEEN;
        it->second.data_pending = false;
        send_members(emuenv, *ctx);
    } else {
        drop_peer(emuenv, *ctx, it->first);
    }
    return 0;
}

EXPORT(int, sceNetAdhocMatchingCancelTarget, int id, SceNetInAddr *target) {
    TRACY_FUNC(sceNetAdhocMatchingCancelTarget, id, target);
    return cancel_target(emuenv, export_name, id, target, 0, nullptr);
}

EXPORT(int, sceNetAdhocMatchingCancelTargetWithOpt, int id, SceNetInAddr *target, int opt_len, const void *opt) {
    TRACY_FUNC(sceNetAdhocMatchingCancelTargetWithOpt, id, target, opt_len, opt);
    return cancel_target(emuenv, export_name, id, target, opt_len, opt);
}

EXPORT(int, sceNetAdhocMatchingSendData, int id, SceNetInAddr *addr, int data_len, const void *data) {
    TRACY_FUNC(sceNetAdhocMatchingSendData, id, addr, data_len, data);
    const std::lock_guard<std::recursive_mutex> guard(g_state.mutex);
    if (!g_state.inited)
        return RET_ERROR(SCE_NET_ADHOC_MATCHING_ERROR_NOT_INITIALIZED);
    const auto ctx = find_context(id);
    if (!ctx)
        return RET_ERROR(SCE_NET_ADHOC_MATCHING_ERROR_INVALID_ID);
    if (!ctx->running)
        return RET_ERROR(SCE_NET_ADHOC_MATCHING_ERROR_NOT_RUNNING);
    if (!addr)
        return RET_ERROR(SCE_NET_ADHOC_MATCHING_ERROR_INVALID_ARG);
    if (data_len <= 0 || !data)
        return RET_ERROR(SCE_NET_ADHOC_MATCHING_ERROR_INVALID_DATALEN);
    const auto it = ctx->peers.find(addr->s_addr);
    if (it == ctx->peers.end())
        return RET_ERROR(SCE_NET_ADHOC_MATCHING_ERROR_UNKNOWN_TARGET);
    auto &peer = it->second;
    if (peer.state != PeerState::ESTABLISHED)
        return RET_ERROR(SCE_NET_ADHOC_MATCHING_ERROR_NOT_ESTABLISHED);
    if (peer.data_pending)
        return RET_ERROR(SCE_NET_ADHOC_MATCHING_ERROR_DATA_BUSY);

    peer.data_pending = true;
    peer.data_seq = ctx->next_seq++;
    peer.data.assign(static_cast<const uint8_t *>(data), static_cast<const uint8_t *>(data) + data_len);
    peer.data_retries = 0;
    peer.data_last_send = Clock::now();
    auto m = make_msg(OP_DATA);
    put_u32(m, peer.data_seq);
    m.insert(m.end(), peer.data.begin(), peer.data.end());
    send_to(emuenv, *ctx, peer.addr, m);
    return 0;
}

EXPORT(int, sceNetAdhocMatchingAbortSendData, int id, SceNetInAddr *addr) {
    TRACY_FUNC(sceNetAdhocMatchingAbortSendData, id, addr);
    const std::lock_guard<std::recursive_mutex> guard(g_state.mutex);
    if (!g_state.inited)
        return RET_ERROR(SCE_NET_ADHOC_MATCHING_ERROR_NOT_INITIALIZED);
    const auto ctx = find_context(id);
    if (!ctx)
        return RET_ERROR(SCE_NET_ADHOC_MATCHING_ERROR_INVALID_ID);
    if (!ctx->running)
        return RET_ERROR(SCE_NET_ADHOC_MATCHING_ERROR_NOT_RUNNING);
    if (!addr)
        return RET_ERROR(SCE_NET_ADHOC_MATCHING_ERROR_INVALID_ARG);
    const auto it = ctx->peers.find(addr->s_addr);
    if (it == ctx->peers.end())
        return RET_ERROR(SCE_NET_ADHOC_MATCHING_ERROR_UNKNOWN_TARGET);
    it->second.data_pending = false;
    it->second.data.clear();
    return 0;
}

EXPORT(int, sceNetAdhocMatchingSetHelloOpt, int id, int opt_len, const void *opt) {
    TRACY_FUNC(sceNetAdhocMatchingSetHelloOpt, id, opt_len, opt);
    const std::lock_guard<std::recursive_mutex> guard(g_state.mutex);
    if (!g_state.inited)
        return RET_ERROR(SCE_NET_ADHOC_MATCHING_ERROR_NOT_INITIALIZED);
    const auto ctx = find_context(id);
    if (!ctx)
        return RET_ERROR(SCE_NET_ADHOC_MATCHING_ERROR_INVALID_ID);
    if (!ctx->running)
        return RET_ERROR(SCE_NET_ADHOC_MATCHING_ERROR_NOT_RUNNING);
    if (opt_len < 0 || (opt_len > 0 && !opt))
        return RET_ERROR(SCE_NET_ADHOC_MATCHING_ERROR_INVALID_OPTLEN);
    ctx->hello_opt.assign(static_cast<const uint8_t *>(opt), static_cast<const uint8_t *>(opt) + opt_len);
    return 0;
}

EXPORT(int, sceNetAdhocMatchingGetHelloOpt, int id, unsigned int *opt_len, void *opt) {
    TRACY_FUNC(sceNetAdhocMatchingGetHelloOpt, id, opt_len, opt);
    const std::lock_guard<std::recursive_mutex> guard(g_state.mutex);
    if (!g_state.inited)
        return RET_ERROR(SCE_NET_ADHOC_MATCHING_ERROR_NOT_INITIALIZED);
    const auto ctx = find_context(id);
    if (!ctx)
        return RET_ERROR(SCE_NET_ADHOC_MATCHING_ERROR_INVALID_ID);
    if (!opt_len)
        return RET_ERROR(SCE_NET_ADHOC_MATCHING_ERROR_INVALID_ARG);
    const auto size = static_cast<unsigned int>(ctx->hello_opt.size());
    if (opt && *opt_len)
        std::memcpy(opt, ctx->hello_opt.data(), std::min(size, *opt_len));
    *opt_len = size;
    return 0;
}

EXPORT(int, sceNetAdhocMatchingGetMembers, int id, unsigned int *members_count, SceNetInAddr *members) {
    TRACY_FUNC(sceNetAdhocMatchingGetMembers, id, members_count, members);
    const std::lock_guard<std::recursive_mutex> guard(g_state.mutex);
    if (!g_state.inited)
        return RET_ERROR(SCE_NET_ADHOC_MATCHING_ERROR_NOT_INITIALIZED);
    const auto ctx = find_context(id);
    if (!ctx)
        return RET_ERROR(SCE_NET_ADHOC_MATCHING_ERROR_INVALID_ID);
    if (!ctx->running)
        return RET_ERROR(SCE_NET_ADHOC_MATCHING_ERROR_NOT_RUNNING);
    if (!members_count)
        return RET_ERROR(SCE_NET_ADHOC_MATCHING_ERROR_INVALID_ARG);

    // ourselves first, then the parent and the other members
    std::vector<uint32_t> list{ emuenv.net.netAddr };
    for (const auto &[addr, peer] : ctx->peers) {
        if (peer.state == PeerState::ESTABLISHED)
            list.push_back(addr);
    }
    if (ctx->mode == MODE_CHILD) {
        for (const auto a : ctx->parent_members) {
            if (std::find(list.begin(), list.end(), a) == list.end())
                list.push_back(a);
        }
    }
    if (!members) {
        *members_count = static_cast<unsigned int>(list.size());
        return 0;
    }
    const auto n = std::min<unsigned int>(*members_count, static_cast<unsigned int>(list.size()));
    for (unsigned int i = 0; i < n; i++)
        members[i].s_addr = list[i];
    *members_count = n;
    return 0;
}
