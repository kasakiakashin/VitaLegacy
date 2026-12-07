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

// Wire protocol between the emulator's ad-hoc tunnel and the relay server.
//
// Every emulator in the same room gets a virtual IP in 10.27.0.0/16. The ad-hoc (P2P) traffic
// of the game is sent to the relay, which forwards it to the member owning the destination
// virtual IP (or to every member for a broadcast). Datagram (DGRAM_P2P) traffic goes over UDP,
// stream (STREAM_P2P) connections over TCP connections that the relay splices together.
//
// All the packets start with the magic "VL", then a type byte. Multi-byte integers are
// big-endian (network order); virtual IPs are kept in network order everywhere.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace relay {

constexpr uint16_t DEFAULT_PORT = 27312;
constexpr uint16_t PROTOCOL_VERSION = 1;

constexpr uint8_t MAGIC0 = 'V';
constexpr uint8_t MAGIC1 = 'L';

// 10.27.0.0/16
constexpr uint32_t VIRTUAL_NET = (10u << 24) | (27u << 16);
constexpr uint32_t VIRTUAL_MASK = 0xFFFF0000u;
constexpr uint32_t VIRTUAL_BROADCAST = VIRTUAL_NET | ~VIRTUAL_MASK;

constexpr size_t NAME_LEN = 32;
constexpr size_t MAX_DATAGRAM = 65000;

// Seconds without traffic after which the relay drops a member
constexpr int MEMBER_TIMEOUT_SEC = 15;
// Seconds between keepalives of the tunnel
constexpr int PING_INTERVAL_SEC = 2;

enum class Type : uint8_t {
    // UDP, tunnel -> relay: join a room. u16 version, u32 token, room[32], nick[32]
    HELLO = 1,
    // UDP, relay -> tunnel: joined. u32 vip, u32 token, u16 member count
    WELCOME = 2,
    // UDP, relay -> tunnel: refused. u8 reason, text
    REFUSED = 3,
    // UDP, tunnel -> relay: keepalive. u32 token
    PING = 4,
    // UDP, both ways: a datagram. u32 src vip, u16 src port, u32 dst vip, u16 dst port, payload
    DATA = 5,
    // UDP, relay -> tunnel: room members. u16 count, then count * (u32 vip, nick[32])
    MEMBERS = 6,
    // UDP, relay -> tunnel: someone opens a stream to us. u32 conn id, u32 src vip, u16 src port, u16 dst port
    STREAM_INCOMING = 7,
    // UDP, tunnel -> relay: leaving. u32 token
    BYE = 8,

    // TCP, tunnel -> relay, first bytes of a connection: open a stream.
    // u32 token, u32 dst vip, u16 dst port, u16 src port
    STREAM_OPEN = 20,
    // TCP, tunnel -> relay, first bytes of a connection: accept a stream. u32 token, u32 conn id
    STREAM_ACCEPT = 21,
};

enum class RefuseReason : uint8_t {
    BAD_VERSION = 1,
    ROOM_FULL = 2,
    BAD_REQUEST = 3,
};

// Header of the datagrams between a game socket and the local tunnel, on the loopback.
// game -> tunnel: addr = destination vip, port = destination port, port2 = source port
// tunnel -> game: addr = source vip, port = source port, port2 = 0
struct LoopbackHeader {
    uint32_t addr; // network order
    uint16_t port; // host order
    uint16_t port2; // host order
};
static_assert(sizeof(LoopbackHeader) == 8);
constexpr size_t LOOPBACK_HEADER_SIZE = sizeof(LoopbackHeader);

// Header a game stream socket sends to the local tunnel right after connecting to it.
struct StreamConnectHeader {
    uint32_t dst_vip; // network order
    uint16_t dst_port; // host order
    uint16_t src_port; // host order
};
static_assert(sizeof(StreamConnectHeader) == 8);

// Byte writer/reader for the wire packets
class Writer {
public:
    explicit Writer(Type type) {
        buf.push_back(MAGIC0);
        buf.push_back(MAGIC1);
        buf.push_back(static_cast<uint8_t>(type));
    }
    Writer &u8(uint8_t v) {
        buf.push_back(v);
        return *this;
    }
    Writer &u16(uint16_t v) {
        buf.push_back(static_cast<uint8_t>(v >> 8));
        buf.push_back(static_cast<uint8_t>(v));
        return *this;
    }
    Writer &u32(uint32_t v) {
        for (int i = 3; i >= 0; i--)
            buf.push_back(static_cast<uint8_t>(v >> (i * 8)));
        return *this;
    }
    // vip in network order, written as is
    Writer &ip(uint32_t v) {
        const auto *p = reinterpret_cast<const uint8_t *>(&v);
        buf.insert(buf.end(), p, p + 4);
        return *this;
    }
    Writer &name(const std::string &s) {
        std::array<uint8_t, NAME_LEN> n{};
        std::memcpy(n.data(), s.data(), std::min(s.size(), NAME_LEN - 1));
        buf.insert(buf.end(), n.begin(), n.end());
        return *this;
    }
    Writer &bytes(const void *data, size_t len) {
        const auto *p = static_cast<const uint8_t *>(data);
        buf.insert(buf.end(), p, p + len);
        return *this;
    }
    const std::vector<uint8_t> &data() const { return buf; }

private:
    std::vector<uint8_t> buf;
};

class Reader {
public:
    Reader(const uint8_t *data, size_t len)
        : p(data)
        , end(data + len) {}

    // Checks the magic and reads the type. false if not a relay packet.
    bool header(Type &type) {
        if (end - p < 3 || p[0] != MAGIC0 || p[1] != MAGIC1)
            return false;
        type = static_cast<Type>(p[2]);
        p += 3;
        return true;
    }
    bool u8(uint8_t &v) {
        if (end - p < 1)
            return false;
        v = *p++;
        return true;
    }
    bool u16(uint16_t &v) {
        if (end - p < 2)
            return false;
        v = static_cast<uint16_t>((p[0] << 8) | p[1]);
        p += 2;
        return true;
    }
    bool u32(uint32_t &v) {
        if (end - p < 4)
            return false;
        v = (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
        p += 4;
        return true;
    }
    bool ip(uint32_t &v) {
        if (end - p < 4)
            return false;
        std::memcpy(&v, p, 4);
        p += 4;
        return true;
    }
    bool name(std::string &s) {
        if (end - p < static_cast<ptrdiff_t>(NAME_LEN))
            return false;
        const auto *z = static_cast<const uint8_t *>(std::memchr(p, 0, NAME_LEN));
        s.assign(reinterpret_cast<const char *>(p), z ? z - p : NAME_LEN);
        p += NAME_LEN;
        return true;
    }
    const uint8_t *rest() const { return p; }
    size_t remaining() const { return end - p; }

private:
    const uint8_t *p;
    const uint8_t *end;
};

} // namespace relay
