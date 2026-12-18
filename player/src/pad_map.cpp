// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <format>
#include <map>
#include <mutex>

#include "core/core.h"
#include "den/store/settings.h"
#include "pad_map.h"

namespace den::player {

namespace {

using input::PadButton;

constexpr float STICK_DEADZONE = 0.12f;
constexpr float TRIGGER_PRESSED = 0.35f;

// By RetroPad bit number.
constexpr std::array<std::string_view, GAME_BUTTONS> GAME_NAMES = {
    "b", "y", "select", "start", "up", "down", "left", "right",
    "a", "x", "l",      "r",     "l2", "r2",   "l3",   "r3"};
// A RetroPad is laid out like a SNES pad: B below, A right, Y left, X above.
constexpr ButtonMap BY_POSITION = {
    PadButton::South,  PadButton::West,     PadButton::Select,   PadButton::Start,
    PadButton::DpadUp, PadButton::DpadDown, PadButton::DpadLeft, PadButton::DpadRight,
    PadButton::East,   PadButton::North,    PadButton::L1,       PadButton::R1,
    PadButton::L2,     PadButton::R2,       PadButton::L3,       PadButton::R3};
constexpr std::array<std::string_view, static_cast<std::size_t>(PadButton::Count)> PAD_NAMES = {
    "south", "east", "west", "north", "up", "down",  "left",   "right", "l1",
    "r1",    "l2",   "r2",   "l3",    "r3", "start", "select", "guide"};

std::int16_t Axis(float value, float deadzone) {
    const float dz = std::clamp(deadzone, 0.0f, 0.45f);
    if (std::fabs(value) < dz) {
        return 0;
    }
    const float scaled = (std::fabs(value) - dz) / std::max(1.0f - dz, 0.01f);
    const float signed_val = std::copysign(std::clamp(scaled, 0.0f, 1.0f), value);
    return static_cast<std::int16_t>(signed_val * 32767.0f);
}

constexpr std::array<std::string_view, SHORTCUTS> SHORTCUT_NAMES = {
    "menu",         "fast_forward", "rewind",     "save_state", "load_state",
    "next_picture", "swap_screens", "frame_rate", "microphone", "screenshot",
    "record_clip"};

std::string CleanPadId(std::string_view pad_id) {
    std::string out;
    out.reserve(pad_id.size());
    for (char c : pad_id) {
        if (std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_') {
            out.push_back(c);
        }
    }
    return out;
}

std::string ScopePrefix(std::string_view system, const ButtonScope& scope) {
    const std::string pad = CleanPadId(scope.pad_id);
    if (!pad.empty()) {
        return std::format("player.buttons.{}.pad.{}", system, pad);
    }
    if (scope.port >= 0) {
        return std::format("player.buttons.{}.port.{}", system, scope.port);
    }
    return std::format("player.buttons.{}", system);
}

std::string RemapKey(std::string_view system, int button, const ButtonScope& scope = {}) {
    return std::format("{}.{}", ScopePrefix(system, scope), GAME_NAMES[static_cast<std::size_t>(button)]);
}

std::string DeadzoneKey(std::string_view system, const ButtonScope& scope = {}) {
    return std::format("{}.deadzone", ScopePrefix(system, scope));
}

std::string ShortcutKey(std::string_view system, int shortcut) {
    return std::format("player.shortcuts.{}.{}", system, SHORTCUT_NAMES[static_cast<std::size_t>(shortcut)]);
}

} // namespace

const char* GameButtonName(int button) {
    return button >= 0 && button < GAME_BUTTONS ? GAME_NAMES[static_cast<std::size_t>(button)].data()
                                                : "";
}

int GameButtonFromName(std::string_view name) {
    const auto it = std::find(GAME_NAMES.begin(), GAME_NAMES.end(), name);
    return it == GAME_NAMES.end() ? -1 : static_cast<int>(it - GAME_NAMES.begin());
}

const char* PadButtonName(PadButton button) {
    return button < PadButton::Count ? PAD_NAMES[static_cast<std::size_t>(button)].data() : "";
}

PadButton PadButtonFromName(std::string_view name) {
    const auto it = std::find(PAD_NAMES.begin(), PAD_NAMES.end(), name);
    return it == PAD_NAMES.end() ? PadButton::Count
                                 : static_cast<PadButton>(it - PAD_NAMES.begin());
}

struct KnownTraits {
    std::optional<bool> nintendo_layout, digital_only;
};

std::mutex g_traits_mutex;
std::map<std::string, KnownTraits, std::less<>> g_traits;

void SetPadTraits(const std::string& system, std::optional<bool> nintendo_layout,
                  std::optional<bool> digital_only) {
    std::lock_guard lock(g_traits_mutex);
    g_traits[system] = {nintendo_layout, digital_only};
}

PadTraits PadTraitsOf(std::string_view system) {
    // The consoles a manifest may not describe yet (an older installed one).
    static constexpr std::array<std::string_view, 12> NINTENDO = {
        "gb", "gbc", "gba", "nds", "3ds", "nes", "snes", "n64", "gamecube", "wii", "virtualboy",
        "pokemini"};
    // PlayStation is among them because its games are given the digital pad (the port device
    // is always a joypad), which has no sticks at all.
    static constexpr std::array<std::string_view, 12> DIGITAL = {
        "gb", "gbc", "gba", "nds", "nes", "snes", "genesis", "sms", "gg", "pico8", "virtualboy", "psx"};
    PadTraits traits;
    traits.nintendo_layout = std::find(NINTENDO.begin(), NINTENDO.end(), system) != NINTENDO.end();
    traits.digital_only = std::find(DIGITAL.begin(), DIGITAL.end(), system) != DIGITAL.end();
    std::lock_guard lock(g_traits_mutex);
    if (const auto it = g_traits.find(system); it != g_traits.end()) {
        traits.nintendo_layout = it->second.nintendo_layout.value_or(traits.nintendo_layout);
        traits.digital_only = it->second.digital_only.value_or(traits.digital_only);
    }
    return traits;
}

bool NintendoLayout(std::string_view system) {
    return PadTraitsOf(system).nintendo_layout;
}

ButtonMap DefaultButtons(std::string_view system, input::PadFamily family, bool by_label) {
    ButtonMap map = BY_POSITION;
    if (by_label && family == input::PadFamily::Xbox && NintendoLayout(system)) {
        map[0] = PadButton::East;  // B
        map[8] = PadButton::South; // A
        map[1] = PadButton::North; // Y
        map[9] = PadButton::West;  // X
    }
    return map;
}

ButtonMap LoadButtonsScoped(const store::Settings* settings, std::string_view system,
                            input::PadFamily family, bool by_label, const ButtonScope& scope) {
    ButtonMap map = DefaultButtons(system, family, by_label);
    if (!settings) {
        return map;
    }
    auto apply_scope = [&](const ButtonScope& s) {
        for (int button = 0; button < GAME_BUTTONS; ++button) {
            const std::string key = RemapKey(system, button, s);
            if (!settings->Has(key)) {
                continue;
            }
            const std::string name = settings->GetString(key);
            const PadButton source = PadButtonFromName(name);
            if (source != PadButton::Count || name == "none") {
                map[static_cast<std::size_t>(button)] = source;
            }
        }
    };
    apply_scope({});
    if (scope.port >= 0) {
        apply_scope({{}, scope.port});
    }
    if (!scope.pad_id.empty()) {
        apply_scope({scope.pad_id, -1});
    }
    return map;
}

ButtonMap LoadButtons(const store::Settings* settings, std::string_view system,
                      input::PadFamily family, bool by_label) {
    return LoadButtonsScoped(settings, system, family, by_label, {});
}

void SaveButtonScoped(store::Settings& settings, std::string_view system, int button, PadButton source,
                      const ButtonScope& scope) {
    if (button < 0 || button >= GAME_BUTTONS) {
        return;
    }
    settings.SetString(RemapKey(system, button, scope),
                       source == PadButton::Count ? "none" : PadButtonName(source));
}

void SaveButton(store::Settings& settings, std::string_view system, int button, PadButton source) {
    SaveButtonScoped(settings, system, button, source, {});
}

void ResetButtonsScoped(store::Settings& settings, std::string_view system, const ButtonScope& scope) {
    for (int button = 0; button < GAME_BUTTONS; ++button) {
        settings.Remove(RemapKey(system, button, scope));
    }
    settings.Remove(DeadzoneKey(system, scope));
    if (scope.pad_id.empty() && scope.port < 0) {
        for (int shortcut = 0; shortcut < SHORTCUTS; ++shortcut) {
            settings.Remove(ShortcutKey(system, shortcut));
        }
    }
}

void ResetButtons(store::Settings& settings, std::string_view system) {
    ResetButtonsScoped(settings, system, {});
}

bool HasRemapScoped(const store::Settings& settings, std::string_view system, const ButtonScope& scope) {
    for (int button = 0; button < GAME_BUTTONS; ++button) {
        if (settings.Has(RemapKey(system, button, scope))) {
            return true;
        }
    }
    if (settings.Has(DeadzoneKey(system, scope))) {
        return true;
    }
    if (scope.pad_id.empty() && scope.port < 0) {
        for (int shortcut = 0; shortcut < SHORTCUTS; ++shortcut) {
            if (settings.Has(ShortcutKey(system, shortcut))) {
                return true;
            }
        }
    }
    return false;
}

bool HasRemap(const store::Settings& settings, std::string_view system) {
    return HasRemapScoped(settings, system, {});
}

float LoadDeadzone(const store::Settings* settings, std::string_view system, const ButtonScope& scope) {
    if (!settings) {
        return DEFAULT_STICK_DEADZONE;
    }
    if (!scope.pad_id.empty()) {
        const std::string key = DeadzoneKey(system, {scope.pad_id, -1});
        if (settings->Has(key)) {
            return std::clamp(static_cast<float>(settings->GetNumber(key, DEFAULT_STICK_DEADZONE)), 0.0f, 0.45f);
        }
    }
    if (scope.port >= 0) {
        const std::string key = DeadzoneKey(system, {{}, scope.port});
        if (settings->Has(key)) {
            return std::clamp(static_cast<float>(settings->GetNumber(key, DEFAULT_STICK_DEADZONE)), 0.0f, 0.45f);
        }
    }
    const std::string key = DeadzoneKey(system, {});
    if (settings->Has(key)) {
        return std::clamp(static_cast<float>(settings->GetNumber(key, DEFAULT_STICK_DEADZONE)), 0.0f, 0.45f);
    }
    return DEFAULT_STICK_DEADZONE;
}

void SaveDeadzone(store::Settings& settings, std::string_view system, float deadzone, const ButtonScope& scope) {
    settings.SetNumber(DeadzoneKey(system, scope), std::clamp(deadzone, 0.0f, 0.45f));
}

const char* ShortcutName(Shortcut shortcut) {
    const auto index = static_cast<std::size_t>(shortcut);
    return index < SHORTCUT_NAMES.size() ? SHORTCUT_NAMES[index].data() : "";
}

ShortcutMap LoadShortcuts(const store::Settings* settings, std::string_view system) {
    ShortcutMap map;
    map.fill(PadButton::Count);
    if (!settings) {
        return map;
    }
    for (int shortcut = 0; shortcut < SHORTCUTS; ++shortcut) {
        const std::string key = ShortcutKey(system, shortcut);
        if (settings->Has(key)) {
            map[static_cast<std::size_t>(shortcut)] = PadButtonFromName(settings->GetString(key));
        }
    }
    return map;
}

void SaveShortcut(store::Settings& settings, std::string_view system, Shortcut shortcut, PadButton source) {
    const int index = static_cast<int>(shortcut);
    if (index < 0 || index >= SHORTCUTS) {
        return;
    }
    if (source == PadButton::Count) {
        settings.Remove(ShortcutKey(system, index));
    } else {
        settings.SetString(ShortcutKey(system, index), PadButtonName(source));
    }
}

RetroPad MapPad(const input::PadState& pad, std::string_view system, const ButtonMap& map, float deadzone) {
    RetroPad out;
    for (int button = 0; button < GAME_BUTTONS; ++button) {
        const PadButton source = map[static_cast<std::size_t>(button)];
        if (source == PadButton::Count) {
            continue;
        }
        const bool trigger = (source == PadButton::L2 && pad.lt > TRIGGER_PRESSED) ||
                             (source == PadButton::R2 && pad.rt > TRIGGER_PRESSED);
        if (pad.Down(source) || trigger) {
            out.buttons |= static_cast<std::uint16_t>(1u << button);
        }
    }
    // Consoles without a stick: the left stick is the D-pad too.
    if (PadTraitsOf(system).digital_only) {
        constexpr float PUSHED = 0.5f;
        out.buttons |= pad.lx < -PUSHED ? RETRO_LEFT : 0;
        out.buttons |= pad.lx > PUSHED ? RETRO_RIGHT : 0;
        out.buttons |= pad.ly < -PUSHED ? RETRO_UP : 0;
        out.buttons |= pad.ly > PUSHED ? RETRO_DOWN : 0;
    }
    out.lx = Axis(pad.lx, deadzone);
    out.ly = Axis(pad.ly, deadzone);
    out.rx = Axis(pad.rx, deadzone);
    out.ry = Axis(pad.ry, deadzone);
    return out;
}

RetroPad MapPad(const input::PadState& pad, std::string_view system, bool by_label) {
    return MapPad(pad, system, DefaultButtons(system, pad.family, by_label));
}

} // namespace den::player
