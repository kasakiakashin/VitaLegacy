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

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace relay {

// The relay server: rooms of players, a virtual IP for each, and the forwarding of their
// ad-hoc traffic. Runs in its own threads; used by the standalone vitalegacy-relay program
// and by the emulator when it hosts a room itself.
class Server {
public:
    struct Options {
        uint16_t port = 0; // UDP and TCP port, 0 = DEFAULT_PORT
        int max_members_per_room = 16;
        std::function<void(const std::string &)> log; // optional
    };

    struct MemberInfo {
        std::string nickname;
        std::string virtual_ip;
        std::string endpoint;
    };

    struct RoomInfo {
        std::string name;
        std::vector<MemberInfo> members;
    };

    Server();
    ~Server();
    Server(const Server &) = delete;
    Server &operator=(const Server &) = delete;

    // Binds the port and starts serving. false (with the reason in error) on failure.
    bool start(const Options &options, std::string &error);
    void stop();
    bool running() const;
    uint16_t port() const;

    std::vector<RoomInfo> rooms() const;

    struct Impl;

private:
    std::shared_ptr<Impl> impl;
};

} // namespace relay
