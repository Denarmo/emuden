// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Core types, settings, resolved streaming profiles, and .artemis host profile persistence
// for EmuDEN's Artemis / Apollo / Sunshine PC streaming module.

#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "den/base/result.h"

namespace den::streaming {

enum class Codec { Auto, Av1, Hevc, H264, DenWave };

enum class QualityPreset { Auto, UltraLan, Balanced, LowLatency, Cellular };

enum class FramePacingMode { WarpLowLatency, Balanced, Smooth };

enum class AudioMode { Stereo, Surround51, Surround71 };

enum class TrackpadMode { Natural, Direct, Off };

enum class UpscalerMode { Auto, Off, Fsr1Sharp, Fsr1Smooth, Neural };

enum class NetworkTier {
    UltraLan,    // Gigabit / Wi-Fi 6E LAN (<4ms RTT, <=0.1% loss, >=100 Mbps)
    GoodWifi,    // Clean 5/6 GHz Wi-Fi (<=12ms RTT, <=0.5% loss, >=45 Mbps)
    FastWan,     // Fiber / fast remote link (<=28ms RTT, <=1.0% loss, >=25 Mbps)
    BalancedWan, // Standard broadband / decent Wi-Fi (<=55ms RTT, <=2.5% loss, >=12 Mbps)
    Constrained, // High-latency / congested Wi-Fi (<=110ms RTT, <=5.0% loss, >=5 Mbps)
    Cellular,    // Cellular / unstable link (>110ms RTT or >5% loss or <5 Mbps)
};

struct ClientCapabilities {
    int display_width = 1920;
    int display_height = 1080;
    int display_refresh_hz = 60;
    bool supports_hdr = false;
    bool supports_av1 = true;
    bool supports_hevc = true;
    bool supports_h264 = true;
    bool is_handheld = false;
    bool is_metered = false;
};

struct StreamSettings {
    bool auto_quality = true;
    QualityPreset quality_preset = QualityPreset::Auto;
    std::string resolution = "auto"; // auto, native, 2160p, 1440p, 1080p, 720p, 540p, 480p
    std::string fps = "auto";        // auto, 120, 90, 60, 30
    Codec codec = Codec::Auto;
    bool hdr = false;
    int bitrate_kbps = 0; // 0 = automatic
    bool virtual_display = true;
    AudioMode audio_mode = AudioMode::Stereo;
    FramePacingMode frame_pacing = FramePacingMode::WarpLowLatency;
    TrackpadMode trackpad_mode = TrackpadMode::Natural;
    UpscalerMode upscaler = UpscalerMode::Auto;
    int sharpness = -1; // -1 = follow upscaler default, 0..100 = explicit RCAS percent
};

struct ResolvedStreamProfile {
    int width = 1920;
    int height = 1080;
    int fps = 60;
    Codec codec = Codec::Hevc;
    bool hdr = false;
    int bitrate_kbps = 25000;
    int min_bitrate_kbps = 4000;
    int max_bitrate_kbps = 60000;
    int fec_percentage = 15; // 5..35% Reed-Solomon / GF(256) parity overhead
    FramePacingMode frame_pacing = FramePacingMode::WarpLowLatency;
    bool virtual_display = true;
    int audio_channels = 2;
    NetworkTier tier = NetworkTier::GoodWifi;
    UpscalerMode upscaler = UpscalerMode::Auto;
    std::string summary;
};

struct RemoteApp {
    int id = 0;
    std::string title;
    bool hdr_supported = false;
    bool is_steam = false;
    std::string steam_appid;
    bool has_cover = false;
};

struct HostProfile {
    std::string id;
    std::string name;
    std::string address;
    std::uint16_t http_port = 47989;
    std::uint16_t https_port = 47984;
    std::string mac;
    std::string unique_id;
    bool paired = false;
    bool supports_apollo_virtual_display = false;
    bool virtual_display = true;
    bool is_emuden_host = false;
    std::uint16_t rom_port = 0;
    std::string gpu_name;
    std::string optimal_summary;
    int default_app_id = 0;
    std::string default_app_name = "Desktop";
    std::string client_cert_fingerprint;
    std::string server_cert_pem;
    double last_rtt_ms = -1.0;
    std::string last_tier;
    std::vector<RemoteApp> apps;
};

struct PairedPcTab {
    std::string host_id;
    std::string label;
    std::string address;
    bool supports_apollo_virtual_display = false;
    bool is_emuden_host = false;
    std::uint16_t rom_port = 0;
    double last_rtt_ms = -1.0;
    std::vector<RemoteApp> apps;
};

std::string ToString(Codec codec);
std::string ToString(QualityPreset preset);
std::string ToString(FramePacingMode mode);
std::string ToString(AudioMode mode);
std::string ToString(TrackpadMode mode);
std::string ToString(UpscalerMode mode);
std::string ToString(NetworkTier tier);
std::string TierLabel(NetworkTier tier);

Codec ParseCodec(std::string_view text);
QualityPreset ParseQualityPreset(std::string_view text);
FramePacingMode ParseFramePacingMode(std::string_view text);
AudioMode ParseAudioMode(std::string_view text);
TrackpadMode ParseTrackpadMode(std::string_view text);
UpscalerMode ParseUpscalerMode(std::string_view text);
int AudioChannelCount(AudioMode mode);

/// Serializes and parses a `.artemis` JSON host profile.
std::string SerializeHostProfile(const HostProfile& host);
Result<HostProfile> ParseHostProfile(std::string_view json_text);

/// Loads/saves the device-local list of paired/discovered Artemis hosts.
std::vector<HostProfile> LoadHostStore(const std::filesystem::path& file);
Status SaveHostStore(const std::filesystem::path& file, const std::vector<HostProfile>& hosts);

/// Writes a `.artemis` host shortcut file into `dir` (sanitized filename).
Result<std::filesystem::path> WriteHostShortcutFile(const std::filesystem::path& dir, const HostProfile& host);

/// Builds the list of dedicated tabs for paired PCs (`host.paired == true`) to display
/// alongside games/consoles in EmuDEN's main views. Unpaired PCs are omitted.
std::vector<PairedPcTab> BuildPairedPcTabs(const std::vector<HostProfile>& hosts);

} // namespace den::streaming
