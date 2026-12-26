// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "stream_hud.h"

#include <algorithm>
#include <cmath>

namespace den::app {

namespace {

float SanitizeMs(float value) {
    if (!std::isfinite(value) || value < 0.0f) {
        return 0.0f;
    }
    return value;
}

} // namespace

void StreamHudHistory::Reset() {
    frame_ms_.fill(0.0f);
    n2g_ms_.fill(0.0f);
    head_ = 0;
    count_ = 0;
    ceiling_tier_ = 0;
    last_sample_s_ = 0.0;
    has_sample_ = false;
}

void StreamHudHistory::Push(float frame_ms, float n2g_ms) {
    frame_ms_[head_] = frame_ms;
    n2g_ms_[head_] = n2g_ms;
    head_ = (head_ + 1) % kSamples;
    if (count_ < kSamples) {
        ++count_;
    }
}

void StreamHudHistory::UpdateCeiling() {
    if (count_ == 0) {
        ceiling_tier_ = 0;
        return;
    }
    float peak = 0.0f;
    for (std::size_t i = 0; i < count_; ++i) {
        peak = std::max(peak, FrameMsAt(i));
        peak = std::max(peak, N2gMsAt(i));
    }
    while (ceiling_tier_ + 1 < kCeilingsMs.size() && peak > kCeilingsMs[ceiling_tier_] * 0.90f) {
        ++ceiling_tier_;
    }
    while (ceiling_tier_ > 0 && peak < kCeilingsMs[ceiling_tier_ - 1] * 0.55f) {
        --ceiling_tier_;
    }
}

void StreamHudHistory::Sample(double now_s, float frame_ms, float n2g_ms) {
    const float clean_frame = SanitizeMs(frame_ms);
    const float clean_n2g = SanitizeMs(n2g_ms);
    if (!std::isfinite(now_s)) {
        return;
    }
    if (!has_sample_) {
        has_sample_ = true;
        last_sample_s_ = now_s;
        Push(clean_frame, clean_n2g);
        UpdateCeiling();
        return;
    }
    if (now_s < last_sample_s_) {
        last_sample_s_ = now_s;
        return;
    }
    const double elapsed = now_s - last_sample_s_;
    constexpr double kEps = 1e-9;
    if (elapsed + kEps < kSampleIntervalSec) {
        return;
    }
    const int steps = std::min(4, static_cast<int>((elapsed + kEps) / kSampleIntervalSec));
    for (int i = 0; i < steps; ++i) {
        Push(clean_frame, clean_n2g);
    }
    if (elapsed + kEps >= kSampleIntervalSec * 4.0) {
        last_sample_s_ = now_s;
    } else {
        last_sample_s_ += static_cast<double>(steps) * kSampleIntervalSec;
    }
    UpdateCeiling();
}

float StreamHudHistory::FrameMsAt(std::size_t index) const {
    if (index >= count_) {
        return 0.0f;
    }
    const std::size_t slot = (head_ + kSamples - count_ + index) % kSamples;
    return frame_ms_[slot];
}

float StreamHudHistory::N2gMsAt(std::size_t index) const {
    if (index >= count_) {
        return 0.0f;
    }
    const std::size_t slot = (head_ + kSamples - count_ + index) % kSamples;
    return n2g_ms_[slot];
}

float ComputeLockedHudWidth(float line1_tpl_w,
                            float line2_tpl_w,
                            float max_avail_w,
                            float padding_x) {
    const float content_w = std::max(line1_tpl_w, line2_tpl_w) + padding_x;
    const float desired = std::max(320.0f, content_w);
    if (max_avail_w > 0.0f) {
        return std::min(desired, max_avail_w);
    }
    return desired;
}

float HudGraphY(float value_ms, float ceiling_ms, float plot_top, float plot_bottom) {
    if (!std::isfinite(ceiling_ms) || ceiling_ms <= 0.0f) {
        return plot_bottom;
    }
    const float clean = SanitizeMs(value_ms);
    const float frac = std::clamp(clean / ceiling_ms, 0.0f, 1.0f);
    return plot_bottom - frac * (plot_bottom - plot_top);
}

} // namespace den::app
