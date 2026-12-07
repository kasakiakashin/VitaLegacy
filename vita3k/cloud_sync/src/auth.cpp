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

// Google sign-in: OAuth 2.0 for installed apps, loopback redirect with PKCE.

#include "common.h"
#include "drive_config.h"

#include <adhoc_relay/sockets.h>
#include <cloud_sync/google_drive.h>
#include <util/log.h>

#include <yaml-cpp/yaml.h>

#include <mutex>
#include <thread>

namespace cloud {

using relay::sock_t;

static const char *const AUTH_URL = "https://accounts.google.com/o/oauth2/v2/auth";
static const char *const TOKEN_URL = "https://oauth2.googleapis.com/token";
static const char *const REVOKE_URL = "https://oauth2.googleapis.com/revoke";
static const char *const ABOUT_URL = "https://www.googleapis.com/drive/v3/about?fields=user(emailAddress,displayName)";
static constexpr double SIGN_IN_TIMEOUT = 300.0;

static std::mutex g_mutex;
static std::filesystem::path g_data_dir;
static AuthState g_state = AuthState::SignedOut;
static bool g_loaded = false;
static std::string g_refresh_token;
static std::string g_account;
static std::string g_access_token;
static double g_access_expires = 0.0;
static std::string g_error;

static std::thread g_thread;
static std::atomic<bool> g_cancel{ false };

std::filesystem::path data_dir() {
    std::lock_guard lock(g_mutex);
    return g_data_dir;
}

static std::filesystem::path token_path_locked() {
    return g_data_dir / "gdrive.yml";
}

static void load_locked() {
    if (g_loaded || g_data_dir.empty())
        return;
    g_loaded = true;
    std::string text;
    YAML::Node root;
    if (!read_file(token_path_locked(), text) || !json_parse(text, root))
        return;
    g_refresh_token = json_str(root, "refresh_token");
    g_account = json_str(root, "account");
    if (!g_refresh_token.empty())
        g_state = AuthState::SignedIn;
}

void set_auth_dir(const std::filesystem::path &dir) {
    std::lock_guard lock(g_mutex);
    if (g_data_dir == dir)
        return;
    g_data_dir = dir;
    g_loaded = false;
    g_refresh_token.clear();
    g_account.clear();
    g_access_token.clear();
    if (g_state != AuthState::WaitingForBrowser)
        g_state = AuthState::SignedOut;
}

static void save_tokens_locked() {
    YAML::Emitter out;
    out << YAML::BeginMap << YAML::Key << "refresh_token" << YAML::Value << g_refresh_token
        << YAML::Key << "account" << YAML::Value << g_account << YAML::EndMap;
    if (!write_file(token_path_locked(), out.c_str()))
        LOG_ERROR("Google Drive: couldn't save the sign-in");
}

AuthState auth_state() {
    if (!drive_configured())
        return AuthState::NotConfigured;
    std::lock_guard lock(g_mutex);
    load_locked();
    return g_state;
}

std::string account_name() {
    std::lock_guard lock(g_mutex);
    load_locked();
    return g_state == AuthState::SignedIn ? g_account : std::string();
}

std::string auth_error() {
    std::lock_guard lock(g_mutex);
    return g_error;
}

static void set_state(AuthState state, const std::string &error) {
    std::lock_guard lock(g_mutex);
    g_state = state;
    g_error = error;
}

static void stop_thread() {
    g_cancel = true;
    if (g_thread.joinable())
        g_thread.join();
    g_cancel = false;
}

static HttpResult post_form(const char *url, const std::string &form, const std::atomic<bool> &cancel) {
    return http_request("POST", url, { "Content-Type: application/x-www-form-urlencoded" }, form, &cancel);
}

// ------------------------------------------------------------------------- Loopback redirect

static const char PAGE_HEAD[] = "<!DOCTYPE html><html><head><meta charset=\"utf-8\"><title>VitaLegacy</title>"
                                "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
                                "<style>body{background:#12141a;color:#e8eaf0;font-family:system-ui,sans-serif;display:flex;"
                                "align-items:center;justify-content:center;height:100vh;margin:0;text-align:center}"
                                ".card{background:#1c1f28;border-radius:16px;padding:40px 48px;box-shadow:0 8px 32px #0006;max-width:90vw}"
                                ".dot{width:56px;height:56px;border-radius:50%;margin:0 auto 20px;display:flex;align-items:center;"
                                "justify-content:center;font-size:30px;color:#fff}h1{font-size:1.35em;font-weight:600;margin:0 0 8px}"
                                "p{color:#9aa1b0;margin:0}pre{color:#9aa1b0;white-space:pre-wrap;word-break:break-all;text-align:left;"
                                "margin-top:16px;font-size:12px}</style></head><body><div class=\"card\">";

static void send_page(sock_t fd, const std::string &inner) {
    const std::string page = std::string(PAGE_HEAD) + inner + "</div></body></html>";
    const std::string response = "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nContent-Length: "
        + std::to_string(page.size()) + "\r\nConnection: close\r\n\r\n" + page;
    relay::send_all(fd, response.data(), response.size());
}

static void send_success_page(sock_t fd) {
    send_page(fd, "<div class=\"dot\" style=\"background:#2e9d5b\">&#10003;</div>"
                  "<h1>Conta Google conectada ao VitaLegacy!</h1>"
                  "<p>Voc\xC3\xAA j\xC3\xA1 pode fechar esta aba. Seus saves agora v\xC3\xA3o para o Google Drive.</p>"
                  "<p style=\"margin-top:6px;font-size:13px\">Google account connected. You can close this tab.</p>");
}

static void send_failure_page(sock_t fd, std::string_view detail) {
    std::string escaped;
    for (const char c : detail.substr(0, 2000)) {
        switch (c) {
        case '<': escaped += "&lt;"; break;
        case '>': escaped += "&gt;"; break;
        case '&': escaped += "&amp;"; break;
        default: escaped.push_back(c); break;
        }
    }
    send_page(fd, "<div class=\"dot\" style=\"background:#c0392b\">!</div>"
                  "<h1>N\xC3\xA3o foi poss\xC3\xADvel conectar a conta Google.</h1>"
                  "<p>Volte ao VitaLegacy e tente de novo. / Couldn't connect the Google account.</p><pre>"
            + escaped + "</pre>");
}

static bool wait_for_redirect(sock_t listener, std::string &request_line, sock_t &client) {
    const double deadline = now_seconds() + SIGN_IN_TIMEOUT;
    while (!g_cancel && now_seconds() < deadline) {
        if (relay::wait_readable(listener, 250) != 1)
            continue;
        const sock_t fd = accept(listener, nullptr, nullptr);
        if (fd == relay::INVALID_SOCK)
            continue;
        // Only the first line of the request matters
        std::string request;
        const double read_deadline = now_seconds() + 5.0;
        while (request.find("\r\n") == std::string::npos && request.size() < 16384 && now_seconds() < read_deadline && !g_cancel) {
            if (relay::wait_readable(fd, 250) != 1)
                continue;
            char buf[2048];
            const int n = static_cast<int>(recv(fd, buf, sizeof(buf), 0));
            if (n <= 0)
                break;
            request.append(buf, n);
        }
        const std::string line = request.substr(0, request.find("\r\n"));
        // Browsers also ask for /favicon.ico; only the redirect carries the state
        if (line.find("state=") == std::string::npos) {
            static const char not_found[] = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            relay::send_all(fd, not_found, sizeof(not_found) - 1);
            relay::close_sock(fd);
            continue;
        }
        request_line = line;
        client = fd;
        return true;
    }
    return false;
}

static std::string fetch_account_name(const std::string &access_token) {
    const HttpResult result = http_request("GET", ABOUT_URL, { "Authorization: Bearer " + access_token }, {}, &g_cancel);
    YAML::Node root;
    if (result.code != 200 || !json_parse(result.body, root))
        return {};
    const YAML::Node user = root["user"];
    const std::string email = json_str(user, "emailAddress");
    return email.empty() ? json_str(user, "displayName") : email;
}

static void sign_in_steps(sock_t listener, const std::string &redirect_uri, const std::string &verifier, const std::string &state) {
    std::string request_line;
    sock_t client = relay::INVALID_SOCK;
    const bool got_redirect = wait_for_redirect(listener, request_line, client);
    relay::close_sock(listener);
    if (!got_redirect) {
        set_state(AuthState::SignedOut, g_cancel ? "" : "Sign-in timed out");
        return;
    }

    const std::string code = query_param(request_line, "code");
    const std::string returned_state = query_param(request_line, "state");
    if (code.empty() || returned_state != state) {
        const std::string error = query_param(request_line, "error");
        const std::string detail = !error.empty() ? "error=" + error : (code.empty() ? "No code in the redirect" : "The state didn't match");
        LOG_ERROR("Google Drive: sign-in redirect failed: {}", detail);
        send_failure_page(client, detail);
        relay::close_sock(client);
        set_state(AuthState::SignedOut, error == "access_denied" ? "Sign-in was declined" : "Sign-in failed");
        return;
    }

    const std::string form = "code=" + url_encode(code)
        + "&client_id=" + url_encode(GOOGLE_CLIENT_ID_DESKTOP)
        + "&client_secret=" + url_encode(GOOGLE_CLIENT_SECRET_DESKTOP)
        + "&redirect_uri=" + url_encode(redirect_uri)
        + "&code_verifier=" + url_encode(verifier)
        + "&grant_type=authorization_code";
    // A failure to connect at all is retried for a while: Android can hold back the network of an
    // app in the background, which we are while the browser is in front
    HttpResult result;
    const double retry_until = now_seconds() + 90.0;
    while (true) {
        result = post_form(TOKEN_URL, form, g_cancel);
        if (result.code >= 0 || g_cancel || now_seconds() >= retry_until)
            break;
        LOG_WARN("Google Drive: token request couldn't connect ({}), retrying", result.error);
        std::this_thread::sleep_for(std::chrono::seconds(2));
    }
    YAML::Node root;
    const bool parsed = json_parse(result.body, root);
    const std::string refresh_token = parsed ? json_str(root, "refresh_token") : "";
    const std::string access_token = parsed ? json_str(root, "access_token") : "";
    if (result.code != 200 || refresh_token.empty() || access_token.empty()) {
        LOG_ERROR("Google Drive: token exchange failed ({}): {}{}", result.code, result.error, result.body);
        send_failure_page(client, "Token exchange: HTTP " + std::to_string(result.code) + "\n" + result.error + result.body);
        relay::close_sock(client);
        set_state(AuthState::SignedOut, "Sign-in failed");
        return;
    }
    send_success_page(client);
    relay::close_sock(client);

    const int expires_in = json_int(root, "expires_in", 3600);
    const std::string account = fetch_account_name(access_token);
    std::lock_guard lock(g_mutex);
    g_refresh_token = refresh_token;
    g_account = account;
    g_access_token = access_token;
    g_access_expires = now_seconds() + expires_in - 60;
    g_state = AuthState::SignedIn;
    g_error.clear();
    g_loaded = true;
    save_tokens_locked();
    LOG_INFO("Google Drive: signed in as {}", account);
}

std::string start_sign_in() {
    if (!drive_configured())
        return {};
    stop_thread();
    relay::init_sockets();

    const sock_t listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listener == relay::INVALID_SOCK) {
        set_state(AuthState::SignedOut, "Sign-in failed");
        return {};
    }
    const uint16_t port = relay::bind_loopback(listener);
    if (port == 0 || listen(listener, 4) != 0) {
        relay::close_sock(listener);
        set_state(AuthState::SignedOut, "Sign-in failed");
        return {};
    }
    const std::string redirect_uri = "http://127.0.0.1:" + std::to_string(port);
    const std::string verifier = random_token(48);
    const std::string state = random_token(16);
    const std::string url = std::string(AUTH_URL)
        + "?client_id=" + url_encode(GOOGLE_CLIENT_ID_DESKTOP)
        + "&redirect_uri=" + url_encode(redirect_uri)
        + "&response_type=code"
        + "&scope=" + url_encode(GOOGLE_DRIVE_SCOPE)
        + "&code_challenge=" + make_code_challenge(verifier)
        + "&code_challenge_method=S256"
        + "&access_type=offline"
        // Without consent, Google only hands out a refresh token the first time
        + "&prompt=consent"
        + "&state=" + state;

    set_state(AuthState::WaitingForBrowser, "");
    g_thread = std::thread([=] { sign_in_steps(listener, redirect_uri, verifier, state); });
    return url;
}

void cancel_sign_in() {
    stop_thread();
    std::lock_guard lock(g_mutex);
    if (g_state == AuthState::WaitingForBrowser)
        g_state = g_refresh_token.empty() ? AuthState::SignedOut : AuthState::SignedIn;
}

void sign_out() {
    stop_thread();
    std::string refresh_token;
    {
        std::lock_guard lock(g_mutex);
        load_locked();
        refresh_token = g_refresh_token;
        g_refresh_token.clear();
        g_account.clear();
        g_access_token.clear();
        g_access_expires = 0.0;
        g_state = AuthState::SignedOut;
        g_error.clear();
        std::error_code ec;
        std::filesystem::remove(token_path_locked(), ec);
    }
    if (!refresh_token.empty()) {
        // Revoking also drops VitaLegacy from the account's connected apps
        g_thread = std::thread([refresh_token] {
            post_form(REVOKE_URL, "token=" + url_encode(refresh_token), g_cancel);
        });
    }
}

bool get_access_token(std::string &token, std::string &error, const std::atomic<bool> &cancel) {
    std::string refresh_token;
    {
        std::lock_guard lock(g_mutex);
        load_locked();
        if (!g_access_token.empty() && now_seconds() < g_access_expires) {
            token = g_access_token;
            return true;
        }
        refresh_token = g_refresh_token;
    }
    if (refresh_token.empty()) {
        error = "Connect your Google account first";
        return false;
    }
    const std::string form = "client_id=" + url_encode(GOOGLE_CLIENT_ID_DESKTOP)
        + "&client_secret=" + url_encode(GOOGLE_CLIENT_SECRET_DESKTOP)
        + "&refresh_token=" + url_encode(refresh_token)
        + "&grant_type=refresh_token";
    const HttpResult result = post_form(TOKEN_URL, form, cancel);
    YAML::Node root;
    const bool parsed = json_parse(result.body, root);
    if (result.code == 200 && parsed) {
        const std::string access_token = json_str(root, "access_token");
        if (!access_token.empty()) {
            std::lock_guard lock(g_mutex);
            g_access_token = access_token;
            g_access_expires = now_seconds() + json_int(root, "expires_in", 3600) - 60;
            token = access_token;
            return true;
        }
    }
    if (parsed && json_str(root, "error") == "invalid_grant") {
        // Revoked by the user, or a week old while the OAuth app is still in testing
        std::lock_guard lock(g_mutex);
        std::error_code ec;
        std::filesystem::remove(token_path_locked(), ec);
        g_refresh_token.clear();
        g_account.clear();
        g_access_token.clear();
        g_state = AuthState::SignedOut;
        g_error = "Google disconnected your account. Connect it again";
        error = g_error;
        return false;
    }
    LOG_ERROR("Google Drive: token refresh failed ({}): {}{}", result.code, result.error, result.body);
    error = cancel ? "Cancelled" : "Couldn't reach Google";
    return false;
}

void invalidate_access_token() {
    std::lock_guard lock(g_mutex);
    g_access_token.clear();
    g_access_expires = 0.0;
}

void auth_shutdown() {
    stop_thread();
}

} // namespace cloud
