// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// The Player section of the settings: what den::player reads when a game opens.

#include <algorithm>
#include <iterator>

#include "den/app/app.h"
#include "den/app/pages.h"
#include "den/app/registry.h"
#include "den/app/black_frames.h"
#include "dual_screen.h"
#include "den/app/picture_choice.h"

namespace den::app {

namespace {

constexpr int SPEEDS[] = {2, 3, 4, 8};

ui::RowSpec Switch(const char* key, const char* label, bool fallback, const char* description) {
    ui::RowSpec row = ToggleRow(
        key, label, [key, fallback] { return Svc().settings->GetBool(key, fallback); },
        [key](bool on) { Svc().settings->SetBool(key, on); });
    row.description = description;
    return row;
}

std::vector<ui::RowSpec> GameplayRows() {
    std::vector<ui::RowSpec> rows;
    rows.push_back(Switch("player.resume", "Continue where I left off", true,
                          "A game opens at the moment it was closed"));
    rows.push_back(Switch("player.rewind", "Rewind", true, "Keeps the last moments of play to go back to"));
    rows.push_back(ChoiceRow(
        "player.fast_forward_speed", "Fast-forward speed", {"2x", "3x", "4x", "8x"},
        [] {
            const int speed = static_cast<int>(Svc().settings->GetNumber("player.fast_forward_speed", 3));
            const auto it = std::find(std::begin(SPEEDS), std::end(SPEEDS), speed);
            return it == std::end(SPEEDS) ? 1 : static_cast<int>(it - std::begin(SPEEDS));
        },
        [](int index) { Svc().settings->SetNumber("player.fast_forward_speed", SPEEDS[index]); }));
    rows.push_back(ChoiceRow(
        "player.fps_overlay", "Frame rate", {"Off", "On", "With a graph"},
        [] {
            const auto& settings = *Svc().settings;
            return std::clamp(static_cast<int>(settings.GetNumber(
                                  "player.fps_overlay", settings.GetBool("player.show_fps", false) ? 1 : 0)),
                              0, 2);
        },
        [](int index) { Svc().settings->SetNumber("player.fps_overlay", index); }));
    return rows;
}

std::vector<ui::RowSpec> VideoRows() {
    std::vector<ui::RowSpec> rows;
    rows.push_back(Switch("player.smooth", "Smooth picture", true, "Off shows sharp pixels"));
    {
        const std::vector<std::string> ids = PictureIds();
        std::vector<std::string> names;
        for (const std::string& id : ids) {
            names.push_back(PictureName(id));
        }
        ui::RowSpec picture = ChoiceRow(
            "player.picture", "Picture", std::move(names),
            [ids] {
                const std::string id = Svc().settings->GetString(PICTURE_KEY.name(), PICTURE_KEY.fallback());
                const auto it = std::find(ids.begin(), ids.end(), id);
                return it == ids.end() ? 0 : static_cast<int>(it - ids.begin());
            },
            [ids](int index) {
                Svc().settings->SetString(PICTURE_KEY.name(), ids[static_cast<std::size_t>(index)]);
            });
        picture.description = "Auto picks per-console defaults. Override per console or game in the pause menu";
        rows.push_back(std::move(picture));
    }
    for (ui::RowSpec& row : DualScreenSettingRows()) {
        rows.push_back(std::move(row));
    }
    {
        ui::RowSpec bfi = Switch(BFI_KEY.name().c_str(), BFI_LABEL, false,
                                 "Sharper motion at 120 Hz and up (device-only, causes flicker)");
        rows.push_back(std::move(bfi));
        ui::RowSpec strength = ChoiceRow(
            BFI_STRENGTH_KEY.name(), "Black frames", {"Every refresh", "Half (brighter)"},
            [] { return Svc().settings->GetString(BFI_STRENGTH_KEY.name(), "full") == "half" ? 1 : 0; },
            [](int index) { Svc().settings->SetString(BFI_STRENGTH_KEY.name(), index == 1 ? "half" : "full"); });
        strength.description = "At 180 Hz and up, sets how many refreshes between frames are black";
        rows.push_back(std::move(strength));
    }
    rows.push_back(Switch("player.overlay_on_second_screen", "Pause menu on the second screen", true,
                          "Opens the menu beside the game on dual-screen devices"));
    rows.push_back(Switch("player.swap_displays", "Game on the second screen", false,
                          "Swaps the game and quick settings on dual-screen devices"));
    return rows;
}

std::vector<ui::RowSpec> ButtonLabelRows() {
    return {Switch("player.pad_by_label", "Buttons by their label", true,
                   "Matches A to A on every controller. Turn off to map by position")};
}

} // namespace

DEN_REGISTER_SETTINGS_GROUP(30, "Playback", "Gameplay, picture, shaders, and audio",
                            10, "Gameplay", GameplayRows);
DEN_REGISTER_SETTINGS_GROUP(30, "Playback", "Gameplay, picture, shaders, and audio",
                            20, "Video & motion", VideoRows);
DEN_REGISTER_SETTINGS_GROUP(40, "Controllers", "Gamepads, buttons, keyboard, and touch",
                            15, "Button layout", ButtonLabelRows);

} // namespace den::app
