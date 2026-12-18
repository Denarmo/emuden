// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// The buttons of the game's pad (a libretro RetroPad) and which button of the player's pad
// presses each: the default by label or position, and the user's remap kept in the settings.

#pragma once

#include <array>
#include <optional>
#include <string>
#include <string_view>

#include "den/input/input.h"

namespace den::store {
class Settings;
}

namespace den::player {

inline constexpr int GAME_BUTTONS = 16;

/// The name of a game button by its RetroPad bit number: "b", "y", "select", "start", "up",
/// "down", "left", "right", "a", "x", "l", "r", "l2", "r2", "l3", "r3". These are the names
/// plugin manifests use.
const char* GameButtonName(int button);
/// -1 when unknown.
int GameButtonFromName(std::string_view name);
/// "south", "east", ... for settings; PadButton::Count when unknown.
const char* PadButtonName(input::PadButton button);
input::PadButton PadButtonFromName(std::string_view name);

/// What a console's own pad is like, from its plugin manifest (presentation.layout and
/// digital_only); for what a manifest does not say, the player's own lists of consoles.
struct PadTraits {
    bool nintendo_layout = false; // A on the right and B below it
    bool digital_only = false;    // no stick: the left stick is the D-pad too
};
/// Called by the app for each console its plugins describe; any thread.
void SetPadTraits(const std::string& system, std::optional<bool> nintendo_layout,
                  std::optional<bool> digital_only);
PadTraits PadTraitsOf(std::string_view system);

/// For each game button, the pad button that presses it (PadButton::Count = none).
using ButtonMap = std::array<input::PadButton, GAME_BUTTONS>;

/// Without a remap. `by_label`: on a console with Nintendo's layout a pad lettered the other
/// way round (Xbox) presses the game button of the same letter.
ButtonMap DefaultButtons(std::string_view system, input::PadFamily family, bool by_label);
/// Scope for button remaps and deadzones: per-pad GUID overrides per-port, which overrides
/// system-wide settings.
struct ButtonScope {
    std::string_view pad_id;
    int port = -1;
};

inline constexpr float DEFAULT_STICK_DEADZONE = 0.12f;

/// The default with the user's remap for `system` applied.
ButtonMap LoadButtons(const store::Settings* settings, std::string_view system,
                      input::PadFamily family, bool by_label);
/// The default with system, port, and pad-specific remaps applied in order.
ButtonMap LoadButtonsScoped(const store::Settings* settings, std::string_view system,
                            input::PadFamily family, bool by_label, const ButtonScope& scope);
/// Remembers that `source` presses game button `button` on `system`.
void SaveButton(store::Settings& settings, std::string_view system, int button,
                input::PadButton source);
void SaveButtonScoped(store::Settings& settings, std::string_view system, int button,
                      input::PadButton source, const ButtonScope& scope);
/// Forgets every remap and shortcut of `system` (or of a specific scope).
void ResetButtons(store::Settings& settings, std::string_view system);
void ResetButtonsScoped(store::Settings& settings, std::string_view system, const ButtonScope& scope);
bool HasRemap(const store::Settings& settings, std::string_view system);
bool HasRemapScoped(const store::Settings& settings, std::string_view system, const ButtonScope& scope);
/// Stick deadzone in 0..0.45 for `system` and `scope` (falls back port -> system -> 0.12).
float LoadDeadzone(const store::Settings* settings, std::string_view system, const ButtonScope& scope = {});
void SaveDeadzone(store::Settings& settings, std::string_view system, float deadzone, const ButtonScope& scope = {});

/// What a pad button can do in a game besides pressing a game button.
enum class Shortcut {
    Menu,
    FastForward,
    Rewind,
    SaveState,
    LoadState,
    NextPicture,
    SwapScreens,
    FrameRate,
    Microphone, // held: the core's microphone button (Session::MicrophoneButton)
    Screenshot,
    RecordClip,
    Count
};
inline constexpr int SHORTCUTS = static_cast<int>(Shortcut::Count);
/// "menu", "fast_forward", ... as kept in the settings.
const char* ShortcutName(Shortcut shortcut);
/// For each shortcut, the pad button that does it (PadButton::Count = none). None by default.
using ShortcutMap = std::array<input::PadButton, SHORTCUTS>;
ShortcutMap LoadShortcuts(const store::Settings* settings, std::string_view system);
/// Puts `shortcut` on `source` for `system`; PadButton::Count takes it off.
void SaveShortcut(store::Settings& settings, std::string_view system, Shortcut shortcut,
                  input::PadButton source);

} // namespace den::player
