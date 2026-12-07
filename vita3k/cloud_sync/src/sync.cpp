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

// The sync worker: mirrors savedata/<id>/ folders with VitaLegacy_Saves/<id>/ on Google Drive.
// A file in a subfolder of a save (sce_sys/param.sfo) is kept on Drive with its relative path as name.

#include "common.h"
#include "drive_config.h"

#include <cloud_sync/google_drive.h>
#include <util/fs.h>
#include <util/log.h>

#include <yaml-cpp/yaml.h>

#include <algorithm>
#include <condition_variable>
#include <ctime>
#include <deque>
#include <memory>
#include <mutex>
#include <set>
#include <thread>

namespace cloud {

namespace stdfs = std::filesystem;

static const char *const FILES_URL = "https://www.googleapis.com/drive/v3/files";
static const char *const UPLOAD_URL = "https://www.googleapis.com/upload/drive/v3/files";
static const char *const FOLDER_MIME = "application/vnd.google-apps.folder";
static constexpr double SAVE_SETTLE_SECONDS = 3.0;
static constexpr uintmax_t MAX_FILE_SIZE = 64 * 1024 * 1024;

struct RemoteFile {
    std::string id;
    std::string md5;
    int64_t mtime = 0;
};

struct LocalFile {
    stdfs::path path;
    std::string md5;
    int64_t mtime = 0;
};

using FileHashes = std::map<std::string, std::string>;

struct Job {
    bool all = true;
    std::string folder;
    std::shared_ptr<std::atomic<bool>> done;
    std::shared_ptr<std::atomic<bool>> cancel;
};

static std::mutex g_mutex;
static std::condition_variable g_cond;
static std::thread g_thread;
static bool g_quit = false;
static std::deque<Job> g_jobs;
static std::map<std::string, double> g_dirty; // folder -> when the game last wrote it
static std::atomic<bool> g_busy{ false };
static std::atomic<bool> g_shutdown_cancel{ false };
static std::atomic<bool> g_enabled{ false };
static bool g_shut_down = false; // no worker starts after shutdown()
static Status g_status;
static std::string g_root_folder_id;
static stdfs::path g_savedata_root;

// ------------------------------------------------------------------------------------ Helpers

static bool is_safe_component(std::string_view name) {
    if (name.empty() || name.size() > 128 || name == "." || name == "..")
        return false;
    return std::none_of(name.begin(), name.end(), [](char c) {
        return c == '/' || c == '\\' || c == ':' || c == '"' || c == '*' || c == '?' || c == '<' || c == '>' || c == '|' || static_cast<unsigned char>(c) < 32;
    });
}

// "sce_sys/param.sfo": every part safe, at most a few levels deep
static bool is_safe_relative(std::string_view path) {
    if (path.empty() || path.size() > 512)
        return false;
    int depth = 0;
    while (true) {
        const size_t slash = path.find('/');
        if (!is_safe_component(path.substr(0, slash)) || ++depth > 8)
            return false;
        if (slash == std::string_view::npos)
            return true;
        path = path.substr(slash + 1);
    }
}

static int64_t to_time_t(stdfs::file_time_type ft) {
    using namespace std::chrono;
    const auto sys = time_point_cast<system_clock::duration>(ft - stdfs::file_time_type::clock::now() + system_clock::now());
    return duration_cast<seconds>(sys.time_since_epoch()).count();
}

static stdfs::path savedata_root() {
    std::lock_guard lock(g_mutex);
    return g_savedata_root;
}

// When only one side changed since the last sync, it wins; otherwise the newest file wins. Ties stay local.
enum class Direction {
    None,
    Upload,
    Download,
};

static Direction decide(const FileHashes &local, int64_t local_newest, const FileHashes &remote, int64_t remote_newest, const FileHashes &base) {
    if (local == remote)
        return Direction::None;
    if (remote.empty())
        return Direction::Upload;
    if (local.empty())
        return Direction::Download;
    if (!base.empty()) {
        const bool local_changed = local != base;
        const bool remote_changed = remote != base;
        if (local_changed && !remote_changed)
            return Direction::Upload;
        if (remote_changed && !local_changed)
            return Direction::Download;
    }
    return remote_newest > local_newest ? Direction::Download : Direction::Upload;
}

// ------------------------------------------------------------------- What was last synced

static stdfs::path state_path() {
    return data_dir() / "gdrive_sync.txt";
}

static std::map<std::string, FileHashes> load_state() {
    std::map<std::string, FileHashes> state;
    std::string text;
    if (!read_file(state_path(), text))
        return state;
    size_t pos = 0;
    while (pos < text.size()) {
        size_t end = text.find('\n', pos);
        if (end == std::string::npos)
            end = text.size();
        const std::string line = text.substr(pos, end - pos);
        pos = end + 1;
        const size_t t1 = line.find('\t');
        const size_t t2 = t1 == std::string::npos ? std::string::npos : line.find('\t', t1 + 1);
        if (t2 == std::string::npos)
            continue;
        std::string md5 = line.substr(t2 + 1);
        while (!md5.empty() && (md5.back() == '\r' || md5.back() == ' '))
            md5.pop_back();
        state[line.substr(0, t1)][line.substr(t1 + 1, t2 - t1 - 1)] = md5;
    }
    return state;
}

static void save_state(const std::map<std::string, FileHashes> &state) {
    std::string text;
    for (const auto &[folder, files] : state) {
        for (const auto &[name, md5] : files)
            text += folder + "\t" + name + "\t" + md5 + "\n";
    }
    write_file(state_path(), text);
}

// ------------------------------------------------------------------------------------ Status

static void set_phase(Phase phase, const std::string &error = "") {
    std::lock_guard lock(g_mutex);
    g_status.phase = phase;
    g_status.error = error;
    if (phase == Phase::Syncing) {
        g_status.uploaded = 0;
        g_status.downloaded = 0;
    } else if (phase == Phase::Done) {
        g_status.finished_at = static_cast<int64_t>(std::time(nullptr));
    }
}

static void count_transfer(bool upload) {
    std::lock_guard lock(g_mutex);
    (upload ? g_status.uploaded : g_status.downloaded)++;
}

bool is_active() {
    return g_enabled && auth_state() == AuthState::SignedIn;
}

Status status() {
    const bool active = is_active();
    std::lock_guard lock(g_mutex);
    Status s = g_status;
    if (!active && s.phase != Phase::Syncing)
        s.phase = Phase::Off;
    else if (s.phase == Phase::Off)
        s.phase = Phase::Idle;
    return s;
}

bool is_busy() {
    return g_busy;
}

void set_paths(const stdfs::path &dir, const stdfs::path &root) {
    set_auth_dir(dir);
    std::lock_guard lock(g_mutex);
    if (g_savedata_root != root)
        g_root_folder_id.clear();
    g_savedata_root = root;
}

void set_enabled(bool enabled) {
    g_enabled = enabled;
}

// -------------------------------------------------------------------------------- Drive API

class DriveSession {
public:
    explicit DriveSession(const std::atomic<bool> &cancel)
        : cancel_(cancel) {}

    bool connect(std::string &error) {
        return get_access_token(token_, error, cancel_);
    }

    bool cancelled() const {
        return cancel_ || g_shutdown_cancel;
    }

    // Renews the access token and tries once more when Google says it's no good
    HttpResult call(const char *method, const std::string &url, const std::string &body = {}, const std::string &mime = {}) {
        HttpResult result = call_once(method, url, body, mime);
        if (result.code == 401) {
            invalidate_access_token();
            std::string error;
            if (get_access_token(token_, error, cancel_))
                result = call_once(method, url, body, mime);
        }
        return result;
    }

private:
    HttpResult call_once(const char *method, const std::string &url, const std::string &body, const std::string &mime) {
        std::vector<std::string> headers{ "Authorization: Bearer " + token_ };
        if (!mime.empty())
            headers.push_back("Content-Type: " + mime);
        return http_request(method, url, headers, body, &cancel_, &g_shutdown_cancel);
    }

    const std::atomic<bool> &cancel_;
    std::string token_;
};

static const char *const JSON_MIME = "application/json; charset=UTF-8";

static bool find_or_create_root(DriveSession &session, std::string &root_id) {
    {
        std::lock_guard lock(g_mutex);
        if (!g_root_folder_id.empty()) {
            root_id = g_root_folder_id;
            return true;
        }
    }
    const std::string q = std::string("name='") + GOOGLE_DRIVE_ROOT_FOLDER + "' and mimeType='" + FOLDER_MIME + "' and trashed=false and 'root' in parents";
    HttpResult result = session.call("GET", std::string(FILES_URL) + "?fields=" + url_encode("files(id)") + "&q=" + url_encode(q));
    YAML::Node root;
    if (result.code != 200 || !json_parse(result.body, root)) {
        LOG_ERROR("Google Drive: looking for the {} folder failed ({}): {}{}", GOOGLE_DRIVE_ROOT_FOLDER, result.code, result.error, result.body);
        return false;
    }
    const YAML::Node found = root["files"];
    for (const auto &file : found.IsSequence() ? found : YAML::Node(YAML::NodeType::Sequence)) {
        const std::string id = json_str(file, "id");
        if (!id.empty()) {
            root_id = id;
            break;
        }
    }
    if (root_id.empty()) {
        const std::string metadata = std::string("{\"name\":\"") + GOOGLE_DRIVE_ROOT_FOLDER + "\",\"mimeType\":\"" + FOLDER_MIME + "\"}";
        result = session.call("POST", std::string(FILES_URL) + "?fields=id", metadata, JSON_MIME);
        YAML::Node created;
        if (result.code != 200 || !json_parse(result.body, created)) {
            LOG_ERROR("Google Drive: creating the {} folder failed ({}): {}", GOOGLE_DRIVE_ROOT_FOLDER, result.code, result.body);
            return false;
        }
        root_id = json_str(created, "id");
    }
    std::lock_guard lock(g_mutex);
    g_root_folder_id = root_id;
    return !root_id.empty();
}

static bool create_folder(DriveSession &session, const std::string &parent_id, const std::string &name, std::string &id) {
    const std::string metadata = "{\"name\":\"" + json_escape(name) + "\",\"mimeType\":\"" + FOLDER_MIME + "\",\"parents\":[\"" + parent_id + "\"]}";
    const HttpResult result = session.call("POST", std::string(FILES_URL) + "?fields=id", metadata, JSON_MIME);
    YAML::Node root;
    if (result.code != 200 || !json_parse(result.body, root)) {
        LOG_ERROR("Google Drive: creating folder {} failed ({}): {}", name, result.code, result.body);
        return false;
    }
    id = json_str(root, "id");
    return !id.empty();
}

// Every save folder under the root, and the files in each
static bool list_remote(DriveSession &session, const std::string &root_id, std::map<std::string, std::string> &folder_ids,
    std::map<std::string, std::map<std::string, RemoteFile>> &files) {
    std::map<std::string, std::string> folder_name_by_id;
    struct Pending {
        std::string parent;
        std::string name;
        RemoteFile file;
    };
    std::vector<Pending> pending;
    std::string page_token;
    do {
        std::string url = std::string(FILES_URL) + "?pageSize=1000&q=" + url_encode("trashed=false")
            + "&fields=" + url_encode("nextPageToken,files(id,name,mimeType,parents,md5Checksum,modifiedTime)");
        if (!page_token.empty())
            url += "&pageToken=" + url_encode(page_token);
        const HttpResult result = session.call("GET", url);
        YAML::Node root;
        if (result.code != 200 || !json_parse(result.body, root)) {
            LOG_ERROR("Google Drive: listing failed ({}): {}{}", result.code, result.error, result.body);
            return false;
        }
        page_token = json_str(root, "nextPageToken");
        const YAML::Node list = root["files"];
        if (!list.IsSequence())
            continue;
        for (const auto &file : list) {
            const std::string id = json_str(file, "id");
            const std::string name = json_str(file, "name");
            std::string parent;
            const YAML::Node parents = file["parents"];
            if (parents && parents.IsSequence() && parents.size() > 0)
                parent = parents[0].as<std::string>();
            if (id.empty())
                continue;
            if (json_str(file, "mimeType") == FOLDER_MIME) {
                if (parent == root_id && is_safe_component(name)) {
                    folder_name_by_id[id] = name;
                    folder_ids[name] = id;
                }
            } else if (is_safe_relative(name)) {
                pending.push_back({ parent, name, { id, json_str(file, "md5Checksum"), parse_rfc3339(json_str(file, "modifiedTime")) } });
            }
        }
    } while (!page_token.empty() && !session.cancelled());
    for (const auto &entry : pending) {
        const auto folder = folder_name_by_id.find(entry.parent);
        if (folder != folder_name_by_id.end())
            files[folder->second][entry.name] = entry.file;
    }
    return !session.cancelled();
}

static bool upload_file(DriveSession &session, const std::string &folder_id, const std::string &name, const std::string &existing_id,
    const std::string &data, int64_t mtime) {
    const std::string boundary = "vitalegacy-gdrive-boundary-7f3c";
    const std::string metadata = existing_id.empty()
        ? "{\"name\":\"" + json_escape(name) + "\",\"parents\":[\"" + folder_id + "\"],\"modifiedTime\":\"" + format_rfc3339(mtime) + "\"}"
        : "{\"modifiedTime\":\"" + format_rfc3339(mtime) + "\"}";
    const std::string body = "--" + boundary + "\r\nContent-Type: application/json; charset=UTF-8\r\n\r\n" + metadata
        + "\r\n--" + boundary + "\r\nContent-Type: application/octet-stream\r\n\r\n" + data + "\r\n--" + boundary + "--\r\n";
    const std::string url = std::string(UPLOAD_URL) + (existing_id.empty() ? "" : "/" + existing_id) + "?uploadType=multipart&fields=id";
    const HttpResult result = session.call(existing_id.empty() ? "POST" : "PATCH", url, body, "multipart/related; boundary=" + boundary);
    if (result.code != 200) {
        LOG_ERROR("Google Drive: upload of {} failed ({}): {}{}", name, result.code, result.error, result.body);
        return false;
    }
    return true;
}

static void trash_file(DriveSession &session, const std::string &id) {
    session.call("PATCH", std::string(FILES_URL) + "/" + id + "?fields=id", "{\"trashed\":true}", JSON_MIME);
}

// ------------------------------------------------------------------------------ Local files

static std::vector<std::string> list_local_folders() {
    std::vector<std::string> names;
    std::error_code ec;
    for (const auto &entry : stdfs::directory_iterator(savedata_root(), ec)) {
        const std::string name = fs_utils::path_to_utf8(entry.path().filename());
        if (entry.is_directory(ec) && is_safe_component(name))
            names.push_back(name);
    }
    return names;
}

static bool read_local_folder(const std::string &folder, std::map<std::string, LocalFile> &files, std::map<std::string, std::string> &contents) {
    const stdfs::path dir = savedata_root() / fs_utils::utf8_to_path(folder);
    std::error_code ec;
    if (!stdfs::is_directory(dir, ec))
        return true;
    for (auto it = stdfs::recursive_directory_iterator(dir, ec); !ec && it != stdfs::recursive_directory_iterator(); it.increment(ec)) {
        if (!it->is_regular_file(ec))
            continue;
        const auto rel_u8 = stdfs::relative(it->path(), dir, ec).generic_u8string();
        const std::string rel(rel_u8.begin(), rel_u8.end());
        if (!is_safe_relative(rel) || it->file_size(ec) > MAX_FILE_SIZE)
            continue;
        std::string data;
        if (!read_file(it->path(), data)) {
            LOG_WARN("Google Drive: couldn't read {}/{}", folder, rel);
            return false;
        }
        files[rel] = { it->path(), md5_hex(data), to_time_t(it->last_write_time(ec)) };
        contents[rel] = std::move(data);
    }
    return true;
}

static std::string backup_stamp() {
    // 2026-05-01T12:34:56.000Z -> 20260501_123456
    const std::string iso = format_rfc3339(static_cast<int64_t>(std::time(nullptr)));
    std::string out;
    for (size_t i = 0; i < 19 && i < iso.size(); i++) {
        if (iso[i] == 'T')
            out.push_back('_');
        else if (iso[i] != '-' && iso[i] != ':')
            out.push_back(iso[i]);
    }
    return out;
}

static void back_up_local_folder(const std::string &folder, const std::map<std::string, std::string> &contents) {
    if (contents.empty())
        return;
    const stdfs::path dir = savedata_root().parent_path() / "savedata_backup" / fs_utils::utf8_to_path(folder + "_" + backup_stamp());
    for (const auto &[name, data] : contents)
        write_file(dir / fs_utils::utf8_to_path(name), data);
    LOG_INFO("Google Drive: backed up {} to {}", folder, fs_utils::path_to_utf8(dir));
}

static bool write_file_atomically(const stdfs::path &target, const std::string &data) {
    stdfs::path tmp = target;
    tmp += ".tmp";
    if (!write_file(tmp, data))
        return false;
    std::error_code ec;
    stdfs::rename(tmp, target, ec);
    return !ec;
}

// --------------------------------------------------------------------------------------- Sync

static bool sync_folder(DriveSession &session, const std::string &root_id, const std::string &folder, std::map<std::string, std::string> &folder_ids,
    const std::map<std::string, RemoteFile> &remote_files, std::map<std::string, FileHashes> &state) {
    std::map<std::string, LocalFile> local_files;
    std::map<std::string, std::string> contents;
    if (!read_local_folder(folder, local_files, contents))
        return false;

    FileHashes local, remote;
    int64_t local_newest = 0, remote_newest = 0;
    for (const auto &[name, file] : local_files) {
        local[name] = file.md5;
        local_newest = std::max(local_newest, file.mtime);
    }
    for (const auto &[name, file] : remote_files) {
        remote[name] = file.md5;
        remote_newest = std::max(remote_newest, file.mtime);
    }

    const Direction direction = decide(local, local_newest, remote, remote_newest, state[folder]);
    if (direction == Direction::None) {
        state[folder] = local;
        return true;
    }

    if (direction == Direction::Upload) {
        std::string folder_id = folder_ids[folder];
        if (folder_id.empty()) {
            if (!create_folder(session, root_id, folder, folder_id))
                return false;
            folder_ids[folder] = folder_id;
        }
        for (const auto &[name, file] : local_files) {
            if (session.cancelled())
                return false;
            const auto existing = remote_files.find(name);
            if (existing != remote_files.end() && existing->second.md5 == file.md5)
                continue;
            if (!upload_file(session, folder_id, name, existing != remote_files.end() ? existing->second.id : "", contents[name], file.mtime))
                return false;
            count_transfer(true);
        }
        // The local folder is the whole save: files it no longer has go to the Drive trash
        for (const auto &[name, file] : remote_files) {
            if (!local_files.contains(name))
                trash_file(session, file.id);
        }
        state[folder] = local;
        LOG_INFO("Google Drive: uploaded the save {}", folder);
        return true;
    }

    // Download everything first, so a failure halfway leaves the local save as it was
    std::map<std::string, std::string> downloaded;
    for (const auto &[name, file] : remote_files) {
        if (session.cancelled())
            return false;
        const auto existing = local_files.find(name);
        if (existing != local_files.end() && existing->second.md5 == file.md5)
            continue;
        HttpResult result = session.call("GET", std::string(FILES_URL) + "/" + file.id + "?alt=media");
        if (result.code != 200 || (!file.md5.empty() && md5_hex(result.body) != file.md5)) {
            LOG_ERROR("Google Drive: download of {}/{} failed ({})", folder, name, result.code);
            return false;
        }
        downloaded[name] = std::move(result.body);
    }

    back_up_local_folder(folder, contents);
    const stdfs::path dir = savedata_root() / fs_utils::utf8_to_path(folder);
    for (const auto &[name, data] : downloaded) {
        if (!write_file_atomically(dir / fs_utils::utf8_to_path(name), data)) {
            LOG_ERROR("Google Drive: couldn't write {}/{}", folder, name);
            return false;
        }
        count_transfer(false);
    }
    for (const auto &[name, file] : local_files) {
        if (!remote_files.contains(name)) {
            std::error_code ec;
            stdfs::remove(file.path, ec);
        }
    }
    state[folder] = remote;
    LOG_INFO("Google Drive: downloaded the save {}", folder);
    return true;
}

static void run_job(const Job &job) {
    DriveSession session(*job.cancel);
    set_phase(Phase::Syncing);

    std::string error;
    if (!session.connect(error)) {
        set_phase(Phase::Failed, error);
        return;
    }
    std::string root_id;
    if (!find_or_create_root(session, root_id)) {
        set_phase(Phase::Failed, session.cancelled() ? "Cancelled" : "Couldn't reach Google Drive");
        return;
    }
    std::map<std::string, std::string> folder_ids;
    std::map<std::string, std::map<std::string, RemoteFile>> remote;
    if (!list_remote(session, root_id, folder_ids, remote)) {
        set_phase(Phase::Failed, session.cancelled() ? "Cancelled" : "Couldn't read the saves on Google Drive");
        return;
    }

    std::set<std::string> folders;
    if (job.all) {
        for (const auto &name : list_local_folders())
            folders.insert(name);
        for (const auto &[name, id] : folder_ids)
            folders.insert(name);
    } else {
        folders.insert(job.folder);
    }

    auto state = load_state();
    bool ok = true;
    static const std::map<std::string, RemoteFile> no_files;
    for (const auto &folder : folders) {
        if (session.cancelled()) {
            ok = false;
            break;
        }
        const auto remote_folder = remote.find(folder);
        if (!sync_folder(session, root_id, folder, folder_ids, remote_folder != remote.end() ? remote_folder->second : no_files, state))
            ok = false;
    }
    save_state(state);
    if (!ok) {
        set_phase(Phase::Failed, session.cancelled() ? "Cancelled" : "Some saves couldn't be synced");
        return;
    }
    set_phase(Phase::Done);
}

// ------------------------------------------------------------------------------------ Worker

static void worker_thread() {
    std::unique_lock lock(g_mutex);
    while (!g_quit) {
        // Saves the game wrote, once they've settled
        const double now = now_seconds();
        double next_dirty = 0.0;
        for (auto it = g_dirty.begin(); it != g_dirty.end();) {
            if (now - it->second >= SAVE_SETTLE_SECONDS) {
                g_jobs.push_back({ false, it->first, nullptr, nullptr });
                it = g_dirty.erase(it);
            } else {
                const double due = it->second + SAVE_SETTLE_SECONDS;
                next_dirty = next_dirty == 0.0 ? due : std::min(next_dirty, due);
                ++it;
            }
        }

        if (g_jobs.empty()) {
            if (next_dirty != 0.0)
                g_cond.wait_for(lock, std::chrono::milliseconds(static_cast<int>((next_dirty - now) * 1000.0) + 10));
            else
                g_cond.wait(lock);
            continue;
        }

        Job job = g_jobs.front();
        g_jobs.pop_front();
        if (!job.cancel)
            job.cancel = std::make_shared<std::atomic<bool>>(false);
        g_busy = true;
        lock.unlock();
        if (is_active())
            run_job(job);
        lock.lock();
        g_busy = false;
        if (job.done)
            *job.done = true;
    }
}

static void start_worker_locked() {
    if (g_shut_down)
        return;
    if (!g_thread.joinable()) {
        g_quit = false;
        g_shutdown_cancel = false;
        g_thread = std::thread(worker_thread);
    }
    g_cond.notify_one();
}

static void enqueue(Job job) {
    std::lock_guard lock(g_mutex);
    g_jobs.push_back(std::move(job));
    start_worker_locked();
}

void sync_all_now() {
    if (is_active())
        enqueue({ true, {}, nullptr, nullptr });
}

void sync_before_boot(const std::string &savedata_id, double timeout_seconds) {
    if (!is_active() || !is_safe_component(savedata_id))
        return;
    Job job{ false, savedata_id, std::make_shared<std::atomic<bool>>(false), std::make_shared<std::atomic<bool>>(false) };
    const auto done = job.done;
    const auto cancel = job.cancel;
    enqueue(job);
    const double deadline = now_seconds() + timeout_seconds;
    while (!*done && now_seconds() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    if (!*done) {
        // A slow network must not write saves under a game that's already running
        LOG_WARN("Google Drive: the sync of {} didn't finish in time, skipping it", savedata_id);
        *cancel = true;
    }
}

void notify_saved(const std::string &savedata_id) {
    if (!is_active() || !is_safe_component(savedata_id))
        return;
    std::lock_guard lock(g_mutex);
    g_dirty[savedata_id] = now_seconds();
    start_worker_locked();
}

void notify_game_exit(const std::string &savedata_id) {
    if (!is_active() || !is_safe_component(savedata_id))
        return;
    {
        // What the game saved goes up with the exit sync, not on its own afterwards
        std::lock_guard lock(g_mutex);
        g_dirty.erase(savedata_id);
    }
    enqueue({ false, savedata_id, nullptr, nullptr });
}

void shutdown() {
    // Gives the uploads of a game just closed (and saves still settling) a few seconds
    {
        std::lock_guard lock(g_mutex);
        if (g_thread.joinable()) {
            for (const auto &[folder, when] : g_dirty)
                g_jobs.push_back({ false, folder, nullptr, nullptr });
            g_dirty.clear();
            g_cond.notify_one();
        }
    }
    const double deadline = now_seconds() + 10.0;
    while (now_seconds() < deadline) {
        {
            std::lock_guard lock(g_mutex);
            if (!g_thread.joinable() || (g_jobs.empty() && !g_busy))
                break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    {
        std::lock_guard lock(g_mutex);
        g_quit = true;
        g_shut_down = true;
        g_shutdown_cancel = true;
        g_jobs.clear();
        g_cond.notify_one();
    }
    if (g_thread.joinable())
        g_thread.join();
    auth_shutdown();
}

} // namespace cloud
