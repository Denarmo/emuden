// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Paired PC tab content and dedicated Paired PC screen:
// Displays a paired PC's remote games/apps fetched from /applist as playable tiles alongside
// Refresh Apps, Network Auto-Tune, Stream Settings, and Unpair actions.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <system_error>
#include <vector>

#include "den/app/app.h"
#include "den/app/frame.h"
#include "den/app/game_widgets.h"
#include "den/app/games.h"
#include "den/app/launch.h"
#include "den/app/pages.h"
#include "den/app/registry.h"
#include "den/app/strings.h"
#include "den/base/files.h"
#include "den/base/log.h"
#include "den/platform/pal.h"
#include "den/platform/refresh.h"
#include "den/streaming/moonlight_protocol.h"
#include "den/streaming/network_quality.h"
#include "den/streaming/reverse_bridge.h"
#include "den/streaming/types.h"
#include "page_widths.h"

namespace den::app {

namespace artemis {

std::filesystem::path StreamingDir() {
    return Svc().data_dir / "streaming";
}

std::filesystem::path HostStorePath() {
    return StreamingDir() / "hosts.json";
}

std::filesystem::path HostShortcutsDir() {
    return StreamingDir() / "shortcuts";
}

std::filesystem::path HostCoverFile(const streaming::HostProfile& host, int app_id) {
    return StreamingDir() / "covers" / host.id / (std::to_string(app_id) + ".jpg");
}

bool HasValidImageMagicBytes(std::string_view data) {
    if (data.size() < 512) {
        return false;
    }
    const auto u = [&](std::size_t i) { return static_cast<unsigned char>(data[i]); };
    if (u(0) == 0xFF && u(1) == 0xD8 && u(2) == 0xFF) { // JPEG
        return true;
    }
    if (u(0) == 0x89 && u(1) == 'P' && u(2) == 'N' && u(3) == 'G') { // PNG
        return true;
    }
    if (u(0) == 'R' && u(1) == 'I' && u(2) == 'F' && u(3) == 'F' && u(8) == 'W' && u(9) == 'E' && u(10) == 'B' &&
        u(11) == 'P') { // WebP
        return true;
    }
    return false;
}

bool HasValidImageMagicFile(const std::filesystem::path& path) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec) || std::filesystem::file_size(path, ec) < 512) {
        return false;
    }
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return false;
    }
    std::array<char, 12> hdr{};
    in.read(hdr.data(), static_cast<std::streamsize>(hdr.size()));
    if (in.gcount() < 12) {
        return false;
    }
    const auto u = [&](std::size_t i) { return static_cast<unsigned char>(hdr[i]); };
    if (u(0) == 0xFF && u(1) == 0xD8 && u(2) == 0xFF) {
        return true;
    }
    if (u(0) == 0x89 && u(1) == 'P' && u(2) == 'N' && u(3) == 'G') {
        return true;
    }
    return u(0) == 'R' && u(1) == 'I' && u(2) == 'F' && u(3) == 'F' && u(8) == 'W' && u(9) == 'E' && u(10) == 'B' &&
           u(11) == 'P';
}

std::mutex& CoverCacheMutex() {
    static std::mutex mu;
    return mu;
}

std::set<std::string>& AttemptedCoverKeys() {
    static std::set<std::string> attempted;
    return attempted;
}

void ClearAttemptedCoversForHost(const std::string& host_id) {
    const std::string prefix = host_id + ":";
    std::lock_guard lock(CoverCacheMutex());
    std::erase_if(AttemptedCoverKeys(), [&](const std::string& k) { return k.starts_with(prefix); });
}

void StartCoverFetchJob(const streaming::HostProfile& host, std::vector<streaming::RemoteApp> missing_apps) {
    static std::set<std::string> inflight;
    if (missing_apps.empty() || !Svc().jobs) {
        return;
    }
    {
        std::lock_guard lock(CoverCacheMutex());
        std::erase_if(missing_apps, [&](const streaming::RemoteApp& a) {
            return AttemptedCoverKeys().contains(host.id + ":" + std::to_string(a.id));
        });
        if (missing_apps.empty() || !inflight.insert(host.id).second) {
            return;
        }
        for (const streaming::RemoteApp& a : missing_apps) {
            AttemptedCoverKeys().insert(host.id + ":" + std::to_string(a.id));
        }
    }
    const std::filesystem::path dir = StreamingDir();
    auto fetched_count = std::make_shared<int>(0);
    Svc().jobs->Run(
        "artemis.covers",
        [host, dir, apps = std::move(missing_apps), fetched_count](Job& job) {
            auto identity = streaming::LoadOrCreateClientIdentity(dir);
            for (const streaming::RemoteApp& app : apps) {
                if (job.CancelRequested()) {
                    break;
                }
                const std::filesystem::path dest = dir / "covers" / host.id / (std::to_string(app.id) + ".jpg");
                std::error_code ec;
                if (HasValidImageMagicFile(dest)) {
                    continue;
                }
                std::string payload;
                if (identity) {
                    if (auto bytes = streaming::FetchAppAsset(host, *identity, app.id)) {
                        const std::string_view raw(reinterpret_cast<const char*>(bytes->data()), bytes->size());
                        if (HasValidImageMagicBytes(raw)) {
                            payload.assign(raw);
                        }
                    }
                }
                if (payload.empty() && !app.steam_appid.empty()) {
                    const std::string urls[] = {
                        "https://shared.fastly.steamstatic.com/store_item_assets/steam/apps/" +
                            app.steam_appid + "/library_600x900_2x.jpg",
                        "https://shared.fastly.steamstatic.com/store_item_assets/steam/apps/" +
                            app.steam_appid + "/library_600x900.jpg",
                        "https://shared.fastly.steamstatic.com/store_item_assets/steam/apps/" +
                            app.steam_appid + "/header.jpg",
                    };
                    for (const std::string& url : urls) {
                        pal::HttpRequest req;
                        req.url = url;
                        req.timeout_seconds = 8;
                        const pal::HttpResponse res = pal::HttpGet(req);
                        if (res.status == 200 && HasValidImageMagicBytes(res.body)) {
                            payload = res.body;
                            break;
                        }
                    }
                }
                if (!payload.empty()) {
                    std::filesystem::create_directories(dest.parent_path(), ec);
                    if (WriteFileAtomic(dest, payload)) {
                        ++(*fetched_count);
                    }
                } else {
                    log::Warn("artemis", "Cover fetch failed for {} app_id={} steam_appid='{}'",
                              host.name, app.id, app.steam_appid);
                }
            }
            return Status{};
        },
        [host_id = host.id, host_name = host.name, fetched_count](Job&) {
            {
                std::lock_guard lock(CoverCacheMutex());
                inflight.erase(host_id);
            }
            if (*fetched_count > 0) {
                log::Info("artemis", "Fetched {} cover(s) for {} (host_id={})", *fetched_count, host_name, host_id);
                TouchGames();
            }
        });
}

streaming::ClientCapabilities LocalClientCaps() {
    streaming::ClientCapabilities caps;
    const pal::Caps& pal_caps = pal::GetCaps();
    caps.is_handheld = pal_caps.handheld;
    int hz = pal_caps.handheld ? 120 : 60;
    if (Svc().window) {
        int w = 0, h = 0;
        Svc().window->PixelSize(w, h);
        if (w >= 640 && h >= 360) {
            caps.display_width = w;
            caps.display_height = h;
        }
        const pal::RefreshRates rates = pal::MainRefreshRates(*Svc().window);
        if (rates.current >= 24.0f) {
            hz = static_cast<int>(std::lround(rates.current));
        } else if (!rates.available.empty()) {
            const float peak = *std::max_element(rates.available.begin(), rates.available.end());
            if (peak >= 24.0f) {
                hz = static_cast<int>(std::lround(peak));
            }
        }
    }
    caps.display_refresh_hz = std::clamp(hz, 30, 240);
    caps.supports_hdr = true;
    caps.supports_av1 = true;
    caps.supports_hevc = true;
    caps.supports_h264 = true;
    return caps;
}

streaming::StreamSettings ReadConsoleStreamSettings() {
    store::Settings* s = Svc().settings;
    streaming::StreamSettings cfg;
    if (!s) {
        return cfg;
    }
    const bool auto_q = s->GetString("console.pcstream.auto_quality", "true") != "false";
    if (!s->GetBool("console.pcstream.defaults_v2", false)) {
        if (auto_q) {
            // Migrate away from older ApplyRecommendedSettings writes that pinned fps/resolution/hdr.
            s->SetString("console.pcstream.fps", "auto");
            s->SetString("console.pcstream.resolution", "auto");
            s->SetString("console.pcstream.bitrate", "0");
            s->SetString("console.pcstream.hdr", "false");
        }
        s->SetBool("console.pcstream.defaults_v2", true);
    }
    cfg.auto_quality = auto_q;
    cfg.quality_preset = streaming::ParseQualityPreset(s->GetString("console.pcstream.quality_preset", "auto"));
    cfg.resolution = s->GetString("console.pcstream.resolution", "auto");
    cfg.fps = s->GetString("console.pcstream.fps", "auto");
    cfg.codec = streaming::ParseCodec(s->GetString("console.pcstream.codec", "auto"));
    cfg.hdr = s->GetString("console.pcstream.hdr", "false") == "true";
    cfg.bitrate_kbps =
        static_cast<int>(std::strtol(s->GetString("console.pcstream.bitrate", "0").c_str(), nullptr, 10));
    cfg.virtual_display = s->GetString("console.pcstream.virtual_display", "true") != "false";
    cfg.audio_mode = streaming::ParseAudioMode(s->GetString("console.pcstream.audio_mode", "stereo"));
    cfg.frame_pacing =
        streaming::ParseFramePacingMode(s->GetString("console.pcstream.frame_pacing", "warp_low_latency"));
    // Touchscreen defaults to Trackpad (Natural) rather than Direct Touch.
    cfg.trackpad_mode = streaming::ParseTrackpadMode(s->GetString("console.pcstream.trackpad_mode", "natural"));
    cfg.upscaler = streaming::ParseUpscalerMode(s->GetString("console.pcstream.upscaler", "auto"));
    {
        const std::string raw = s->GetString("console.pcstream.sharpness", "");
        if (!raw.empty()) {
            const int parsed = static_cast<int>(std::strtol(raw.c_str(), nullptr, 10));
            cfg.sharpness = std::clamp(parsed, -1, 100);
        }
    }
    return cfg;
}

streaming::StreamSettings ReadConsoleStreamSettingsForHost(const std::string& host_id) {
    streaming::StreamSettings cfg = ReadConsoleStreamSettings();
    store::Settings* s = Svc().settings;
    if (!s || host_id.empty()) {
        return cfg;
    }
    const std::string prefix = "streaming.host." + host_id + ".";
    if (s->Has(prefix + "preset")) {
        const std::string preset = s->GetString(prefix + "preset");
        if (preset == "ultra") {
            cfg.auto_quality = false;
            cfg.quality_preset = streaming::QualityPreset::UltraLan;
            cfg.frame_pacing = streaming::FramePacingMode::WarpLowLatency;
            cfg.bitrate_kbps = 0;
        } else if (preset == "low_latency") {
            cfg.auto_quality = false;
            cfg.quality_preset = streaming::QualityPreset::LowLatency;
            cfg.frame_pacing = streaming::FramePacingMode::WarpLowLatency;
            cfg.bitrate_kbps = 20000;
        } else if (preset == "balanced") {
            cfg.auto_quality = true;
            cfg.quality_preset = streaming::QualityPreset::Balanced;
            cfg.frame_pacing = streaming::FramePacingMode::Balanced;
            cfg.bitrate_kbps = 0;
        }
    }
    return cfg;
}

void ApplyRecommendedSettings(const streaming::ResolvedStreamProfile& profile) {
    store::Settings* s = Svc().settings;
    if (!s) {
        return;
    }
    // Keep auto resolution/fps/bitrate intact so future sessions follow the live display and link;
    // leave HDR untouched (default off).
    s->SetString("console.pcstream.auto_quality", "true");
    s->SetString("console.pcstream.resolution", "auto");
    s->SetString("console.pcstream.fps", "auto");
    s->SetString("console.pcstream.bitrate", "0");
    s->SetString("console.pcstream.codec", streaming::ToString(profile.codec));
    s->SetString("console.pcstream.frame_pacing", streaming::ToString(profile.frame_pacing));
    s->SetString("console.pcstream.virtual_display", profile.virtual_display ? "true" : "false");
    s->SetBool("console.pcstream.defaults_v2", true);
}

std::vector<streaming::HostProfile> LoadSavedHosts() {
    return streaming::LoadHostStore(HostStorePath());
}

std::optional<streaming::HostProfile> FindPairedHost(const std::string& host_id) {
    for (const streaming::HostProfile& host : LoadSavedHosts()) {
        if (host.paired && host.id == host_id) {
            return host;
        }
    }
    return std::nullopt;
}

void UpsertSavedHost(const streaming::HostProfile& host) {
    std::vector<streaming::HostProfile> hosts = LoadSavedHosts();
    bool updated = false;
    for (streaming::HostProfile& existing : hosts) {
        if (existing.address == host.address || (!host.id.empty() && existing.id == host.id)) {
            existing = host;
            updated = true;
            break;
        }
    }
    if (!updated) {
        hosts.push_back(host);
    }
    (void)streaming::SaveHostStore(HostStorePath(), hosts);
    (void)streaming::WriteHostShortcutFile(HostShortcutsDir(), host);
    TouchGames();
}

void RemoveSavedHostByAddress(const std::string& address) {
    std::vector<streaming::HostProfile> hosts = LoadSavedHosts();
    std::erase_if(hosts, [&](const streaming::HostProfile& h) { return h.address == address; });
    (void)streaming::SaveHostStore(HostStorePath(), hosts);
    TouchGames();
}

void StartNetworkProbeForHost(const streaming::HostProfile& host, bool apply_settings) {
    const streaming::ClientCapabilities caps = LocalClientCaps();
    const streaming::StreamSettings stream_cfg = ReadConsoleStreamSettings();
    auto metrics_out = std::make_shared<streaming::NetworkMetrics>();
    auto profile_out = std::make_shared<streaming::ResolvedStreamProfile>();
    Svc().stage->Toast("Probing network quality to " + host.name + "...", 2.0f);

    Svc().jobs->Run(
        "artemis.probe",
        [host, caps, stream_cfg, metrics_out, profile_out](Job&) {
            streaming::BridgedHostEndpoint bridge_ep = streaming::ResolveHostForBridge(host);
            streaming::ProbeConfig cfg;
            cfg.host_address = bridge_ep.active ? bridge_ep.address : host.address;
            cfg.port = bridge_ep.active && bridge_ep.http_port != 0 ? bridge_ep.http_port : host.http_port;
            *metrics_out = streaming::ProbeHostNetwork(cfg);
            if (!metrics_out->probe_succeeded && !bridge_ep.active &&
                streaming::ReverseHostBridge::Global().IsGoogleDriveReady()) {
                bridge_ep = streaming::ReverseHostBridge::Global().ConnectHostViaWan(host, 8000);
                if (bridge_ep.active) {
                    cfg.host_address = bridge_ep.address;
                    cfg.port = bridge_ep.http_port != 0 ? bridge_ep.http_port : host.http_port;
                    *metrics_out = streaming::ProbeHostNetwork(cfg);
                }
            }
            if (bridge_ep.active && bridge_ep.rtt_ms > 0.0) {
                metrics_out->min_rtt_ms = std::max(metrics_out->min_rtt_ms, bridge_ep.rtt_ms);
                metrics_out->avg_rtt_ms = std::max(metrics_out->avg_rtt_ms, bridge_ep.rtt_ms);
            }
            if (bridge_ep.active && bridge_ep.is_wan) {
                metrics_out->is_lan = false;
                const double rtt_s = std::max(0.010, metrics_out->avg_rtt_ms / 1000.0);
                metrics_out->estimated_mbps = std::min(metrics_out->estimated_mbps, std::clamp(0.8 / rtt_s, 6.0, 50.0));
            }
            *profile_out = streaming::SelectOptimalProfile(*metrics_out, caps, stream_cfg);
            return Status{};
        },
        [host, apply_settings, metrics_out, profile_out](Job&) {
            streaming::HostProfile updated = host;
            if (metrics_out->probe_succeeded) {
                updated.last_rtt_ms = metrics_out->min_rtt_ms;
                updated.last_tier = streaming::ToString(profile_out->tier);
                UpsertSavedHost(updated);
            }
            if (apply_settings) {
                ApplyRecommendedSettings(*profile_out);
            }
            if (metrics_out->probe_succeeded) {
                Svc().stage->Toast(
                    std::format("{} ({:.1f} ms): {}", streaming::TierLabel(profile_out->tier),
                                metrics_out->min_rtt_ms, profile_out->summary),
                    4.0f);
            } else {
                Svc().stage->Toast("Host didn't reply to the probe. Using " +
                                       streaming::TierLabel(profile_out->tier) + ".",
                                   3.5f);
            }
            RebuildTop();
        });
}

void RefreshPairedHostApps(const streaming::HostProfile& host) {
    const std::filesystem::path dir = StreamingDir();
    auto apps_out = std::make_shared<std::vector<streaming::RemoteApp>>();
    auto error_out = std::make_shared<std::string>();
    Svc().stage->Toast("Refreshing apps from " + host.name + "...", 2.0f);

    Svc().jobs->Run(
        "artemis.applist",
        [host, dir, apps_out, error_out](Job&) {
            auto id = streaming::LoadOrCreateClientIdentity(dir);
            if (!id) {
                *error_out = id.error();
                return Status{};
            }
            auto fetched = streaming::FetchAppList(host, *id);
            if (!fetched && !streaming::ResolveHostForBridge(host).active &&
                streaming::ReverseHostBridge::Global().IsGoogleDriveReady()) {
                const auto wan_ep = streaming::ReverseHostBridge::Global().ConnectHostViaWan(host, 8000);
                if (wan_ep.active) {
                    fetched = streaming::FetchAppList(host, *id);
                }
            }
            if (!fetched) {
                *error_out = fetched.error();
                return Status{};
            }
            *apps_out = fetched.take();
            return Status{};
        },
        [host, apps_out, error_out](Job&) {
            if (!error_out->empty()) {
                Svc().stage->Toast("Could not refresh apps: " + *error_out, 4.0f);
                return;
            }
            streaming::HostProfile updated = host;
            updated.apps = *apps_out;
            if (!updated.apps.empty()) {
                updated.default_app_id = updated.apps.front().id;
                updated.default_app_name = updated.apps.front().title;
            }
            UpsertSavedHost(updated);
            ClearAttemptedCoversForHost(updated.id);
            Svc().stage->Toast(std::format("Loaded {} app(s) from {}.", updated.apps.size(), updated.name), 3.0f);
            RebuildTop();
        });
}

void UnpairSavedHost(const streaming::HostProfile& host, std::function<void()> on_done) {
    Svc().stage->Confirm(
        "Unpair " + host.name + "?",
        "Removes this PC's tab from EmuDEN. You can pair it again anytime in PC Streaming.",
        "Unpair",
        [host, on_done = std::move(on_done)] {
            const std::filesystem::path dir = StreamingDir();
            Svc().jobs->Run(
                "artemis.unpair",
                [host, dir](Job&) {
                    if (auto id = streaming::LoadOrCreateClientIdentity(dir)) {
                        streaming::UnpairHost(host, id->unique_id);
                    }
                    return Status{};
                },
                [host, on_done](Job&) {
                    RemoveSavedHostByAddress(host.address);
                    Svc().stage->Toast("Unpaired " + host.name + ".", 2.5f);
                    if (on_done) {
                        on_done();
                    }
                    RebuildTop();
                });
        });
}

void LaunchPairedHostApp(const streaming::HostProfile& host, int app_id, const std::string& app_title) {
    const std::string title = app_title.empty() ? "Desktop" : app_title;
    streaming::HostProfile saved = host;
    saved.default_app_id = app_id;
    saved.default_app_name = title;
    UpsertSavedHost(saved);

    Svc().stage->Push("artemis_stream",
                      {{"host_id", host.id},
                       {"app_id", std::to_string(app_id)},
                       {"app_title", title}});
}

std::string HostStatusSummary(const streaming::HostProfile& host) {
    const streaming::BridgedHostEndpoint b_ep = streaming::ResolveHostForBridge(host);
    std::string line = host.address;
    if (b_ep.active && b_ep.is_wan) {
        line += "  \xC2\xB7  Internet";
    }
    if (host.last_rtt_ms > 0.0) {
        line += std::format("  \xC2\xB7  {:.1f} ms", host.last_rtt_ms);
    }
    if (host.is_emuden_host) {
        line += "  \xC2\xB7  EmuDEN Host";
    } else if (host.supports_apollo_virtual_display) {
        line += "  \xC2\xB7  Apollo Virtual Display";
    }
    if (host.rom_port != 0) {
        line += "  \xC2\xB7  LAN ROMs";
    }
    line += std::format("  \xC2\xB7  {} app{}", host.apps.size(), host.apps.size() == 1 ? "" : "s");
    return line;
}

void BuildPairedPcTabContent(
    ui::Node* parent,
    const streaming::HostProfile& host,
    float room_width,
    bool list_view,
    std::function<void(const std::string& title, const std::string& subtitle)> on_focus_info,
    std::function<void()> on_unpaired) {
    // Action bar: Refresh Apps, Network Auto-Tune, Stream Settings, Unpair.
    ui::Node* actions = parent->Add(ui::MakeShelf(10));
    actions->id = "paired_pc.actions." + host.id;
    actions->SetPadding(6, 4);

    auto add_btn = [&](const std::string& id, const std::string& text, std::function<void()> fn) {
        auto* btn = actions->Emplace<ui::Button>(text, std::move(fn));
        btn->id = id;
        btn->height = 40;
    };
    add_btn("paired_pc.refresh." + host.id, Tr("artemis.refresh_apps"),
            [host] { RefreshPairedHostApps(host); });
    add_btn("paired_pc.tune." + host.id, Tr("artemis.auto_tune"),
            [host] { StartNetworkProbeForHost(host, true); });
    add_btn("paired_pc.settings." + host.id, Tr("artemis.stream_settings"),
            [] { Svc().stage->Push("console", {{"system", "pcstream"}}); });
    add_btn("paired_pc.unpair." + host.id, Tr("artemis.unpair"),
            [host, on_unpaired] { UnpairSavedHost(host, on_unpaired); });

    ui::Node* presets = parent->Add(ui::MakeShelf(8));
    presets->id = "paired_pc.presets." + host.id;
    presets->SetPadding(6, 2);
    const std::string active_preset =
        Svc().settings ? Svc().settings->GetString("streaming.host." + host.id + ".preset", "")
                       : "";
    auto add_preset = [&](const char* key, const char* label) {
        const bool is_active = active_preset == key;
        const std::string text = is_active ? (std::string("\xE2\x97\x8F ") + label) : label;
        auto* btn = presets->Emplace<ui::Button>(
            text, [hid = host.id, k = std::string(key), lbl = std::string(label), is_active] {
                if (Svc().settings) {
                    const std::string pkey = "streaming.host." + hid + ".preset";
                    if (is_active) {
                        Svc().settings->Remove(pkey);
                        Svc().stage->Toast("Using default stream settings for this PC.", 2.5f);
                    } else {
                        Svc().settings->SetString(pkey, k);
                        Svc().stage->Toast("Preset set to " + lbl + " for this PC.", 2.5f);
                    }
                }
                RebuildTop();
            });
        btn->id = std::format("paired_pc.preset.{}.{}", host.id, key);
        btn->height = 34;
    };
    add_preset("ultra", "Ultra LAN");
    add_preset("balanced", "Balanced");
    add_preset("low_latency", "Low Latency");

    std::vector<streaming::RemoteApp> apps = host.apps;
    if (apps.empty()) {
        auto* hint = parent->Emplace<ui::Label>(Tr("artemis.no_apps"));
        hint->tone = ui::Tone::Dim;
        streaming::RemoteApp desktop;
        desktop.id = host.default_app_id;
        desktop.title = host.default_app_name.empty() ? "Desktop" : host.default_app_name;
        apps.push_back(std::move(desktop));
    }

    // Queue missing or previously corrupted Steam cover downloads so box art populates live.
    std::vector<streaming::RemoteApp> missing_covers;
    for (const streaming::RemoteApp& app : apps) {
        if ((app.has_cover || (app.is_steam && !app.steam_appid.empty())) &&
            !HasValidImageMagicFile(HostCoverFile(host, app.id))) {
            missing_covers.push_back(app);
        }
    }
    if (!missing_covers.empty()) {
        StartCoverFetchJob(host, std::move(missing_covers));
    }

    std::vector<streaming::RemoteApp> general_apps;
    std::vector<streaming::RemoteApp> steam_apps;
    for (const streaming::RemoteApp& app : apps) {
        if (app.is_steam && !app.steam_appid.empty()) {
            steam_apps.push_back(app);
        } else {
            general_apps.push_back(app);
        }
    }

    auto app_subtitle = [&](const streaming::RemoteApp& app) {
        std::string sub = host.name + "  \xC2\xB7  " + host.address;
        if (app.is_steam) {
            sub += "  \xC2\xB7  Steam Big Picture · Virtual Display";
        }
        if (app.hdr_supported) {
            sub += "  \xC2\xB7  HDR10";
        }
        return sub;
    };

    if (list_view) {
        ui::Node* list = parent->Add(ui::MakeList(6));
        list->id = "paired_pc.apps." + host.id;
        list->pad_right = Svc().theme->margin;
        list->pad_bottom = 24;
        for (const streaming::RemoteApp& app : apps) {
            ui::RowSpec spec;
            spec.kind = ui::RowSpec::Kind::Value;
            spec.id = std::format("paired_pc.app.{}.{}", host.id, app.id);
            spec.label = app.title;
            const std::string badge = app.is_steam ? (app.hdr_supported ? "Steam · HDR10" : "Steam Big Picture")
                                                   : (app.hdr_supported ? "HDR10 · Stream" : "Stream");
            spec.value = [badge] { return badge; };
            spec.action = [host, app] { LaunchPairedHostApp(host, app.id, app.title); };
            auto* row = list->Emplace<ui::Row>(std::move(spec));
            row->id = std::format("paired_pc.app.{}.{}", host.id, app.id);
            if (on_focus_info) {
                row->on_focus = [on_focus_info, app, sub = app_subtitle(app)] { on_focus_info(app.title, sub); };
            }
        }
        return;
    }

    const int columns = GridColumns(room_width);
    ui::Node* grid = parent->Add(ui::MakeList(14));
    grid->id = "paired_pc.apps." + host.id;
    grid->pad_top = 8;
    grid->pad_left = 10;
    grid->pad_bottom = 24;
    grid->scroll_margin = 30;

    auto append_grid_section = [&](const std::string& heading, const std::vector<streaming::RemoteApp>& section_apps) {
        if (section_apps.empty()) {
            return;
        }
        if (!heading.empty()) {
            auto* h = grid->Emplace<ui::Label>(heading);
            h->pad_top = 10;
            h->pad_bottom = 2;
        }
        ui::Node* row = nullptr;
        int in_row = 0;
        for (const streaming::RemoteApp& app : section_apps) {
            if (!row || in_row == columns) {
                row = grid->Add(ui::MakeBox(ui::Axis::Row, 18));
                row->align = ui::Align::Start;
                in_row = 0;
            }
            std::string cover_path;
            const std::filesystem::path cf = HostCoverFile(host, app.id);
            if (HasValidImageMagicFile(cf)) {
                cover_path = PathToUtf8(cf);
            }
            auto* tile = row->Emplace<ui::Tile>(app.title, std::move(cover_path), GRID_COVER_W, GRID_COVER_H);
            tile->id = std::format("paired_pc.app.{}.{}", host.id, app.id);
            if (app.is_steam) {
                tile->badge = app.hdr_supported ? "Steam · HDR" : "Steam";
            } else {
                tile->badge = app.hdr_supported
                                  ? "HDR"
                                  : (host.is_emuden_host ? "EmuDEN"
                                                         : (host.supports_apollo_virtual_display ? "Apollo" : "PC"));
            }
            tile->on_activate = [host, app] { LaunchPairedHostApp(host, app.id, app.title); };
            if (on_focus_info) {
                tile->on_focus = [on_focus_info, app, sub = app_subtitle(app)] { on_focus_info(app.title, sub); };
            }
            ++in_row;
        }
    };

    append_grid_section(steam_apps.empty() ? std::string() : std::string("Streaming Desktop & Apps"), general_apps);
    append_grid_section("Steam Library (Big Picture on Virtual Display)", steam_apps);
}

} // namespace artemis

namespace {

class PairedPcScreen final : public ui::Page {
public:
    void Build() override {
        revision_ = GamesRevision();
        const std::string host_id = Param("host");
        const auto host = artemis::FindPairedHost(host_id);
        if (!host) {
            ui::Node* content = BuildLevelFrame(*this, Tr("artemis.title"));
            content->Emplace<ui::Label>("This PC is no longer paired.")->tone = ui::Tone::Dim;
            return;
        }

        ui::Node* content = BuildLevelFrame(*this, host->name);
        content->gap = 10;
        auto* sub = content->Emplace<ui::Label>(artemis::HostStatusSummary(*host));
        sub->tone = ui::Tone::Dim;
        const float room = PageWidth() - 2 * Svc().theme->margin - 10;
        artemis::BuildPairedPcTabContent(
            content, *host, room, false, nullptr,
            [] {
                if (Svc().stage->Depth() > 1) {
                    Svc().stage->Pop();
                } else {
                    Svc().stage->Replace("home");
                }
            });
    }

    void Update(ui::Context&) override {
        if (GamesRevision() != revision_) {
            Rebuild();
        }
    }

    bool OnNav(input::Nav nav) override {
        if (nav != input::Nav::Back) {
            return false;
        }
        if (GetStage().Depth() > 1) {
            GetStage().Pop();
        } else {
            GetStage().Replace("home");
        }
        return true;
    }

    std::vector<ui::Hint> Hints() const override {
        return {{input::Nav::Confirm, Tr("hint.start")}, {input::Nav::Back, Tr("common.back")}};
    }

private:
    std::uint64_t revision_ = 0;
};

} // namespace

DEN_REGISTER_SCREEN("paired_pc", PairedPcScreen);

} // namespace den::app
