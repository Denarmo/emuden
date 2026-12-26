// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "stream_ime.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace den::app {

namespace {

bool IsUtf8Continuation(unsigned char c) {
    return (c & 0xC0u) == 0x80u;
}

int CountUtf8CodePoints(std::string_view s) {
    int count = 0;
    for (unsigned char c : s) {
        if (!IsUtf8Continuation(c)) {
            ++count;
        }
    }
    return count;
}

} // namespace

RemoteTextDiff ComputeRemoteTextDiff(std::string_view prev_utf8, std::string_view next_utf8) {
    const std::size_t min_len = std::min(prev_utf8.size(), next_utf8.size());
    std::size_t common = 0;
    while (common < min_len && prev_utf8[common] == next_utf8[common]) {
        ++common;
    }
    // Back up to the start of the UTF-8 code point so multi-byte sequences never split.
    while (common > 0 && common < prev_utf8.size() &&
           IsUtf8Continuation(static_cast<unsigned char>(prev_utf8[common]))) {
        --common;
    }
    while (common > 0 && common < next_utf8.size() &&
           IsUtf8Continuation(static_cast<unsigned char>(next_utf8[common]))) {
        --common;
    }
    RemoteTextDiff diff;
    diff.backspaces = CountUtf8CodePoints(prev_utf8.substr(common));
    diff.insert_utf8 = std::string(next_utf8.substr(common));
    return diff;
}

float ComputeKeyboardVideoPanY(const ViewportPanParams& p) {
    if (!std::isfinite(p.covered_share) || p.covered_share <= 0.01f ||
        p.area_h <= 1.0f || p.video_h <= 1.0f) {
        return 0.0f;
    }
    const float clamped_cover = std::clamp(p.covered_share, 0.0f, 0.85f);
    const float kb_top_y = (p.area_y + p.area_h) - clamped_cover * p.area_h;
    const float margin = std::clamp(p.area_h * 0.04f, 12.0f, 28.0f);
    const float visible_bottom = kb_top_y - margin;

    const float top_n = std::clamp(p.field_top_norm, 0.0f, 1.0f);
    const float bot_n = std::clamp(std::max(top_n, p.field_bottom_norm), 0.0f, 1.0f);
    const float field_top_y = p.video_y + top_n * p.video_h;
    const float field_bottom_y = p.video_y + bot_n * p.video_h;

    if (field_bottom_y <= visible_bottom) {
        return 0.0f;
    }
    const float needed_up = field_bottom_y - visible_bottom;
    const float keep_top_max = std::max(0.0f, field_top_y - (p.area_y + margin));
    const float max_video_up = std::max(0.0f, (p.video_y + p.video_h) - visible_bottom);
    return -std::min({needed_up, keep_top_max, max_video_up});
}

float StepViewportPanY(float current_y, float target_y, float dt_seconds) {
    if (!std::isfinite(current_y) || !std::isfinite(target_y)) {
        return 0.0f;
    }
    if (std::fabs(target_y - current_y) < 0.5f) {
        return target_y;
    }
    const float dt = std::clamp(std::isfinite(dt_seconds) ? dt_seconds : 0.016f, 0.0f, 0.1f);
    const float alpha = 1.0f - std::exp(-18.0f * dt);
    const float next = current_y + (target_y - current_y) * alpha;
    return std::fabs(target_y - next) < 0.5f ? target_y : next;
}

} // namespace den::app
