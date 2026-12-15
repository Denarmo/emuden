// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Public helpers for Switch 2 / Switch per-title mods and Atmosphere cheat files:
// title ID normalization, active mod counting, Android cross-app ZIP staging for
// DenNxActivity (io.github.ecp.extra.MODS_URI), and Atmosphere .txt cheat parsing.

#pragma once

#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "den/base/result.h"

namespace den::plugins {

/// Extracts a 16-character uppercase hex Switch/Switch 2 title ID from
/// "switch2:0400...", "switch:0100...", "[0400...]", or bare "0400...".
/// Returns empty string when no non-zero 16-hex title ID is present.
std::string ExtractTitleIdHex(std::string_view raw);

/// Resolves the per-title mods root: $EMUDEN_MODS_DIR when set, else <data_dir>/mods.
std::filesystem::path TitleModsRoot(const std::filesystem::path& data_dir);

/// Counts currently enabled mods for (system, title_id). Returns 0 when none or invalid.
std::size_t ActiveTitleModCount(const std::filesystem::path& data_dir, std::string_view system,
                                std::string_view title_id);

/// Stages all currently enabled mods for a Switch 2 / Switch title into a stored ZIP at
/// <cache_dir>/active_mods_<TITLE_ID_UPPER>.zip with entries prefixed "<system>/<TID_UPPER>/..."
/// (including a filtered enabled.json and only enabled mod directories, excluding .archives/
/// and .disabled mods). Returns an empty path when the title has 0 enabled mods (and removes
/// any stale staged zip for that title).
Result<std::filesystem::path> StageActiveSwitch2ModsZip(const std::filesystem::path& data_dir,
                                                        const std::filesystem::path& cache_dir,
                                                        std::string_view title_id,
                                                        std::string_view system = "switch2");

struct AtmosphereCheat {
    std::string name;
    std::string code; // hex lines joined by '+'
    bool enabled = false;
};

/// Parses an Atmosphere Switch/Switch 2 cheat .txt file ([Cheat Name] followed by 8-hex-word
/// opcode lines). Returns failure when no valid cheat blocks are found.
Result<std::vector<AtmosphereCheat>> ParseAtmosphereCheats(std::string_view text);

/// Scans installed mods for (system, title_id) for Atmosphere cheat .txt files under
/// <mod_dir>/cheats/*.txt and <title_dir>/cheats/*.txt.
std::vector<AtmosphereCheat> ScanModCheats(const std::filesystem::path& data_dir,
                                           std::string_view system,
                                           std::string_view title_id);

} // namespace den::plugins
