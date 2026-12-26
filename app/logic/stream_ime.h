// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// UTF-8 diffing and smooth viewport panning helpers for remote PC stream soft keyboard entry.

#pragma once

#include <string>
#include <string_view>

namespace den::app {

struct RemoteTextDiff {
    int backspaces = 0;
    std::string insert_utf8;
};

/// Computes a UTF-8 code-point-safe diff between `prev_utf8` and `next_utf8`:
/// number of code points to erase with Backspace plus the new UTF-8 suffix to insert.
RemoteTextDiff ComputeRemoteTextDiff(std::string_view prev_utf8, std::string_view next_utf8);

struct ViewportPanParams {
    float area_y = 0.0f;
    float area_h = 0.0f;
    float video_y = 0.0f;
    float video_h = 0.0f;
    float covered_share = 0.0f;
    float field_top_norm = 0.5f;
    float field_bottom_norm = 0.55f;
};

/// Computes the negative Y offset (upward shift) needed to keep the active text field above
/// the soft keyboard while preserving top margin and never panning past the bottom of the video.
float ComputeKeyboardVideoPanY(const ViewportPanParams& p);

/// Smoothly advances `current_y` toward `target_y` using exponential damping.
float StepViewportPanY(float current_y, float target_y, float dt_seconds);

} // namespace den::app
