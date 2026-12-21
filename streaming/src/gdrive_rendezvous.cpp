// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "den/streaming/gdrive_rendezvous.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <format>
#include <random>
#include <system_error>

#include "den/base/files.h"
#include "den/base/json.h"
#include "den/base/log.h"
#include "den/platform/artemis_crypto.h"
#include "den/streaming/moonlight_protocol.h"

namespace den::streaming {

namespace {

constexpr const char* kFolderMime = "application/vnd.google-apps.folder";
constexpr const char* kSecretRefreshKey = "plugin/emuden.sync.gdrive/google.refresh_token";
constexpr const char* kSecretAccessKey = "plugin/emuden.sync.gdrive/google.access_token";

std::string UrlEncode(std::string_view text) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(text.size() + 16);
    for (unsigned char c : text) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[(c >> 4) & 0x0Fu]);
            out.push_back(kHex[c & 0x0Fu]);
        }
    }
    return out;
}

std::string QuoteDriveLiteral(std::string_view text) {
    std::string out;
    out.reserve(text.size() + 4);
    out.push_back('\'');
    for (char c : text) {
        if (c == '\\' || c == '\'') {
            out.push_back('\\');
        }
        out.push_back(c);
    }
    out.push_back('\'');
    return out;
}

std::string FormEncode(const std::vector<std::pair<std::string, std::string>>& fields) {
    std::string out;
    for (std::size_t i = 0; i < fields.size(); ++i) {
        if (i > 0) {
            out.push_back('&');
        }
        out += UrlEncode(fields[i].first);
        out.push_back('=');
        out += UrlEncode(fields[i].second);
    }
    return out;
}

std::int64_t DaysFromCivil(std::int64_t y, unsigned m, unsigned d) {
    y -= m <= 2 ? 1 : 0;
    const std::int64_t era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + static_cast<std::int64_t>(doe) - 719468;
}

std::uint16_t ReadU16Field(const JsonValue& obj, std::string_view key, std::uint16_t fallback = 0) {
    const JsonValue* v = obj.Find(key);
    if (!v || v->kind != JsonValue::Kind::Number) {
        return fallback;
    }
    const int n = static_cast<int>(v->number);
    return (n > 0 && n <= 65535) ? static_cast<std::uint16_t>(n) : fallback;
}

std::int64_t ReadI64Field(const JsonValue& obj, std::string_view key, std::int64_t fallback = 0) {
    const JsonValue* v = obj.Find(key);
    if (!v || v->kind != JsonValue::Kind::Number) {
        return fallback;
    }
    return static_cast<std::int64_t>(v->number);
}

bool ReadBoolField(const JsonValue& obj, std::string_view key, bool fallback = false) {
    const JsonValue* v = obj.Find(key);
    return (v && v->kind == JsonValue::Kind::Bool) ? v->boolean : fallback;
}

std::optional<std::string> ParseSecretString(const std::optional<std::string>& raw) {
    if (!raw || raw->empty()) {
        return std::nullopt;
    }
    if (const auto parsed = ParseJson(*raw)) {
        if (parsed->kind == JsonValue::Kind::String && !parsed->string.empty()) {
            return parsed->string;
        }
        return std::nullopt;
    }
    // Fallback if a raw unquoted secret was supplied in a test store.
    return *raw;
}

std::vector<int> ParseVersionParts(std::string_view text) {
    std::vector<int> parts;
    int cur = 0;
    bool in_num = false;
    for (char c : text) {
        if (c >= '0' && c <= '9') {
            cur = cur * 10 + (c - '0');
            in_num = true;
        } else if (in_num) {
            parts.push_back(cur);
            cur = 0;
            in_num = false;
        }
    }
    if (in_num) {
        parts.push_back(cur);
    }
    return parts;
}

} // namespace

std::string SanitizeRendezvousId(std::string_view raw) {
    std::string out;
    out.reserve(std::min<std::size_t>(raw.size(), 48));
    for (char c : raw) {
        const unsigned char uc = static_cast<unsigned char>(c);
        if ((uc >= 'a' && uc <= 'z') || (uc >= 'A' && uc <= 'Z') || (uc >= '0' && uc <= '9') ||
            c == '-' || c == '_') {
            out.push_back(static_cast<char>(std::tolower(uc)));
        } else if (c == ':' || c == '.') {
            out.push_back('_');
        }
        if (out.size() >= 48) {
            break;
        }
    }
    return out.empty() ? std::string("unknown") : out;
}

std::string GenerateWanPunchToken() {
    if (auto rb = pal::artemis::RandomBytes(16); rb && rb->size() == 16) {
        return BytesToHex(*rb);
    }
    std::array<std::uint8_t, 16> fallback{};
    std::random_device rd;
    for (std::uint8_t& b : fallback) {
        b = static_cast<std::uint8_t>(rd() & 0xFFu);
    }
    return BytesToHex(fallback);
}

bool ConstantTimeTokenEquals(std::string_view a, std::string_view b) {
    if (a.empty() || a.size() != b.size()) {
        return false;
    }
    unsigned char diff = 0;
    for (std::size_t i = 0; i < a.size(); ++i) {
        diff |= static_cast<unsigned char>(a[i] ^ b[i]);
    }
    return diff == 0;
}

std::optional<std::int64_t> ParseRfc3339UnixSeconds(std::string_view text) {
    if (text.size() < 19) {
        return std::nullopt;
    }
    int y = 0, mo = 0, d = 0, h = 0, mi = 0, s = 0;
    const std::string copy(text);
    if (std::sscanf(copy.c_str(), "%4d-%2d-%2dT%2d:%2d:%2d", &y, &mo, &d, &h, &mi, &s) != 6) {
        return std::nullopt;
    }
    if (mo < 1 || mo > 12 || d < 1 || d > 31 || h < 0 || h > 23 || mi < 0 || mi > 59 || s < 0 || s > 60) {
        return std::nullopt;
    }
    std::int64_t t = DaysFromCivil(y, static_cast<unsigned>(mo), static_cast<unsigned>(d)) * 86400 +
                     static_cast<std::int64_t>(h) * 3600 + static_cast<std::int64_t>(mi) * 60 + s;
    const std::size_t tz_pos = text.find_first_of("+-Z", 19);
    if (tz_pos != std::string_view::npos && text[tz_pos] != 'Z') {
        const int sign = text[tz_pos] == '+' ? 1 : -1;
        int oh = 0, om = 0;
        const std::string tz(text.substr(tz_pos + 1));
        if (std::sscanf(tz.c_str(), "%2d:%2d", &oh, &om) == 2 || std::sscanf(tz.c_str(), "%2d%2d", &oh, &om) == 2) {
            t -= sign * (static_cast<std::int64_t>(oh) * 3600 + static_cast<std::int64_t>(om) * 60);
        }
    }
    return t;
}

std::string SerializeWanHostRecord(const WanHostRecord& record) {
    JsonValue obj = JsonObject({
        {"proto", JsonNumber(1)},
        {"unique_id", JsonString(record.unique_id)},
        {"host_name", JsonString(record.host_name)},
        {"wan_ip", JsonString(record.wan_ip)},
        {"wan_port", JsonNumber(record.wan_port)},
        {"wan_port_upnp", JsonNumber(record.wan_port_upnp)},
        {"lan_ip", JsonString(record.lan_ip)},
        {"http_port", JsonNumber(record.http_port)},
        {"https_port", JsonNumber(record.https_port)},
        {"rtsp_port", JsonNumber(record.rtsp_port)},
        {"virtual_display", JsonBool(record.virtual_display)},
        {"wan_token", JsonString(record.wan_token)},
        {"nat_type", JsonString(record.nat_type)},
        {"updated_unix", JsonNumber(static_cast<double>(record.updated_unix))},
    });
    return WriteJson(obj);
}

std::optional<WanHostRecord> ParseWanHostRecord(std::string_view json_text) {
    const auto parsed = ParseJson(json_text);
    if (!parsed || parsed->kind != JsonValue::Kind::Object) {
        return std::nullopt;
    }
    WanHostRecord r;
    r.unique_id = Trim(parsed->String("unique_id"));
    r.host_name = Trim(parsed->String("host_name"));
    r.wan_ip = Trim(parsed->String("wan_ip"));
    r.wan_port = ReadU16Field(*parsed, "wan_port", 0);
    r.wan_port_upnp = ReadU16Field(*parsed, "wan_port_upnp", 0);
    r.lan_ip = Trim(parsed->String("lan_ip"));
    r.http_port = ReadU16Field(*parsed, "http_port", 47989);
    r.https_port = ReadU16Field(*parsed, "https_port", 47984);
    r.rtsp_port = ReadU16Field(*parsed, "rtsp_port", 48010);
    r.virtual_display = ReadBoolField(*parsed, "virtual_display", false);
    r.wan_token = Trim(parsed->String("wan_token"));
    r.nat_type = Trim(parsed->String("nat_type"));
    if (r.nat_type.empty()) {
        r.nat_type = "unknown";
    }
    r.updated_unix = ReadI64Field(*parsed, "updated_unix", 0);
    if (r.unique_id.empty() || r.wan_ip.empty() || (r.wan_port == 0 && r.wan_port_upnp == 0) ||
        r.wan_token.size() < 16) {
        return std::nullopt;
    }
    if (r.host_name.empty()) {
        r.host_name = r.unique_id;
    }
    return r;
}

std::string SerializeWanClientKnock(const WanClientKnock& knock) {
    JsonValue obj = JsonObject({
        {"proto", JsonNumber(1)},
        {"target_host_uid", JsonString(knock.target_host_uid)},
        {"client_id", JsonString(knock.client_id)},
        {"client_name", JsonString(knock.client_name)},
        {"wan_ip", JsonString(knock.wan_ip)},
        {"wan_port", JsonNumber(knock.wan_port)},
        {"wan_token", JsonString(knock.wan_token)},
        {"updated_unix", JsonNumber(static_cast<double>(knock.updated_unix))},
    });
    return WriteJson(obj);
}

std::optional<WanClientKnock> ParseWanClientKnock(std::string_view json_text) {
    const auto parsed = ParseJson(json_text);
    if (!parsed || parsed->kind != JsonValue::Kind::Object) {
        return std::nullopt;
    }
    WanClientKnock k;
    k.target_host_uid = Trim(parsed->String("target_host_uid"));
    k.client_id = Trim(parsed->String("client_id"));
    k.client_name = Trim(parsed->String("client_name"));
    k.wan_ip = Trim(parsed->String("wan_ip"));
    k.wan_port = ReadU16Field(*parsed, "wan_port", 0);
    k.wan_token = Trim(parsed->String("wan_token"));
    k.updated_unix = ReadI64Field(*parsed, "updated_unix", 0);
    if (k.target_host_uid.empty() || k.client_id.empty() || k.wan_ip.empty() || k.wan_port == 0 ||
        k.wan_token.size() < 16) {
        return std::nullopt;
    }
    return k;
}

bool IsWanHostFresh(const WanHostRecord& record, std::int64_t now_unix, std::int64_t max_age_s) {
    const std::int64_t ts = record.server_modified_unix > 0 ? record.server_modified_unix : record.updated_unix;
    if (ts <= 0) {
        return false;
    }
    const std::int64_t age = now_unix - ts;
    return age <= max_age_s && age >= -300;
}

bool IsWanKnockFresh(const WanClientKnock& knock, std::int64_t now_unix, std::int64_t max_age_s) {
    const std::int64_t ts = knock.server_modified_unix > 0 ? knock.server_modified_unix : knock.updated_unix;
    if (ts <= 0) {
        return false;
    }
    const std::int64_t age = now_unix - ts;
    return age <= max_age_s && age >= -300;
}

GoogleDriveRendezvousClient::GoogleDriveRendezvousClient(GoogleDriveRendezvousConfig config)
    : config_(std::move(config)) {}

std::int64_t GoogleDriveRendezvousClient::NowUnix() const {
    if (config_.now_unix) {
        return config_.now_unix();
    }
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

pal::Secrets& GoogleDriveRendezvousClient::SecretsStore() const {
    return config_.secrets ? *config_.secrets : pal::GetSecrets();
}

pal::HttpResponse GoogleDriveRendezvousClient::DoHttp(const pal::HttpRequest& req) const {
    if (config_.http) {
        return config_.http(req);
    }
    return pal::HttpGet(req);
}

std::optional<GoogleDriveRendezvousClient::OAuthClient> GoogleDriveRendezvousClient::LoadOAuthClient() const {
    if (config_.data_dir.empty()) {
        return std::nullopt;
    }
    std::vector<std::filesystem::path> candidates;
    candidates.push_back(config_.data_dir / "plugin-data" / "emuden.sync.gdrive" / "oauth_client.json");

    const std::filesystem::path pkg_root = config_.data_dir / "plugins" / "emuden.sync.gdrive";
    std::error_code ec;
    if (std::filesystem::is_directory(pkg_root, ec)) {
        std::vector<std::filesystem::path> version_dirs;
        for (const auto& entry : std::filesystem::directory_iterator(pkg_root, ec)) {
            if (entry.is_directory(ec)) {
                version_dirs.push_back(entry.path());
            }
        }
        std::sort(version_dirs.begin(), version_dirs.end(), [](const auto& a, const auto& b) {
            const auto va = ParseVersionParts(PathToUtf8(a.filename()));
            const auto vb = ParseVersionParts(PathToUtf8(b.filename()));
            if (va != vb) {
                return va > vb;
            }
            return PathToUtf8(a.filename()) > PathToUtf8(b.filename());
        });
        for (const auto& dir : version_dirs) {
            candidates.push_back(dir / "oauth_client.json");
        }
        candidates.push_back(pkg_root / "oauth_client.json");
    }

    for (const auto& path : candidates) {
        const auto text = ReadTextFile(path);
        if (!text) {
            continue;
        }
        const auto parsed = ParseJson(*text);
        if (!parsed || parsed->kind != JsonValue::Kind::Object) {
            continue;
        }
        const std::string cid = Trim(parsed->String("client_id"));
        if (!cid.empty() && cid.ends_with(".apps.googleusercontent.com")) {
            OAuthClient out;
            out.id = cid;
            out.secret = parsed->String("client_secret");
            return out;
        }
    }
    return std::nullopt;
}

std::optional<std::string> GoogleDriveRendezvousClient::ReadRefreshToken() const {
    return ParseSecretString(SecretsStore().Get(kSecretRefreshKey));
}

bool GoogleDriveRendezvousClient::IsAvailable() const {
    return LoadOAuthClient().has_value() && ReadRefreshToken().has_value();
}

Result<std::string> GoogleDriveRendezvousClient::EnsureAccessToken(bool force_refresh) {
    const std::int64_t now = NowUnix();
    {
        std::lock_guard lock(mu_);
        if (!force_refresh && !cached_access_token_.empty() && now < cached_access_expires_) {
            return cached_access_token_;
        }
    }

    if (!force_refresh) {
        if (const auto raw = SecretsStore().Get(kSecretAccessKey)) {
            if (const auto parsed = ParseJson(*raw); parsed && parsed->kind == JsonValue::Kind::Object) {
                const std::string tok = parsed->String("token");
                const std::int64_t exp = ReadI64Field(*parsed, "expires", 0);
                if (!tok.empty() && now < exp) {
                    std::lock_guard lock(mu_);
                    cached_access_token_ = tok;
                    cached_access_expires_ = exp;
                    return tok;
                }
            }
        }
    }

    const auto client = LoadOAuthClient();
    const auto refresh = ReadRefreshToken();
    if (!client) {
        return Status::Fail("Google Drive sync plugin is not installed.");
    }
    if (!refresh) {
        return Status::Fail("Not signed in to Google Drive.");
    }

    pal::HttpRequest req;
    req.url = config_.token_url;
    req.method = "POST";
    req.headers = {{"Content-Type", "application/x-www-form-urlencoded"}};
    req.body = FormEncode({
        {"client_id", client->id},
        {"client_secret", client->secret},
        {"grant_type", "refresh_token"},
        {"refresh_token", *refresh},
    });
    req.timeout_seconds = 10;

    const pal::HttpResponse resp = DoHttp(req);
    if (!resp.ok()) {
        if (resp.status == 400) {
            if (const auto parsed = ParseJson(resp.body); parsed && parsed->String("error") == "invalid_grant") {
                std::lock_guard lock(mu_);
                cached_access_token_.clear();
                cached_access_expires_ = 0;
                return Status::Fail("Google Drive sign-in expired.");
            }
        }
        return Status::Fail(std::format("Google token refresh failed (HTTP {}).", resp.status));
    }

    const auto parsed = ParseJson(resp.body);
    if (!parsed || parsed->kind != JsonValue::Kind::Object) {
        return Status::Fail("Google token endpoint returned invalid JSON.");
    }
    const std::string token = parsed->String("access_token");
    if (token.empty()) {
        return Status::Fail("Google token endpoint returned no access token.");
    }
    const std::int64_t expires_in = std::max<std::int64_t>(120, ReadI64Field(*parsed, "expires_in", 3600));
    const std::int64_t expires_at = now + expires_in - 60;

    {
        std::lock_guard lock(mu_);
        cached_access_token_ = token;
        cached_access_expires_ = expires_at;
    }
    const std::string kept = WriteJson(JsonObject({
        {"token", JsonString(token)},
        {"expires", JsonNumber(static_cast<double>(expires_at))},
    }));
    (void)SecretsStore().Set(kSecretAccessKey, kept);
    return token;
}

Result<pal::HttpResponse> GoogleDriveRendezvousClient::DriveRequest(pal::HttpRequest req) {
    for (int attempt = 0; attempt < 2; ++attempt) {
        auto tok = EnsureAccessToken(attempt == 1);
        if (!tok) {
            return Status::Fail(tok.error());
        }
        pal::HttpRequest sent = req;
        std::erase_if(sent.headers, [](const auto& h) { return ToLower(h.first) == "authorization"; });
        sent.headers.emplace_back("Authorization", "Bearer " + *tok);
        if (sent.timeout_seconds <= 0) {
            sent.timeout_seconds = 10;
        }
        const pal::HttpResponse resp = DoHttp(sent);
        if (resp.status == 401 && attempt == 0) {
            std::lock_guard lock(mu_);
            cached_access_token_.clear();
            cached_access_expires_ = 0;
            continue;
        }
        if (resp.status == 0) {
            return Status::Fail(resp.error.empty() ? "No connection to Google Drive." : resp.error);
        }
        return resp;
    }
    return Status::Fail("Google Drive authentication failed.");
}

Result<std::optional<std::string>> GoogleDriveRendezvousClient::FindChildByName(const std::string& parent_id,
                                                                                const std::string& name,
                                                                                bool is_folder) {
    const std::string q = std::format("name = {} and {} in parents and trashed = false and mimeType {} '{}'",
                                      QuoteDriveLiteral(name), QuoteDriveLiteral(parent_id),
                                      is_folder ? "=" : "!=", kFolderMime);
    pal::HttpRequest req;
    req.url = std::format("{}/files?q={}&spaces=drive&pageSize=10&fields={}", config_.api_base, UrlEncode(q),
                          UrlEncode("files(id,name,modifiedTime)"));
    auto resp = DriveRequest(std::move(req));
    if (!resp) {
        return Status::Fail(resp.error());
    }
    if (!resp->ok()) {
        return Status::Fail(std::format("Google Drive search failed (HTTP {}).", resp->status));
    }
    const auto parsed = ParseJson(resp->body);
    if (!parsed || parsed->kind != JsonValue::Kind::Object) {
        return std::optional<std::string>{};
    }
    const JsonValue* files = parsed->Find("files");
    if (!files || files->kind != JsonValue::Kind::Array || files->items.empty()) {
        return std::optional<std::string>{};
    }
    std::string best_id;
    std::string best_mtime;
    for (const JsonValue& f : files->items) {
        const std::string id = f.String("id");
        const std::string mtime = f.String("modifiedTime");
        if (!id.empty() && (best_id.empty() || mtime > best_mtime)) {
            best_id = id;
            best_mtime = mtime;
        }
    }
    if (best_id.empty()) {
        return std::optional<std::string>{};
    }
    return std::optional<std::string>(best_id);
}

Result<std::string> GoogleDriveRendezvousClient::CreateFolder(const std::string& name, const std::string& parent_id) {
    JsonValue meta = JsonObject({
        {"name", JsonString(name)},
        {"mimeType", JsonString(kFolderMime)},
    });
    if (!parent_id.empty()) {
        JsonValue parents = JsonArray();
        parents.items.push_back(JsonString(parent_id));
        meta.members.emplace_back("parents", std::move(parents));
    }
    pal::HttpRequest req;
    req.url = config_.api_base + "/files?fields=id";
    req.method = "POST";
    req.headers = {{"Content-Type", "application/json; charset=UTF-8"}};
    req.body = WriteJson(meta);
    auto resp = DriveRequest(std::move(req));
    if (!resp) {
        return Status::Fail(resp.error());
    }
    if (!resp->ok()) {
        return Status::Fail(std::format("Google Drive folder creation failed (HTTP {}).", resp->status));
    }
    const auto parsed = ParseJson(resp->body);
    const std::string id = parsed ? parsed->String("id") : std::string();
    if (id.empty()) {
        return Status::Fail("Google Drive returned no folder ID.");
    }
    return id;
}

Result<std::string> GoogleDriveRendezvousClient::EnsureRootFolder() {
    {
        std::lock_guard lock(mu_);
        if (!cached_root_id_.empty()) {
            return cached_root_id_;
        }
    }

    // Reuse the root_id persisted by emuden.sync.gdrive when available and not trashed.
    if (!config_.data_dir.empty()) {
        const std::filesystem::path storage_path =
            config_.data_dir / "plugin-data" / "emuden.sync.gdrive" / "storage.json";
        if (const auto text = ReadTextFile(storage_path)) {
            if (const auto parsed = ParseJson(*text); parsed && parsed->kind == JsonValue::Kind::Object) {
                const std::string known = Trim(parsed->String("root_id"));
                if (!known.empty()) {
                    pal::HttpRequest check;
                    check.url = std::format("{}/files/{}?fields=id,trashed", config_.api_base, UrlEncode(known));
                    auto resp = DriveRequest(std::move(check));
                    if (resp && resp->ok()) {
                        const auto body = ParseJson(resp->body);
                        if (body && !ReadBoolField(*body, "trashed", false)) {
                            std::lock_guard lock(mu_);
                            cached_root_id_ = known;
                            return known;
                        }
                    } else if (!resp) {
                        return Status::Fail(resp.error());
                    }
                }
            }
        }
    }

    auto found = FindChildByName("root", "EmuDEN", true);
    if (!found) {
        return Status::Fail(found.error());
    }
    if (*found) {
        std::lock_guard lock(mu_);
        cached_root_id_ = **found;
        return **found;
    }
    auto created = CreateFolder("EmuDEN", {});
    if (!created) {
        return Status::Fail(created.error());
    }
    std::lock_guard lock(mu_);
    cached_root_id_ = *created;
    return *created;
}

Result<std::string> GoogleDriveRendezvousClient::EnsureRendezvousFolder() {
    {
        std::lock_guard lock(mu_);
        if (!cached_rendezvous_id_.empty()) {
            return cached_rendezvous_id_;
        }
    }
    auto root = EnsureRootFolder();
    if (!root) {
        return Status::Fail(root.error());
    }
    auto found = FindChildByName(*root, "rendezvous", true);
    if (!found) {
        return Status::Fail(found.error());
    }
    if (*found) {
        std::lock_guard lock(mu_);
        cached_rendezvous_id_ = **found;
        return **found;
    }
    auto created = CreateFolder("rendezvous", *root);
    if (!created) {
        return Status::Fail(created.error());
    }
    std::lock_guard lock(mu_);
    cached_rendezvous_id_ = *created;
    return *created;
}

Result<std::string> GoogleDriveRendezvousClient::UploadJsonFile(const std::string& filename,
                                                                const std::string& json_body) {
    auto folder = EnsureRendezvousFolder();
    if (!folder) {
        return Status::Fail(folder.error());
    }

    std::string file_id;
    {
        std::lock_guard lock(mu_);
        if (const auto it = cached_file_ids_.find(filename); it != cached_file_ids_.end()) {
            file_id = it->second;
        }
    }
    if (file_id.empty()) {
        auto found = FindChildByName(*folder, filename, false);
        if (!found) {
            return Status::Fail(found.error());
        }
        if (*found) {
            file_id = **found;
            std::lock_guard lock(mu_);
            cached_file_ids_[filename] = file_id;
        }
    }

    if (!file_id.empty()) {
        pal::HttpRequest patch;
        patch.url = std::format("{}/files/{}?uploadType=media&fields=id", config_.upload_base, UrlEncode(file_id));
        patch.method = "PATCH";
        patch.headers = {{"Content-Type", "application/json; charset=UTF-8"}};
        patch.body = json_body;
        auto resp = DriveRequest(std::move(patch));
        if (!resp) {
            return Status::Fail(resp.error());
        }
        if (resp->ok()) {
            return file_id;
        }
        if (resp->status != 404) {
            return Status::Fail(std::format("Google Drive update failed (HTTP {}).", resp->status));
        }
        std::lock_guard lock(mu_);
        cached_file_ids_.erase(filename);
    }

    // Create new file via multipart/related upload.
    static constexpr const char* kBoundary = "emuden_rendezvous_boundary_7f9a";
    JsonValue parents = JsonArray();
    parents.items.push_back(JsonString(*folder));
    const std::string meta_json = WriteJson(JsonObject({
        {"name", JsonString(filename)},
        {"mimeType", JsonString("application/json")},
        {"parents", std::move(parents)},
    }));

    std::string multipart;
    multipart.reserve(meta_json.size() + json_body.size() + 256);
    multipart += "--";
    multipart += kBoundary;
    multipart += "\r\nContent-Type: application/json; charset=UTF-8\r\n\r\n";
    multipart += meta_json;
    multipart += "\r\n--";
    multipart += kBoundary;
    multipart += "\r\nContent-Type: application/json; charset=UTF-8\r\n\r\n";
    multipart += json_body;
    multipart += "\r\n--";
    multipart += kBoundary;
    multipart += "--\r\n";

    pal::HttpRequest post;
    post.url = config_.upload_base + "/files?uploadType=multipart&fields=id";
    post.method = "POST";
    post.headers = {{"Content-Type", std::string("multipart/related; boundary=") + kBoundary}};
    post.body = std::move(multipart);
    auto resp = DriveRequest(std::move(post));
    if (!resp) {
        return Status::Fail(resp.error());
    }
    if (!resp->ok()) {
        return Status::Fail(std::format("Google Drive upload failed (HTTP {}).", resp->status));
    }
    const auto parsed = ParseJson(resp->body);
    const std::string created_id = parsed ? parsed->String("id") : std::string();
    if (created_id.empty()) {
        return Status::Fail("Google Drive upload returned no file ID.");
    }
    {
        std::lock_guard lock(mu_);
        cached_file_ids_[filename] = created_id;
    }
    return created_id;
}

Result<std::string> GoogleDriveRendezvousClient::PublishHost(const WanHostRecord& record) {
    WanHostRecord copy = record;
    if (copy.updated_unix <= 0) {
        copy.updated_unix = NowUnix();
    }
    const std::string filename = "host_" + SanitizeRendezvousId(copy.unique_id) + ".json";
    return UploadJsonFile(filename, SerializeWanHostRecord(copy));
}

Result<std::vector<WanHostRecord>> GoogleDriveRendezvousClient::ListOnlineHosts(std::int64_t max_age_s) {
    auto folder = EnsureRendezvousFolder();
    if (!folder) {
        return Status::Fail(folder.error());
    }
    const std::string q = std::format("{} in parents and name contains 'host_' and trashed = false and mimeType != '{}'",
                                      QuoteDriveLiteral(*folder), kFolderMime);
    pal::HttpRequest list_req;
    list_req.url = std::format("{}/files?q={}&spaces=drive&pageSize=50&fields={}", config_.api_base, UrlEncode(q),
                               UrlEncode("files(id,name,modifiedTime)"));
    auto list_resp = DriveRequest(std::move(list_req));
    if (!list_resp) {
        return Status::Fail(list_resp.error());
    }
    if (!list_resp->ok()) {
        if (list_resp->status == 404) {
            ResetCache();
        }
        return Status::Fail(std::format("Google Drive host listing failed (HTTP {}).", list_resp->status));
    }

    const auto parsed = ParseJson(list_resp->body);
    if (!parsed || parsed->kind != JsonValue::Kind::Object) {
        return std::vector<WanHostRecord>{};
    }
    const JsonValue* files = parsed->Find("files");
    if (!files || files->kind != JsonValue::Kind::Array) {
        return std::vector<WanHostRecord>{};
    }

    const std::int64_t now = NowUnix();
    std::map<std::string, WanHostRecord> by_uid;
    for (const JsonValue& f : files->items) {
        const std::string id = f.String("id");
        const std::string name = f.String("name");
        if (id.empty() || !name.starts_with("host_") || !name.ends_with(".json")) {
            continue;
        }
        const auto mtime = ParseRfc3339UnixSeconds(f.String("modifiedTime"));
        if (mtime && (now - *mtime) > (max_age_s + 120)) {
            continue;
        }
        pal::HttpRequest dl;
        dl.url = std::format("{}/files/{}?alt=media", config_.api_base, UrlEncode(id));
        auto dl_resp = DriveRequest(std::move(dl));
        if (!dl_resp || !dl_resp->ok()) {
            continue;
        }
        auto rec = ParseWanHostRecord(dl_resp->body);
        if (!rec) {
            continue;
        }
        rec->file_id = id;
        if (mtime) {
            rec->server_modified_unix = *mtime;
        }
        if (!IsWanHostFresh(*rec, now, max_age_s)) {
            continue;
        }
        const auto it = by_uid.find(rec->unique_id);
        if (it == by_uid.end() || rec->updated_unix >= it->second.updated_unix) {
            by_uid[rec->unique_id] = std::move(*rec);
        }
    }

    std::vector<WanHostRecord> out;
    out.reserve(by_uid.size());
    for (auto& [uid, rec] : by_uid) {
        out.push_back(std::move(rec));
    }
    return out;
}

Result<std::string> GoogleDriveRendezvousClient::WriteKnock(const WanClientKnock& knock) {
    WanClientKnock copy = knock;
    if (copy.updated_unix <= 0) {
        copy.updated_unix = NowUnix();
    }
    const std::string filename = std::format("knock_{}_{}.json", SanitizeRendezvousId(copy.target_host_uid),
                                             SanitizeRendezvousId(copy.client_id));
    return UploadJsonFile(filename, SerializeWanClientKnock(copy));
}

Result<std::vector<WanClientKnock>> GoogleDriveRendezvousClient::PollKnocksForHost(std::string_view host_unique_id,
                                                                                   std::int64_t max_age_s) {
    auto folder = EnsureRendezvousFolder();
    if (!folder) {
        return Status::Fail(folder.error());
    }
    const std::string prefix = "knock_" + SanitizeRendezvousId(host_unique_id) + "_";
    const std::string q = std::format("{} in parents and name contains {} and trashed = false and mimeType != '{}'",
                                      QuoteDriveLiteral(*folder), QuoteDriveLiteral(prefix), kFolderMime);
    pal::HttpRequest list_req;
    list_req.url = std::format("{}/files?q={}&spaces=drive&pageSize=50&fields={}", config_.api_base, UrlEncode(q),
                               UrlEncode("files(id,name,modifiedTime)"));
    auto list_resp = DriveRequest(std::move(list_req));
    if (!list_resp) {
        return Status::Fail(list_resp.error());
    }
    if (!list_resp->ok()) {
        if (list_resp->status == 404) {
            ResetCache();
        }
        return Status::Fail(std::format("Google Drive knock listing failed (HTTP {}).", list_resp->status));
    }

    const auto parsed = ParseJson(list_resp->body);
    if (!parsed || parsed->kind != JsonValue::Kind::Object) {
        return std::vector<WanClientKnock>{};
    }
    const JsonValue* files = parsed->Find("files");
    if (!files || files->kind != JsonValue::Kind::Array) {
        return std::vector<WanClientKnock>{};
    }

    const std::int64_t now = NowUnix();
    std::vector<WanClientKnock> out;
    for (const JsonValue& f : files->items) {
        const std::string id = f.String("id");
        const std::string name = f.String("name");
        if (id.empty() || !name.starts_with(prefix) || !name.ends_with(".json")) {
            continue;
        }
        const auto mtime = ParseRfc3339UnixSeconds(f.String("modifiedTime"));
        if (mtime) {
            if ((now - *mtime) > (max_age_s + 60)) {
                continue;
            }
            std::lock_guard lock(mu_);
            if (const auto it = seen_knock_mtimes_.find(id); it != seen_knock_mtimes_.end() && *mtime <= it->second) {
                continue; // Already processed this exact Drive revision -> zero extra download.
            }
        }

        pal::HttpRequest dl;
        dl.url = std::format("{}/files/{}?alt=media", config_.api_base, UrlEncode(id));
        auto dl_resp = DriveRequest(std::move(dl));
        if (!dl_resp || !dl_resp->ok()) {
            continue;
        }
        auto knock = ParseWanClientKnock(dl_resp->body);
        if (!knock) {
            continue;
        }
        knock->file_id = id;
        if (mtime) {
            knock->server_modified_unix = *mtime;
            std::lock_guard lock(mu_);
            seen_knock_mtimes_[id] = *mtime;
        }
        if (SanitizeRendezvousId(knock->target_host_uid) != SanitizeRendezvousId(host_unique_id)) {
            continue;
        }
        if (!IsWanKnockFresh(*knock, now, max_age_s)) {
            continue;
        }
        out.push_back(std::move(*knock));
    }
    return out;
}

void GoogleDriveRendezvousClient::ResetCache() {
    std::lock_guard lock(mu_);
    cached_root_id_.clear();
    cached_rendezvous_id_.clear();
    cached_file_ids_.clear();
    seen_knock_mtimes_.clear();
}

} // namespace den::streaming
