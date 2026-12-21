// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Google Drive rendezvous signaling for Internet PC Streaming:
// Reuses the existing `emuden.sync.gdrive` OAuth credentials (`drive.file` scope) to exchange
// ephemeral NAT endpoints and random per-session punch tokens under `EmuDEN/rendezvous/`.
// Contains zero game lists, ROMs, saves, or private keys; ignored automatically by save sync.

#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "den/base/result.h"
#include "den/platform/pal.h"

namespace den::streaming {

struct WanHostRecord {
    std::string unique_id;
    std::string host_name;
    std::string wan_ip;
    std::uint16_t wan_port = 0;
    std::uint16_t wan_port_upnp = 0;
    std::string lan_ip;
    std::uint16_t http_port = 47989;
    std::uint16_t https_port = 47984;
    std::uint16_t rtsp_port = 48010;
    bool virtual_display = false;
    std::string wan_token; // 32-char random hex secret authorizing WAN UDP hole-punch
    std::string nat_type = "unknown"; // "cone", "symmetric", "upnp", "unknown"
    std::int64_t updated_unix = 0;
    std::int64_t server_modified_unix = 0;
    std::string file_id;
};

struct WanClientKnock {
    std::string target_host_uid;
    std::string client_id;
    std::string client_name;
    std::string wan_ip;
    std::uint16_t wan_port = 0;
    std::string wan_token;
    std::int64_t updated_unix = 0;
    std::int64_t server_modified_unix = 0;
    std::string file_id;
};

struct GoogleDriveRendezvousConfig {
    std::filesystem::path data_dir;
    pal::Secrets* secrets = nullptr; // defaults to pal::GetSecrets()
    std::function<pal::HttpResponse(const pal::HttpRequest&)> http; // defaults to pal::HttpGet
    std::function<std::int64_t()> now_unix; // defaults to system_clock UTC seconds
    std::string token_url = "https://oauth2.googleapis.com/token";
    std::string api_base = "https://www.googleapis.com/drive/v3";
    std::string upload_base = "https://www.googleapis.com/upload/drive/v3";
};

/// Sanitizes an arbitrary host or client ID for use in a Drive rendezvous filename.
std::string SanitizeRendezvousId(std::string_view raw);

/// Generates a random 128-bit hex token authorizing WAN UDP hole-punching.
std::string GenerateWanPunchToken();

/// Constant-time ASCII string comparison for validating `wan_token`.
bool ConstantTimeTokenEquals(std::string_view a, std::string_view b);

/// Parses an RFC 3339 UTC/offset timestamp (e.g. "2026-12-21T15:30:00.123Z") to Unix seconds.
std::optional<std::int64_t> ParseRfc3339UnixSeconds(std::string_view text);

/// Serializes / parses ephemeral WAN host presence records.
std::string SerializeWanHostRecord(const WanHostRecord& record);
std::optional<WanHostRecord> ParseWanHostRecord(std::string_view json_text);

/// Serializes / parses ephemeral WAN client knock records.
std::string SerializeWanClientKnock(const WanClientKnock& knock);
std::optional<WanClientKnock> ParseWanClientKnock(std::string_view json_text);

/// Returns true if a host record or knock is fresh relative to `now_unix`.
bool IsWanHostFresh(const WanHostRecord& record, std::int64_t now_unix, std::int64_t max_age_s = 240);
bool IsWanKnockFresh(const WanClientKnock& knock, std::int64_t now_unix, std::int64_t max_age_s = 45);

/// Client for reading and writing ephemeral signaling files in `EmuDEN/rendezvous/` on Google Drive.
class GoogleDriveRendezvousClient {
public:
    explicit GoogleDriveRendezvousClient(GoogleDriveRendezvousConfig config);

    /// True if `emuden.sync.gdrive` OAuth client config and refresh token are present locally.
    /// Does not perform network I/O.
    bool IsAvailable() const;

    /// Publishes or updates `EmuDEN/rendezvous/host_<uid>.json` in place.
    Result<std::string> PublishHost(const WanHostRecord& record);

    /// Lists all fresh online hosts in `EmuDEN/rendezvous/host_*.json`.
    Result<std::vector<WanHostRecord>> ListOnlineHosts(std::int64_t max_age_s = 240);

    /// Publishes or updates `EmuDEN/rendezvous/knock_<host_uid>_<client_id>.json` in place.
    Result<std::string> WriteKnock(const WanClientKnock& knock);

    /// Lists fresh client knocks targeting `host_unique_id`. Skips downloading unchanged files
    /// whose Drive `modifiedTime` has already been processed by this client instance.
    Result<std::vector<WanClientKnock>> PollKnocksForHost(std::string_view host_unique_id,
                                                          std::int64_t max_age_s = 45);

    /// Clears cached folder/file IDs (e.g. if Drive account or network changed).
    void ResetCache();

private:
    struct OAuthClient {
        std::string id;
        std::string secret;
    };

    std::int64_t NowUnix() const;
    pal::Secrets& SecretsStore() const;
    pal::HttpResponse DoHttp(const pal::HttpRequest& req) const;
    std::optional<OAuthClient> LoadOAuthClient() const;
    std::optional<std::string> ReadRefreshToken() const;
    Result<std::string> EnsureAccessToken(bool force_refresh = false);
    Result<pal::HttpResponse> DriveRequest(pal::HttpRequest req);
    Result<std::string> EnsureRootFolder();
    Result<std::string> EnsureRendezvousFolder();
    Result<std::optional<std::string>> FindChildByName(const std::string& parent_id,
                                                       const std::string& name,
                                                       bool is_folder);
    Result<std::string> CreateFolder(const std::string& name, const std::string& parent_id);
    Result<std::string> UploadJsonFile(const std::string& filename, const std::string& json_body);

    GoogleDriveRendezvousConfig config_;
    mutable std::mutex mu_;
    std::string cached_access_token_;
    std::int64_t cached_access_expires_ = 0;
    std::string cached_root_id_;
    std::string cached_rendezvous_id_;
    std::map<std::string, std::string> cached_file_ids_;
    std::map<std::string, std::int64_t> seen_knock_mtimes_;
};

} // namespace den::streaming
