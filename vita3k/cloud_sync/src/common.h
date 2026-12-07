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

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace YAML {
class Node;
}

namespace cloud {

struct HttpResult {
    long code = 0; // negative when the request didn't reach the server
    std::string body;
    std::string error;
};

// One HTTPS request. headers are "Name: value" lines.
HttpResult http_request(const char *method, const std::string &url, const std::vector<std::string> &headers,
    const std::string &body, const std::atomic<bool> *cancel, const std::atomic<bool> *cancel2 = nullptr);

// JSON (parsed with yaml-cpp, as JSON is YAML)
bool json_parse(const std::string &text, YAML::Node &out);
std::string json_str(const YAML::Node &node, const char *key);
int json_int(const YAML::Node &node, const char *key, int fallback);
std::string json_escape(std::string_view text);

std::string url_encode(std::string_view text);
std::string url_decode(std::string_view text);
std::string base64_url(const uint8_t *data, size_t size);
std::string make_code_challenge(std::string_view verifier);
std::string md5_hex(const std::string &data);
std::string random_token(size_t bytes);
std::string query_param(std::string_view request_line, std::string_view name);

int64_t parse_rfc3339(std::string_view text);
std::string format_rfc3339(int64_t t);
double now_seconds();

bool read_file(const std::filesystem::path &path, std::string &out);
bool write_file(const std::filesystem::path &path, const std::string &data);

// Shared with the sync worker
std::filesystem::path data_dir();
void set_auth_dir(const std::filesystem::path &dir);
bool get_access_token(std::string &token, std::string &error, const std::atomic<bool> &cancel);
void invalidate_access_token();
void auth_shutdown();

} // namespace cloud
