// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "den/base/result.h"

namespace den::host {

struct HostAppEntry {
    int id = 0;
    std::string title;
    bool hdr_supported = true;
    bool is_steam = false;
    bool is_big_picture = false;
    std::string steam_appid;
    std::filesystem::path cover_path;
    std::filesystem::path install_dir;
};

/// Resolves a deterministic Moonlight App ID for a Steam AppID string (`100000 + steam_id`).
int MakeHostAppIdForSteamApp(std::string_view steam_appid);

/// Finds the best local Steam library cover art file for `steam_appid` under `steam_root`.
std::filesystem::path FindSteamCoverArt(const std::filesystem::path& steam_root,
                                        std::string_view steam_appid);

/// Builds the host's `/applist` catalog: Desktop (1), Steam Big Picture (2), and installed Steam games.
std::vector<HostAppEntry> BuildHostAppCatalog(const std::optional<std::filesystem::path>& steam_root,
                                              bool include_steam_games = true);

/// Formats `apps` as Moonlight/Apollo `/applist` XML (`<root status_code="200">...</root>`).
std::string FormatAppListXml(std::span<const HostAppEntry> apps);

/// Builds the Steam Big Picture URI / command description for launching `app`.
std::string BuildBigPictureLaunchUri(const HostAppEntry& app);

/// Launches the requested app (Desktop, Steam Big Picture, or Steam game in Big Picture mode).
Status LaunchHostApp(const HostAppEntry& app, const std::optional<std::filesystem::path>& steam_root);

/// Closes Steam Big Picture overlay if `was_steam` is true and closes gently.
void CloseBigPictureIfNeeded(bool was_steam);

/// Returns true if `file_path` resides cleanly inside `dir_path` (normalized, case-insensitive).
bool IsPathUnderDirectory(const std::filesystem::path& file_path, const std::filesystem::path& dir_path);

/// Returns true if the given Steam AppID is currently running (via Steam registry or install-dir processes).
bool IsSteamGameRunning(std::string_view steam_appid, const std::filesystem::path& install_dir);

/// Gracefully closes (WM_CLOSE) and force-terminates any remaining processes belonging to a Steam game.
void TerminateSteamGame(std::string_view steam_appid, const std::filesystem::path& install_dir);

} // namespace den::host
