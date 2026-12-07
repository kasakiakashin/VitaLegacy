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

// The Google OAuth client ("Desktop app") of the build. Put the real values in
// drive_config.local.h next to this file (ignored by git), or pass them as compiler defines:
//   #define GOOGLE_CLIENT_ID_DESKTOP "1234-abc.apps.googleusercontent.com"
//   #define GOOGLE_CLIENT_SECRET_DESKTOP "GOCSPX-..."

#include <cstring>

#if defined(__has_include)
#if __has_include("drive_config.local.h")
#include "drive_config.local.h"
#endif
#endif

#ifndef GOOGLE_CLIENT_ID_DESKTOP
#define GOOGLE_CLIENT_ID_DESKTOP "YOUR_DESKTOP_CLIENT_ID.apps.googleusercontent.com"
#endif

#ifndef GOOGLE_CLIENT_SECRET_DESKTOP
#define GOOGLE_CLIENT_SECRET_DESKTOP "YOUR_DESKTOP_CLIENT_SECRET"
#endif

#define GOOGLE_DRIVE_SCOPE "https://www.googleapis.com/auth/drive.file"
#define GOOGLE_DRIVE_ROOT_FOLDER "VitaLegacy_Saves"

namespace cloud {

inline bool drive_configured() {
    const char *id = GOOGLE_CLIENT_ID_DESKTOP;
    const char *secret = GOOGLE_CLIENT_SECRET_DESKTOP;
    return id[0] != '\0' && secret[0] != '\0' && std::strncmp(id, "YOUR_", 5) != 0 && std::strncmp(secret, "YOUR_", 5) != 0;
}

} // namespace cloud
