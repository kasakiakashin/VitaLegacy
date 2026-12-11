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

#include <net/adhoc_iroh.h>
#include <net/adhoc_tunnel.h>

#include <util/log.h>

#include <algorithm>
#include <chrono>
#include <iterator>
#include <thread>

#ifdef USE_IROH_P2P
#include <iroh_vita3k.h>
#endif

namespace adhoc {

#ifdef USE_IROH_P2P

namespace {

std::string read_string(size_t (*fn)(char *, size_t)) {
    const size_t len = fn(nullptr, 0);
    std::string s(len + 1, '\0');
    fn(s.data(), s.size());
    s.resize(len);
    return s;
}

} // namespace

bool iroh_available() {
    return true;
}

bool iroh_create_room(uint16_t relay_port, const std::string &nickname, std::string &error) {
    tunnel_stop();
    ivf_stop();
    if (!relay_host_start(relay_port, error)) {
        error = "could not start the relay server on port " + std::to_string(relay_port) + ": " + error;
        return false;
    }
    ivf_host_start(relay_port, nickname.c_str());
    LOG_INFO("Ad-hoc P2P (iroh): creating a room as {}", nickname);
    return true;
}

bool iroh_join_room(const std::string &ticket, const std::string &nickname, std::string &error) {
    if (!iroh_ticket_valid(ticket)) {
        error = "invalid room ticket";
        return false;
    }
    tunnel_stop();
    relay_host_stop();
    ivf_join(ticket.c_str(), nickname.c_str());
    LOG_INFO("Ad-hoc P2P (iroh): joining a room as {}", nickname);
    return true;
}

bool iroh_ticket_valid(const std::string &ticket) {
    return !ticket.empty() && ivf_ticket_valid(ticket.c_str()) == 1;
}

void iroh_leave_room() {
    const bool had_room = ivf_role() != IVF_ROLE_NONE;
    tunnel_stop();
    ivf_stop();
    relay_host_stop();
    if (had_room)
        LOG_INFO("Ad-hoc P2P (iroh): left the room");
}

IrohStatus iroh_status() {
    IrohStatus st;
    st.role = static_cast<IrohRole>(ivf_role());
    st.state = static_cast<IrohState>(ivf_state());
    st.ticket = read_string(ivf_ticket);
    st.error = read_string(ivf_error);
    int32_t path = 0, rtt = -1;
    if (st.role == IrohRole::Client && ivf_connection_info(&path, &rtt)) {
        st.path = static_cast<IrohPath>(path);
        st.rtt_ms = rtt;
    }
    IvfPeerInfo peers[8]{};
    const size_t count = ivf_peers(peers, std::size(peers));
    for (size_t i = 0; i < std::min(count, std::size(peers)); i++) {
        IrohPeer p;
        p.nickname = peers[i].nickname;
        p.id = peers[i].id;
        p.is_host = peers[i].is_host != 0;
        p.is_self = peers[i].is_self != 0;
        p.path = static_cast<IrohPath>(peers[i].path);
        p.rtt_ms = peers[i].rtt_ms;
        st.peers.push_back(std::move(p));
    }
    return st;
}

bool iroh_tunnel_server(IrohRole role, const std::string &ticket, uint16_t relay_port, const std::string &nickname,
    int wait_ms, std::string &server, std::string &error) {
    // Start the room from the settings if the user did not do it from the Network tab yet
    const auto current = static_cast<IrohRole>(ivf_role());
    const auto state = static_cast<IrohState>(ivf_state());
    if (current == IrohRole::None || state == IrohState::Error) {
        if (role == IrohRole::Host) {
            if (!iroh_create_room(relay_port, nickname, error))
                return false;
        } else if (role == IrohRole::Client) {
            if (!iroh_join_room(ticket, nickname, error))
                return false;
        } else {
            error = "no P2P room: create or join one in Settings > Network";
            return false;
        }
    }

    if (static_cast<IrohRole>(ivf_role()) == IrohRole::Host) {
        // The host's own tunnel talks to its relay server directly
        if (!relay_host_running() && !relay_host_start(relay_port, error))
            return false;
        server = "127.0.0.1:" + std::to_string(relay_port);
        return true;
    }

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(wait_ms);
    while (ivf_state() == IVF_STATE_STARTING && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    if (ivf_state() != IVF_STATE_READY || !ivf_local_port()) {
        error = ivf_state() == IVF_STATE_STARTING ? "still connecting to the room host" : read_string(ivf_error);
        return false;
    }
    server = "127.0.0.1:" + std::to_string(ivf_local_port());
    return true;
}

#else // USE_IROH_P2P

bool iroh_available() {
    return false;
}

bool iroh_create_room(uint16_t, const std::string &, std::string &error) {
    error = "this build has no P2P (iroh) support";
    return false;
}

bool iroh_join_room(const std::string &, const std::string &, std::string &error) {
    error = "this build has no P2P (iroh) support";
    return false;
}

bool iroh_ticket_valid(const std::string &) {
    return false;
}

void iroh_leave_room() {}

IrohStatus iroh_status() {
    return {};
}

bool iroh_tunnel_server(IrohRole, const std::string &, uint16_t, const std::string &, int, std::string &, std::string &error) {
    error = "this build has no P2P (iroh) support";
    return false;
}

#endif // USE_IROH_P2P

} // namespace adhoc
