// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "den/host/lan_rom_server.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <format>
#include <fstream>
#include <set>
#include <system_error>

#include "den/base/files.h"
#include "den/base/json.h"
#include "den/base/log.h"
#include "den/store/document.h"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace den::host {

namespace {

bool IsBlockedRomSystem(std::string_view system) {
    const std::string low = ToLower(Trim(system));
    for (const char* b : {"steam", "pc", "pcstream", "windows", "linux", "macos", "gog", "epic", "heroic",
                          "lutris", "itch", "droiddeck"}) {
        if (low == b) {
            return true;
        }
    }
    return low.empty();
}

std::string UrlDecode(std::string_view in) {
    auto hex_val = [](char c) -> int {
        if (c >= '0' && c <= '9') {
            return c - '0';
        }
        if (c >= 'a' && c <= 'f') {
            return c - 'a' + 10;
        }
        if (c >= 'A' && c <= 'F') {
            return c - 'A' + 10;
        }
        return -1;
    };
    std::string out;
    out.reserve(in.size());
    for (std::size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '%' && i + 2 < in.size()) {
            const int hi = hex_val(in[i + 1]);
            const int lo = hex_val(in[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        } else if (in[i] == '+') {
            out.push_back(' ');
            continue;
        }
        out.push_back(in[i]);
    }
    return out;
}

std::string QueryParam(std::string_view query, std::string_view key) {
    std::size_t pos = 0;
    while (pos < query.size()) {
        std::size_t amp = query.find('&', pos);
        if (amp == std::string_view::npos) {
            amp = query.size();
        }
        const std::string_view pair = query.substr(pos, amp - pos);
        const std::size_t eq = pair.find('=');
        if (eq != std::string_view::npos) {
            if (ToLower(pair.substr(0, eq)) == ToLower(key)) {
                return UrlDecode(pair.substr(eq + 1));
            }
        }
        pos = amp + 1;
    }
    return {};
}

#ifdef _WIN32
using NativeSock = SOCKET;
constexpr NativeSock kInvalidSock = INVALID_SOCKET;
void CloseNativeSock(NativeSock s) {
    if (s != INVALID_SOCKET) {
        closesocket(s);
    }
}
void EnsureWsa() {
    static const bool ok = [] {
        WSADATA wsa{};
        return WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
    }();
    (void)ok;
}
#else
using NativeSock = int;
constexpr NativeSock kInvalidSock = -1;
void CloseNativeSock(NativeSock s) {
    if (s >= 0) {
        close(s);
    }
}
void EnsureWsa() {}
#endif

bool SendAll(NativeSock s, const void* data, std::size_t len) {
    const auto* ptr = static_cast<const char*>(data);
    std::size_t sent = 0;
    while (sent < len) {
        const std::size_t rem = len - sent;
        const int chunk = static_cast<int>(std::min<std::size_t>(rem, 1024u * 1024u));
        const int n = static_cast<int>(send(s, ptr + sent, chunk, 0));
        if (n <= 0) {
            return false;
        }
        sent += static_cast<std::size_t>(n);
    }
    return true;
}

bool SendHttpError(NativeSock s, int code, std::string_view reason, std::string_view body) {
    const std::string resp = std::format(
        "HTTP/1.1 {} {}\r\nContent-Type: text/plain; charset=utf-8\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}",
        code, reason, body.size(), body);
    return SendAll(s, resp.data(), resp.size());
}

std::int64_t FileMtimeUnix(const std::filesystem::path& p) {
    std::error_code ec;
    const auto ft = std::filesystem::last_write_time(p, ec);
    if (ec) {
        return 0;
    }
    const auto sys_tp = std::chrono::time_point_cast<std::chrono::seconds>(
        ft - decltype(ft)::clock::now() + std::chrono::system_clock::now());
    return sys_tp.time_since_epoch().count();
}

} // namespace

std::vector<LocalRomRecord> IndexLocalRoms(const std::filesystem::path& user_data_dir) {
    std::vector<LocalRomRecord> out;
    if (user_data_dir.empty()) {
        return out;
    }
    std::set<std::string> seen_portable;
    std::set<std::string> seen_paths;

    auto add_file = [&](const std::string& system, const std::string& name, const std::filesystem::path& file_path) {
        const std::string sys = ToLower(Trim(system));
        if (IsBlockedRomSystem(sys)) {
            return;
        }
        std::error_code ec;
        if (!std::filesystem::is_regular_file(file_path, ec)) {
            return;
        }
        const std::string filename = PathToUtf8(file_path.filename());
        if (filename.empty() || filename.ends_with(".sync-part")) {
            return;
        }
        const std::string low_path = ToLower(PathToUtf8(file_path));
        if (!seen_paths.insert(low_path).second) {
            return;
        }
        const std::string portable = "games/" + sys + "/" + filename;
        const std::string low_portable = ToLower(portable);
        if (!seen_portable.insert(low_portable).second) {
            return;
        }
        const std::uint64_t sz = std::filesystem::file_size(file_path, ec);
        if (ec) {
            return;
        }
        LocalRomRecord rec;
        rec.system = sys;
        rec.name = !name.empty() ? name : PathToUtf8(file_path.stem());
        rec.filename = filename;
        rec.portable_path = portable;
        rec.local_path = file_path;
        rec.size = sz;
        rec.mtime = FileMtimeUnix(file_path);
        out.push_back(std::move(rec));
    };

    // Primary index: <user_data_dir>/library/cache.json (populated by EmuDEN's library scanner) or legacy root cache.json.
    for (const auto& cache_path : {user_data_dir / "library" / "cache.json", user_data_dir / "cache.json"}) {
        if (const auto cache_doc = store::LoadDocument(cache_path)) {
            if (const JsonValue* entries = cache_doc->data.Find("entries");
                entries && entries->kind == JsonValue::Kind::Array) {
                for (const JsonValue& item : entries->items) {
                    const std::string sys = item.String("system");
                    const std::string name = item.String("name");
                    const std::string path = item.String("path");
                    if (!sys.empty() && !path.empty()) {
                        add_file(sys, name, PathFromUtf8(path));
                    }
                }
            }
        }
    }

    // Secondary scan: <user_data_dir>/library/library.json folders (picks up freshly added ROMs).
    for (const auto& lib_path : {user_data_dir / "library" / "library.json", user_data_dir / "library.json"}) {
        if (const auto saved_doc = store::LoadDocument(lib_path)) {
            if (const JsonValue* folders = saved_doc->data.Find("folders");
                folders && folders->kind == JsonValue::Kind::Array) {
                for (const JsonValue& folder : folders->items) {
                    const std::string folder_path = folder.String("path");
                    const std::string sys = folder.String("system");
                    if (folder_path.empty()) {
                        continue;
                    }
                    std::error_code ec;
                    const std::filesystem::path dir = PathFromUtf8(folder_path);
                    if (!std::filesystem::is_directory(dir, ec)) {
                        continue;
                    }
                    if (!sys.empty()) {
                        if (IsBlockedRomSystem(sys)) {
                            continue;
                        }
                        for (const auto& entry : std::filesystem::directory_iterator(
                                 dir, std::filesystem::directory_options::skip_permission_denied, ec)) {
                            if (entry.is_regular_file(ec)) {
                                add_file(sys, PathToUtf8(entry.path().stem()), entry.path());
                            }
                        }
                    } else {
                        for (const auto& sub : std::filesystem::directory_iterator(
                                 dir, std::filesystem::directory_options::skip_permission_denied, ec)) {
                            if (!sub.is_directory(ec)) {
                                continue;
                            }
                            const std::string sub_sys = ToLower(PathToUtf8(sub.path().filename()));
                            if (sub_sys.empty() || sub_sys.front() == '.' || IsBlockedRomSystem(sub_sys)) {
                                continue;
                            }
                            std::error_code sub_ec;
                            for (const auto& f : std::filesystem::directory_iterator(
                                     sub.path(), std::filesystem::directory_options::skip_permission_denied, sub_ec)) {
                                if (f.is_regular_file(sub_ec)) {
                                    add_file(sub_sys, PathToUtf8(f.path().stem()), f.path());
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    std::sort(out.begin(), out.end(), [](const LocalRomRecord& a, const LocalRomRecord& b) {
        return a.system != b.system ? a.system < b.system : ToLower(a.name) < ToLower(b.name);
    });
    return out;
}

LanRomServer::LanRomServer(std::filesystem::path user_data_dir,
                           std::string host_name,
                           std::string unique_id)
    : user_data_dir_(std::move(user_data_dir)),
      host_name_(std::move(host_name)),
      unique_id_(std::move(unique_id)) {}

LanRomServer::~LanRomServer() {
    Stop();
}

Status LanRomServer::Start(std::uint16_t listen_port) {
    Stop();
    EnsureWsa();
    RefreshCatalog();

    NativeSock sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (sock == kInvalidSock) {
        return Status::Fail("Could not create TCP socket for LAN ROM server.");
    }
    int opt = 1;
#ifdef _WIN32
    setsockopt(sock, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&opt), sizeof(opt));
#else
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&opt), sizeof(opt));
#endif

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(listen_port);
    if (bind(sock, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0 ||
        listen(sock, 16) != 0) {
        CloseNativeSock(sock);
        return Status::Fail(std::format("Could not bind LAN ROM server to port {}.", listen_port));
    }

    sockaddr_in bound{};
#ifdef _WIN32
    int bound_len = sizeof(bound);
#else
    socklen_t bound_len = sizeof(bound);
#endif
    if (getsockname(sock, reinterpret_cast<sockaddr*>(&bound), &bound_len) == 0) {
        bound_port_.store(ntohs(bound.sin_port));
    } else {
        bound_port_.store(listen_port);
    }

    listen_sock_ = static_cast<std::intptr_t>(sock);
    stop_requested_.store(false);
    running_.store(true);
    accept_thread_ = std::thread(&LanRomServer::AcceptLoop, this);
    return {};
}

void LanRomServer::Stop() {
    stop_requested_.store(true);
    const NativeSock s = static_cast<NativeSock>(listen_sock_);
    listen_sock_ = -1;
    if (s != kInvalidSock) {
        CloseNativeSock(s);
    }
    if (accept_thread_.joinable()) {
        accept_thread_.join();
    }
    running_.store(false);
    bound_port_.store(0);
}

void LanRomServer::RefreshCatalog() {
    std::vector<LocalRomRecord> next = IndexLocalRoms(user_data_dir_);
    std::map<std::string, LocalRomRecord> map;
    for (const LocalRomRecord& rec : next) {
        map[ToLower(rec.portable_path)] = rec;
    }
    std::lock_guard lock(catalog_mutex_);
    records_ = std::move(next);
    by_path_lower_ = std::move(map);
}

std::size_t LanRomServer::CatalogCount() const {
    std::lock_guard lock(catalog_mutex_);
    return records_.size();
}

std::vector<LocalRomRecord> LanRomServer::CatalogSnapshot() const {
    std::lock_guard lock(catalog_mutex_);
    return records_;
}

std::string LanRomServer::BuildCatalogJson() const {
    std::lock_guard lock(catalog_mutex_);
    JsonValue list = JsonArray();
    list.items.reserve(records_.size());
    for (const LocalRomRecord& rec : records_) {
        list.items.push_back(JsonObject({
            {"system", JsonString(rec.system)},
            {"name", JsonString(rec.name)},
            {"filename", JsonString(rec.filename)},
            {"path", JsonString(rec.portable_path)},
            {"size", JsonNumber(static_cast<double>(rec.size))},
            {"mtime", JsonNumber(static_cast<double>(rec.mtime))},
        }));
    }
    const JsonValue root = JsonObject({
        {"host", JsonString(host_name_)},
        {"unique_id", JsonString(unique_id_)},
        {"roms", std::move(list)},
    });
    return WriteJson(root) + "\n";
}

void LanRomServer::AcceptLoop() {
    while (!stop_requested_.load()) {
        const NativeSock srv = static_cast<NativeSock>(listen_sock_);
        if (srv == kInvalidSock) {
            break;
        }
        fd_set read_fds;
        FD_ZERO(&read_fds);
        FD_SET(srv, &read_fds);
        timeval tv{0, 200000};
        const int ready = select(static_cast<int>(srv) + 1, &read_fds, nullptr, nullptr, &tv);
        if (ready <= 0) {
            continue;
        }
        const NativeSock client = accept(srv, nullptr, nullptr);
        if (client == kInvalidSock) {
            continue;
        }
        std::thread([this, c = static_cast<std::intptr_t>(client)] { HandleClient(c); }).detach();
    }
}

void LanRomServer::HandleClient(std::intptr_t client_sock) {
    const NativeSock sock = static_cast<NativeSock>(client_sock);
    struct Closer {
        NativeSock s;
        ~Closer() {
            CloseNativeSock(s);
        }
    } closer{sock};

    int nodelay = 1;
    setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));
    int sndbuf = 1024 * 1024;
    setsockopt(sock, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&sndbuf), sizeof(sndbuf));
#ifdef _WIN32
    DWORD timeout_ms = 5000;
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout_ms), sizeof(timeout_ms));
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeout_ms), sizeof(timeout_ms));
#else
    timeval tv{5, 0};
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#endif

    std::string req;
    std::array<char, 4096> buf{};
    std::size_t hdr_end = std::string::npos;
    while (req.size() < 32768) {
        const int n = static_cast<int>(recv(sock, buf.data(), static_cast<int>(buf.size()), 0));
        if (n <= 0) {
            return;
        }
        req.append(buf.data(), static_cast<std::size_t>(n));
        hdr_end = req.find("\r\n\r\n");
        if (hdr_end != std::string::npos) {
            break;
        }
    }
    if (hdr_end == std::string::npos) {
        SendHttpError(sock, 400, "Bad Request", "Malformed HTTP request.");
        return;
    }

    const std::string_view req_view(req.data(), hdr_end);
    const std::size_t line_end = req_view.find("\r\n");
    const std::string_view request_line =
        line_end == std::string_view::npos ? req_view : req_view.substr(0, line_end);
    const std::size_t sp1 = request_line.find(' ');
    const std::size_t sp2 = sp1 == std::string_view::npos ? std::string_view::npos : request_line.find(' ', sp1 + 1);
    if (sp1 == std::string_view::npos || sp2 == std::string_view::npos) {
        SendHttpError(sock, 400, "Bad Request", "Invalid request line.");
        return;
    }
    const std::string_view method = request_line.substr(0, sp1);
    const std::string_view target = request_line.substr(sp1 + 1, sp2 - sp1 - 1);
    if (method != "GET" && method != "HEAD") {
        SendHttpError(sock, 405, "Method Not Allowed", "GET only.");
        return;
    }

    const std::size_t qmark = target.find('?');
    const std::string_view path_only = qmark == std::string_view::npos ? target : target.substr(0, qmark);
    const std::string_view query = qmark == std::string_view::npos ? std::string_view{} : target.substr(qmark + 1);

    if (path_only == "/emuden/roms/catalog") {
        RefreshCatalog();
        const std::string json = BuildCatalogJson();
        const std::string hdr = std::format(
            "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n",
            json.size());
        SendAll(sock, hdr.data(), hdr.size());
        if (method == "GET" && !json.empty()) {
            SendAll(sock, json.data(), json.size());
        }
        return;
    }

    if (path_only == "/emuden/roms/file") {
        std::string req_path = QueryParam(query, "path");
        if (req_path.empty()) {
            const std::string sys = QueryParam(query, "system");
            const std::string file = QueryParam(query, "file");
            if (!sys.empty() && !file.empty()) {
                req_path = "games/" + ToLower(sys) + "/" + file;
            }
        }
        if (req_path.find("..") != std::string::npos || req_path.find('\\') != std::string::npos) {
            SendHttpError(sock, 403, "Forbidden", "Invalid ROM path.");
            return;
        }
        LocalRomRecord rec;
        bool found_rec = false;
        {
            std::lock_guard lock(catalog_mutex_);
            auto it = by_path_lower_.find(ToLower(req_path));
            if (it != by_path_lower_.end()) {
                rec = it->second;
                found_rec = true;
            }
        }
        if (!found_rec) {
            RefreshCatalog();
            std::lock_guard lock(catalog_mutex_);
            auto it = by_path_lower_.find(ToLower(req_path));
            if (it != by_path_lower_.end()) {
                rec = it->second;
                found_rec = true;
            }
        }
        if (!found_rec) {
            SendHttpError(sock, 404, "Not Found", "ROM not found on this host.");
            return;
        }

        std::ifstream file(rec.local_path, std::ios::binary | std::ios::ate);
        if (!file.is_open()) {
            SendHttpError(sock, 404, "Not Found", "ROM file could not be opened.");
            return;
        }
        const std::uint64_t total_size = static_cast<std::uint64_t>(file.tellg());

        // Check Range header if present.
        bool has_range = false;
        std::uint64_t start = 0;
        std::uint64_t end = total_size > 0 ? total_size - 1 : 0;
        std::size_t pos = line_end == std::string_view::npos ? req_view.size() : line_end + 2;
        while (pos < req_view.size()) {
            std::size_t next = req_view.find("\r\n", pos);
            if (next == std::string_view::npos) {
                next = req_view.size();
            }
            const std::string_view hline = req_view.substr(pos, next - pos);
            if (const std::size_t colon = hline.find(':'); colon != std::string_view::npos) {
                if (ToLower(Trim(hline.substr(0, colon))) == "range") {
                    const std::string val = ToLower(Trim(hline.substr(colon + 1)));
                    if (val.starts_with("bytes=")) {
                        const std::string spec = val.substr(6);
                        const std::size_t dash = spec.find('-');
                        if (dash != std::string::npos) {
                            const std::string s_str = spec.substr(0, dash);
                            const std::string e_str = spec.substr(dash + 1);
                            if (!s_str.empty()) {
                                start = std::strtoull(s_str.c_str(), nullptr, 10);
                                if (!e_str.empty()) {
                                    end = std::min<std::uint64_t>(total_size > 0 ? total_size - 1 : 0,
                                                                  std::strtoull(e_str.c_str(), nullptr, 10));
                                }
                                has_range = true;
                            }
                        }
                    }
                }
            }
            pos = next + 2;
        }

        if (has_range && (start >= total_size || start > end)) {
            const std::string hdr = std::format(
                "HTTP/1.1 416 Range Not Satisfiable\r\nContent-Range: bytes */{}\r\nContent-Length: 0\r\nConnection: close\r\n\r\n",
                total_size);
            SendAll(sock, hdr.data(), hdr.size());
            return;
        }

        const std::uint64_t send_len = total_size == 0 ? 0 : (end - start + 1);
        std::string hdr;
        if (has_range) {
            hdr = std::format(
                "HTTP/1.1 206 Partial Content\r\nContent-Type: application/octet-stream\r\nAccept-Ranges: bytes\r\n"
                "Content-Range: bytes {}-{}/{}\r\nContent-Length: {}\r\nConnection: close\r\n\r\n",
                start, end, total_size, send_len);
        } else {
            hdr = std::format(
                "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nAccept-Ranges: bytes\r\n"
                "Content-Length: {}\r\nConnection: close\r\n\r\n",
                send_len);
        }
        if (!SendAll(sock, hdr.data(), hdr.size()) || method == "HEAD") {
            return;
        }

        file.seekg(static_cast<std::streamoff>(start));
        std::vector<char> io_buf(256u * 1024u);
        std::uint64_t remaining = send_len;
        while (remaining > 0 && !stop_requested_.load()) {
            const std::size_t to_read = static_cast<std::size_t>(std::min<std::uint64_t>(remaining, io_buf.size()));
            file.read(io_buf.data(), static_cast<std::streamsize>(to_read));
            const std::size_t got = static_cast<std::size_t>(file.gcount());
            if (got == 0) {
                break;
            }
            if (!SendAll(sock, io_buf.data(), got)) {
                break;
            }
            remaining -= got;
        }
        return;
    }

    SendHttpError(sock, 404, "Not Found", "Unknown endpoint.");
}

} // namespace den::host
