// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Delta Emulator (.deltaskin) controller skin loader, coordinate solver, and storage registry.
// Supports both PNG and vector PDF (.deltaskin resizable) artwork, extendedEdges hit areas,
// custom screen outputFrames (including dual-screen NDS/3DS cutouts), and floating thumbsticks.

#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "den/base/result.h"
#include "den/gfx/types.h"
#include "touch_spec.h"

namespace den::app {

struct DeltaSkinInfo {
    std::string name;
    std::string identifier;
    std::string game_type_identifier;
    std::string system_id; // canonical EmuDEN system id (e.g. "gba", "nds", "ps2")
    std::filesystem::path archive_path;
    bool builtin = false;
    bool has_portrait = false;
    bool has_landscape = false;
};

struct DeltaSkinEdges {
    float top = 0;
    float bottom = 0;
    float left = 0;
    float right = 0;
};

struct DeltaSkinThumbstick {
    std::string name;
    float width = 0;
    float height = 0;
};

struct DeltaSkinItem {
    std::vector<std::string> button_inputs;
    // Non-empty when inputs is a directional dictionary (dpad or thumbstick).
    std::string dir_up;
    std::string dir_down;
    std::string dir_left;
    std::string dir_right;
    gfx::Rect frame{};
    DeltaSkinEdges extended_edges{};
    std::optional<DeltaSkinThumbstick> thumbstick;
};

struct DeltaSkinScreen {
    gfx::Rect input_frame{};
    gfx::Rect output_frame{};
    bool has_input_frame = false;
    bool has_output_frame = false;
};

struct DeltaSkinRepresentation {
    std::string asset_name;
    float mapping_width = 0;
    float mapping_height = 0;
    bool translucent = false;
    DeltaSkinEdges default_extended_edges{};
    std::vector<DeltaSkinItem> items;
    std::vector<DeltaSkinScreen> screens;
};

struct DeltaSkinPackage {
    DeltaSkinInfo info;
    std::string entry_prefix; // "" or "SubFolder/" if zip wraps files in a folder
    std::optional<DeltaSkinRepresentation> portrait_edge;
    std::optional<DeltaSkinRepresentation> portrait_standard;
    std::optional<DeltaSkinRepresentation> landscape_edge;
    std::optional<DeltaSkinRepresentation> landscape_standard;
};

/// Maps a Delta gameTypeIdentifier (e.g. "com.rileytestut.delta.game.gba") or EmuDEN
/// identifier ("io.github.denarmo.emuden.game.ps2") to an EmuDEN system id.
std::string SystemIdFromDeltaGameType(std::string_view game_type_id);

/// True when a skin targeting `skin_system` can be used for `target_system`
/// (exact match or compatible hardware siblings like gb/gbc, genesis/32x, sms/sg1000).
bool DeltaSkinMatchesSystem(std::string_view skin_system, std::string_view target_system);

/// Per-console settings key storing the chosen touch skin identifier ("", "auto",
/// "procedural", or a DeltaSkinInfo::identifier).
std::string TouchSkinSettingKey(std::string_view system_id);

/// Reads and validates a .deltaskin ZIP archive (including its info.json).
Result<DeltaSkinPackage> LoadDeltaSkinPackage(const std::filesystem::path& archive_path,
                                              bool builtin = false);

/// Lightweight inspection returning metadata without unpacking artwork.
Result<DeltaSkinInfo> InspectDeltaSkin(const std::filesystem::path& archive_path,
                                       bool builtin = false);

/// Lists bundled skins (assets/skins) and user-imported skins (<data_dir>/skins).
/// When `system_id` is non-empty, returns only skins compatible with that system.
std::vector<DeltaSkinInfo> ListDeltaSkins(const std::filesystem::path& data_dir,
                                          std::string_view system_id = {});

/// Validates and copies a user-selected or browser-downloaded .deltaskin archive into
/// `<data_dir>/skins/`. Returns the imported skin metadata.
Result<DeltaSkinInfo> ImportDeltaSkin(const std::filesystem::path& data_dir,
                                      const std::filesystem::path& source_path);

/// Deletes a user-imported skin by identifier (built-in skins cannot be removed).
Status RemoveDeltaSkin(const std::filesystem::path& data_dir, std::string_view identifier);

/// Resolves which .deltaskin (if any) should be active for `system_id` given the saved
/// setting value (`""`/`"auto"` -> bundled default, `"procedural"` -> none, else matching id).
std::optional<DeltaSkinInfo> ResolveActiveDeltaSkin(const std::filesystem::path& data_dir,
                                                    std::string_view system_id,
                                                    std::string_view selected_id);

/// Extracts/rasterizes needed artwork from `pkg` into `cache_dir` and solves all button,
/// D-pad, thumbstick, and screen frames for `in`.
Result<TouchDeckLayout> BuildDeltaSkinLayout(const DeltaSkinPackage& pkg,
                                             const std::filesystem::path& cache_dir,
                                             const TouchLayoutInput& in);

} // namespace den::app
