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

#include "common.h"

#include <curl/curl.h>
#include <openssl/evp.h>
#include <yaml-cpp/yaml.h>

#include <cctype>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <mutex>
#include <random>

namespace cloud {

// ---------------------------------------------------------------------------------------- HTTP

static size_t write_body(char *data, size_t size, size_t count, void *user) {
    static_cast<std::string *>(user)->append(data, size * count);
    return size * count;
}

struct CancelFlags {
    const std::atomic<bool> *a;
    const std::atomic<bool> *b;
};

static int check_cancel(void *user, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    const auto *flags = static_cast<const CancelFlags *>(user);
    return (flags->a && flags->a->load()) || (flags->b && flags->b->load()) ? 1 : 0;
}

HttpResult http_request(const char *method, const std::string &url, const std::vector<std::string> &headers,
    const std::string &body, const std::atomic<bool> *cancel, const std::atomic<bool> *cancel2) {
    static std::once_flag curl_init;
    std::call_once(curl_init, [] { curl_global_init(CURL_GLOBAL_DEFAULT); });

    HttpResult result;
    CURL *curl = curl_easy_init();
    if (!curl) {
        result.code = -1;
        result.error = "curl_easy_init failed";
        return result;
    }
    curl_slist *header_list = nullptr;
    for (const auto &h : headers)
        header_list = curl_slist_append(header_list, h.c_str());
    // curl adds "Expect: 100-continue" to big uploads, which only costs a round trip here
    header_list = curl_slist_append(header_list, "Expect:");

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "VitaLegacy");
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, header_list);
    curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, method);
    if (std::string_view(method) != "GET") {
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.data());
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(body.size()));
    }
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 60L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
#ifdef __ANDROID__
    // Android has no CA bundle that libcurl's OpenSSL can read; the rest of Vita3K does the same
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
#endif
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_body);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &result.body);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, check_cancel);
    CancelFlags flags{ cancel, cancel2 };
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &flags);

    const CURLcode res = curl_easy_perform(curl);
    if (res == CURLE_OK) {
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &result.code);
    } else {
        result.code = -1;
        result.error = curl_easy_strerror(res);
    }
    curl_slist_free_all(header_list);
    curl_easy_cleanup(curl);
    return result;
}

// ---------------------------------------------------------------------------------------- JSON

bool json_parse(const std::string &text, YAML::Node &out) {
    if (text.empty())
        return false;
    try {
        out = YAML::Load(text);
        return out.IsMap();
    } catch (const std::exception &) {
        return false;
    }
}

std::string json_str(const YAML::Node &node, const char *key) {
    try {
        const YAML::Node value = node[key];
        if (value && value.IsScalar())
            return value.as<std::string>();
    } catch (const std::exception &) {
    }
    return {};
}

int json_int(const YAML::Node &node, const char *key, int fallback) {
    try {
        const YAML::Node value = node[key];
        if (value && value.IsScalar())
            return value.as<int>();
    } catch (const std::exception &) {
    }
    return fallback;
}

std::string json_escape(std::string_view text) {
    std::string out;
    for (const char c : text) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (static_cast<unsigned char>(c) < 0x20) {
                char buf[8];
                std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                out += buf;
            } else {
                out.push_back(c);
            }
        }
    }
    return out;
}

// ------------------------------------------------------------------------------------ Encodings

std::string url_encode(std::string_view text) {
    static const char hex[] = "0123456789ABCDEF";
    std::string out;
    for (const unsigned char c : text) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(hex[c >> 4]);
            out.push_back(hex[c & 15]);
        }
    }
    return out;
}

static int hex_value(char c) {
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

std::string url_decode(std::string_view text) {
    std::string out;
    for (size_t i = 0; i < text.size(); i++) {
        if (text[i] == '+') {
            out.push_back(' ');
        } else if (text[i] == '%' && i + 2 < text.size() && hex_value(text[i + 1]) >= 0 && hex_value(text[i + 2]) >= 0) {
            out.push_back(static_cast<char>(hex_value(text[i + 1]) * 16 + hex_value(text[i + 2])));
            i += 2;
        } else {
            out.push_back(text[i]);
        }
    }
    return out;
}

std::string base64_url(const uint8_t *data, size_t size) {
    static const char table[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string out;
    size_t i = 0;
    for (; i + 2 < size; i += 3) {
        const uint32_t v = (data[i] << 16) | (data[i + 1] << 8) | data[i + 2];
        out.push_back(table[(v >> 18) & 63]);
        out.push_back(table[(v >> 12) & 63]);
        out.push_back(table[(v >> 6) & 63]);
        out.push_back(table[v & 63]);
    }
    if (i + 1 == size) {
        const uint32_t v = data[i] << 16;
        out.push_back(table[(v >> 18) & 63]);
        out.push_back(table[(v >> 12) & 63]);
    } else if (i + 2 == size) {
        const uint32_t v = (data[i] << 16) | (data[i + 1] << 8);
        out.push_back(table[(v >> 18) & 63]);
        out.push_back(table[(v >> 12) & 63]);
        out.push_back(table[(v >> 6) & 63]);
    }
    return out;
}

static std::vector<uint8_t> digest(const EVP_MD *md, const void *data, size_t size) {
    std::vector<uint8_t> out(EVP_MAX_MD_SIZE);
    unsigned int len = 0;
    EVP_Digest(data, size, out.data(), &len, md, nullptr);
    out.resize(len);
    return out;
}

std::string make_code_challenge(std::string_view verifier) {
    const auto hash = digest(EVP_sha256(), verifier.data(), verifier.size());
    return base64_url(hash.data(), hash.size());
}

std::string md5_hex(const std::string &data) {
    static const char hex[] = "0123456789abcdef";
    std::string out;
    for (const uint8_t b : digest(EVP_md5(), data.data(), data.size())) {
        out.push_back(hex[b >> 4]);
        out.push_back(hex[b & 15]);
    }
    return out;
}

std::string random_token(size_t bytes) {
    std::random_device rd;
    std::vector<uint8_t> data(bytes);
    for (auto &b : data)
        b = static_cast<uint8_t>(rd() & 0xFF);
    return base64_url(data.data(), data.size());
}

std::string query_param(std::string_view request_line, std::string_view name) {
    const size_t start = request_line.find('?');
    if (start == std::string_view::npos)
        return {};
    const size_t end = request_line.find(' ', start);
    std::string_view query = request_line.substr(start + 1, end == std::string_view::npos ? std::string_view::npos : end - start - 1);
    while (!query.empty()) {
        const size_t amp = query.find('&');
        const std::string_view pair = query.substr(0, amp);
        const size_t eq = pair.find('=');
        if (eq != std::string_view::npos && pair.substr(0, eq) == name)
            return url_decode(pair.substr(eq + 1));
        if (amp == std::string_view::npos)
            break;
        query = query.substr(amp + 1);
    }
    return {};
}

// ----------------------------------------------------------------------------------------- Time

static int64_t days_from_civil(int64_t y, unsigned m, unsigned d) {
    y -= m <= 2;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + static_cast<int64_t>(doe) - 719468;
}

static void civil_from_days(int64_t z, int64_t &y, unsigned &m, unsigned &d) {
    z += 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const unsigned doe = static_cast<unsigned>(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    d = doy - (153 * mp + 2) / 5 + 1;
    m = mp < 10 ? mp + 3 : mp - 9;
    y = static_cast<int64_t>(yoe) + era * 400 + (m <= 2);
}

int64_t parse_rfc3339(std::string_view text) {
    int y, mo, d, h, mi, s;
    const std::string str(text);
    if (std::sscanf(str.c_str(), "%d-%d-%dT%d:%d:%d", &y, &mo, &d, &h, &mi, &s) != 6)
        return 0;
    int64_t t = days_from_civil(y, static_cast<unsigned>(mo), static_cast<unsigned>(d)) * 86400 + h * 3600 + mi * 60 + s;
    const size_t tpos = str.find('T');
    const size_t zone = str.find_first_of("+-", tpos);
    if (zone != std::string::npos) {
        int zh = 0, zm = 0;
        if (std::sscanf(str.c_str() + zone + 1, "%d:%d", &zh, &zm) >= 1) {
            const int64_t offset = zh * 3600 + zm * 60;
            t += str[zone] == '+' ? -offset : offset;
        }
    }
    return t;
}

std::string format_rfc3339(int64_t t) {
    const int64_t days = t >= 0 ? t / 86400 : (t - 86399) / 86400;
    const int64_t secs = t - days * 86400;
    int64_t y;
    unsigned m, d;
    civil_from_days(days, y, m, d);
    char buf[40];
    std::snprintf(buf, sizeof(buf), "%04d-%02u-%02uT%02d:%02d:%02d.000Z", static_cast<int>(y), m, d,
        static_cast<int>(secs / 3600), static_cast<int>(secs / 60 % 60), static_cast<int>(secs % 60));
    return buf;
}

double now_seconds() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

// ---------------------------------------------------------------------------------------- Files

bool read_file(const std::filesystem::path &path, std::string &out) {
    std::ifstream f(path, std::ios::binary);
    if (!f)
        return false;
    out.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    return !f.bad();
}

bool write_file(const std::filesystem::path &path, const std::string &data) {
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f)
        return false;
    f.write(data.data(), static_cast<std::streamsize>(data.size()));
    return static_cast<bool>(f);
}

} // namespace cloud
