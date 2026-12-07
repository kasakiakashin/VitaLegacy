// VitaLegacy - Ad-hoc relay server (standalone)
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

// Usage: vitalegacy-relay [--port N] [--max-room N]
// Run it on a PC or VPS that the players can reach (open/forward the port, UDP and TCP).

#include <adhoc_relay/protocol.h>
#include <adhoc_relay/server.h>

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <thread>

static std::atomic<bool> g_quit{ false };

static void on_signal(int) {
    g_quit = true;
}

int main(int argc, char **argv) {
    relay::Server::Options options;
    for (int i = 1; i < argc; i++) {
        if (!std::strcmp(argv[i], "--port") && i + 1 < argc)
            options.port = static_cast<uint16_t>(std::atoi(argv[++i]));
        else if (!std::strcmp(argv[i], "--max-room") && i + 1 < argc)
            options.max_members_per_room = std::max(2, std::atoi(argv[++i]));
        else {
            std::printf("VitaLegacy ad-hoc relay\n"
                        "usage: %s [--port N (default %u)] [--max-room N (default 16)]\n",
                argv[0], relay::DEFAULT_PORT);
            return 1;
        }
    }
    options.log = [](const std::string &msg) {
        const std::time_t t = std::time(nullptr);
        char ts[32];
        std::strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", std::localtime(&t));
        std::printf("[%s] %s\n", ts, msg.c_str());
        std::fflush(stdout);
    };

    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);

    relay::Server server;
    std::string error;
    if (!server.start(options, error)) {
        std::fprintf(stderr, "Failed to start: %s\n", error.c_str());
        return 1;
    }
    std::printf("Press Ctrl+C to stop.\n");
    while (!g_quit)
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    server.stop();
    return 0;
}
