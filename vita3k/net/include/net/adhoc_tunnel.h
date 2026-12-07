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

#pragma once

// The ad-hoc tunnel: carries the game's P2P (ad-hoc) sockets through a relay server, so players
// on different networks play together as if they were on the same Wi-Fi.
//
// In tunnel mode, a P2P socket of the game is a host socket on the loopback. Its datagrams go to
// the tunnel's loopback port with a small header (destination virtual IP and port), and the tunnel
// sends them to the relay. Stream sockets connect to the tunnel's loopback TCP port, which opens a
// relayed connection to the peer. See adhoc_relay/protocol.h for the wire protocol.

#include <cstdint>
#include <string>
#include <vector>

namespace adhoc {

struct TunnelConfig {
    std::string server; // "host" or "host:port"
    std::string room;
    std::string nickname;
};

struct TunnelMember {
    uint32_t vip; // network order
    std::string nickname;
};

// Starts the tunnel and joins the room; waits up to timeout_ms for the relay to answer.
bool tunnel_start(const TunnelConfig &config, int timeout_ms, std::string &error);
void tunnel_stop();
bool tunnel_active();

// Our virtual IP (network order), and the broadcast address of the virtual network
uint32_t tunnel_vip();
uint32_t tunnel_broadcast();
std::vector<TunnelMember> tunnel_members();
std::string tunnel_status();

// Loopback ports of the tunnel (host order)
uint16_t tunnel_dgram_port();
uint16_t tunnel_stream_port();

// Virtual ports (the host port a P2P address maps to) of the game sockets
bool tunnel_register_dgram(uint16_t vport, uint16_t local_port);
void tunnel_unregister_dgram(uint16_t vport, uint16_t local_port);
bool tunnel_register_listener(uint16_t vport, uint16_t local_port);
void tunnel_unregister_listener(uint16_t vport, uint16_t local_port);
uint16_t tunnel_alloc_port();
// Who is behind a connection the tunnel made to a listening game socket (by its local port)
bool tunnel_lookup_accepted(uint16_t local_peer_port, uint32_t &vip, uint16_t &vport);

// Runs the relay server inside the emulator (hosting a room for the others)
bool relay_host_start(uint16_t port, std::string &error);
void relay_host_stop();
bool relay_host_running();

} // namespace adhoc
