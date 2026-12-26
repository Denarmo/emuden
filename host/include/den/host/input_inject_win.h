// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "den/host/video_capture_win.h"
#include "den/streaming/moonlight_protocol.h"

namespace den::host {

struct ScreenRect {
    int left = 0;
    int top = 0;
    int right = 0;
    int bottom = 0;
};

struct NormalizedRect {
    float left = 0.0f;
    float top = 0.0f;
    float right = 0.0f;
    float bottom = 0.0f;
};

struct UiaFocusProps {
    long control_type = 0;
    bool is_enabled = false;
    bool is_password = false;
    bool has_value_pattern = false;
    bool value_is_readonly = false;
    bool has_text_edit_pattern = false;
    bool has_text_pattern = false;
    bool has_caret = false;
    std::string class_name;
    std::string aria_role;
};

struct SynthesizedKeyEvent {
    std::uint16_t vk = 0;
    std::uint16_t scan = 0;
    bool key_up = false;
    bool unicode = false;
};

void AppendSynthesizedKeyEventsForChar(wchar_t ch,
                                       short vk_scan_result,
                                       std::uint16_t key_scan,
                                       std::uint16_t shift_scan,
                                       std::vector<SynthesizedKeyEvent>& out);

bool IsEditableTextFocus(const UiaFocusProps& props);
bool PointInScreenRectWithMargin(int x, int y, const ScreenRect& rect, int margin_px = 12);
bool TouchHitsEditableArea(int tap_x,
                           int tap_y,
                           bool have_elem_rect,
                           const ScreenRect& elem_rect,
                           bool has_uia_caret_rect,
                           const ScreenRect& uia_caret_rect,
                           bool has_win32_caret_rect,
                           const ScreenRect& win32_caret_rect,
                           int margin_px = 12);
std::pair<int, int> MapNormalizedToScreen(float norm_x, float norm_y, const ScreenRect& monitor);
NormalizedRect NormalizeScreenRectToMonitor(const ScreenRect& rect,
                                            const ScreenRect& monitor,
                                            int fallback_tap_x,
                                            int fallback_tap_y);

using RumbleCallback = std::function<void(std::uint16_t controller, std::uint16_t low_freq, std::uint16_t high_freq)>;
using TextInputStateCallback = std::function<void(const streaming::TextInputFocusEvent&)>;

/// Decodes Moonlight/Artemis ENet `0x0206` input packets and injects them on Windows via
/// native multi-touch (`InjectTouchInput`), `SendInput` (mouse, keyboard, UTF-8 text), and
/// dynamically loaded `ViGEmClient.dll` Xbox 360 pads.
class WinInputInjector {
public:
    explicit WinInputInjector(RumbleCallback on_rumble = {},
                              TextInputStateCallback on_text_input = {});
    ~WinInputInjector();

    WinInputInjector(const WinInputInjector&) = delete;
    WinInputInjector& operator=(const WinInputInjector&) = delete;

    void Initialize();
    void Shutdown();

    /// Sets the virtual desktop monitor rectangle used to map normalized direct-touch coordinates
    /// and text-field bounds. Empty rect falls back to the primary monitor.
    void SetCaptureMonitorRect(const ScreenRect& rect);

    /// Injects one decoded Moonlight/Artemis binary input packet (4-byte LE size prefix + payload).
    void InjectInputPacket(std::span<const std::uint8_t> packet);

    /// Returns true while at least one native touch contact is currently held down.
    bool HasActiveTouches() const;

    /// Re-injects held native touch contacts periodically so Windows preserves long presses.
    void MaintainActiveTouches();

    /// Returns the most recent cursor state sampled on the active input desktop (including UAC).
    ObservedCursorSnapshot LatestObservedCursor() const;

    /// Syncs to the active input desktop and nudges DWM on secure desktops (e.g. lock/PIN screen).
    void WakeActiveDesktop();

    bool HasViGEm() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace den::host
