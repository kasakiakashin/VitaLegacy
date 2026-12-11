// VitaLegacy - Zero-config internet ad-hoc over iroh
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

// P2P rooms for the ad-hoc tunnel, with no server, port forwarding or VPN to set up.
//
// The host runs the relay server (see adhoc_relay) on this computer and opens an iroh endpoint;
// the room ticket it gets is all the others need. A player who joins gets a loopback port that
// leads to the host's relay server through iroh (QUIC, UDP hole punching, public iroh relays as
// fallback), and the ad-hoc tunnel uses that port as its relay server. The host's relay server is
// the hub of the room: it replicates the broadcasts (PDP, Adhocctl, Matching) to every player.

#include <cstdint>
#include <string>
#include <vector>

namespace adhoc {

enum class IrohRole { None = 0,
    Host = 1,
    Client = 2 };
enum class IrohState { Idle = 0,
    Starting = 1,
    Ready = 2,
    Error = 3 };
enum class IrohPath { Unknown = 0,
    Direct = 1,
    Relay = 2 };

struct IrohPeer {
    std::string nickname;
    std::string id;
    bool is_host = false;
    bool is_self = false;
    IrohPath path = IrohPath::Unknown;
    int rtt_ms = -1;
};

struct IrohStatus {
    IrohRole role = IrohRole::None;
    IrohState state = IrohState::Idle;
    std::string ticket; // host, when ready
    std::string error;
    IrohPath path = IrohPath::Unknown; // client: connection to the host
    int rtt_ms = -1;
    std::vector<IrohPeer> peers;
};

// false if the build has no iroh support (USE_IROH_P2P=OFF)
bool iroh_available();

// Hosts a room: starts the relay server on relay_port and the iroh endpoint. Non-blocking;
// the ticket shows in iroh_status() once the state is Ready.
bool iroh_create_room(uint16_t relay_port, const std::string &nickname, std::string &error);
// Joins the room of a ticket. Non-blocking.
bool iroh_join_room(const std::string &ticket, const std::string &nickname, std::string &error);
bool iroh_ticket_valid(const std::string &ticket);
void iroh_leave_room();
IrohStatus iroh_status();

// For the ad-hoc init of a game: makes sure the room is up (starting it from the saved role and
// ticket if needed, waiting up to wait_ms for a join) and gives the relay address the tunnel
// should use.
bool iroh_tunnel_server(IrohRole role, const std::string &ticket, uint16_t relay_port, const std::string &nickname,
    int wait_ms, std::string &server, std::string &error);

} // namespace adhoc
