// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include "den/base/result.h"

namespace den::host {

struct HostConfig {
    std::string host_name;
    std::string unique_id;
    std::uint16_t preferred_http_port = 47989;
    std::uint16_t preferred_https_port = 47984;
    std::uint16_t preferred_rtsp_port = 48010;
    std::uint16_t preferred_rom_port = 47970;
    bool auto_optimize = true;
    bool isolate_virtual_display = true;
    bool mute_host_audio = true;
    bool serve_lan_roms = true;
    bool expose_steam_library = true;
    bool auto_approve_lan_pin = true;
    bool enable_parent_lan_bridge = true;
    bool enable_internet_streaming = true;
    int config_version = 2;
    int max_bitrate_kbps = 120000;
    int target_fps_cap = 120;
    std::string preferred_codec = "auto"; // auto, av1, hevc, h264
    int fec_percentage = 15;
    std::vector<std::string> extra_parent_subnets;
};

/// Returns the host subdirectory `<data_dir>/host`.
std::filesystem::path HostDir(const std::filesystem::path& user_data_dir);

/// Returns `<data_dir>/host/host_config.json`.
std::filesystem::path HostConfigPath(const std::filesystem::path& user_data_dir);

/// Returns `<data_dir>/host/status.json`.
std::filesystem::path HostStatusPath(const std::filesystem::path& user_data_dir);

/// Loads `<data_dir>/host/host_config.json` (generating `unique_id` & default `host_name` on first run).
HostConfig LoadOrCreateHostConfig(const std::filesystem::path& user_data_dir);

/// Persists `cfg` atomically to `<data_dir>/host/host_config.json`.
Status SaveHostConfig(const std::filesystem::path& user_data_dir, const HostConfig& cfg);

} // namespace den::host
