// VitaLegacy - Cloud saves on Google Drive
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

// Keeps ux0:user/<user>/savedata mirrored in a "VitaLegacy_Saves" folder on the user's Google Drive.
//
// Sign-in opens the system browser on Google's page, which sends the user back to a temporary
// server on 127.0.0.1 (the OAuth "loopback" flow, with PKCE). The app only asks for the drive.file
// scope, so it only sees the files it created. Each save folder (one per game) is synced as a
// whole: when only one side changed since the last sync, that side wins; when both did, the one
// with the newest file wins. A local save is copied to savedata_backup/ before a download replaces it.

#include <cstdint>
#include <filesystem>
#include <string>

namespace cloud {

enum class AuthState {
    NotConfigured, // the build has no Google OAuth client (see cloud_sync/README.md)
    SignedOut,
    WaitingForBrowser, // the sign-in page is open; waiting for Google to send the user back
    SignedIn,
};

enum class Phase {
    Off, // sync turned off, or not signed in
    Idle, // nothing synced yet this session
    Syncing,
    Done,
    Failed,
};

struct Status {
    Phase phase = Phase::Off;
    std::string error; // English
    int64_t finished_at = 0; // time_t of the last finished sync
    int uploaded = 0;
    int downloaded = 0;
};

// Where the sign-in is kept, and the savedata folder of the current user
void set_paths(const std::filesystem::path &data_dir, const std::filesystem::path &savedata_root);
void set_enabled(bool enabled);
// Enabled and signed in
bool is_active();

AuthState auth_state();
std::string account_name();
std::string auth_error();
// Returns the URL of Google's sign-in page for the caller to open in the browser (empty on failure)
std::string start_sign_in();
void cancel_sign_in();
void sign_out();

Status status();
bool is_busy();

void sync_all_now();
// Brings the game's saves up to date before it reads them, waiting up to timeout_seconds
void sync_before_boot(const std::string &savedata_id, double timeout_seconds);
// The game wrote its save; it goes up once the writes settle
void notify_saved(const std::string &savedata_id);
void notify_game_exit(const std::string &savedata_id);

// Gives pending uploads a few seconds, then stops the worker
void shutdown();

} // namespace cloud
