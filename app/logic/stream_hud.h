// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Fixed-cadence history, hysteresis scaling, and locked sizing helpers for the PC streaming
// Performance HUD line graph.

#pragma once

#include <array>
#include <cstddef>

namespace den::app {

class StreamHudHistory {
public:
    static constexpr std::size_t kSamples = 120;
    static constexpr double kSampleIntervalSec = 0.05;
    static constexpr std::array<float, 4> kCeilingsMs = {33.3f, 50.0f, 100.0f, 200.0f};

    void Reset();
    /// Samples frame time and net-to-glass latency at a fixed 50 ms cadence (catching up at most
    /// 4 steps per call) and updates the Y-axis ceiling with hysteresis.
    void Sample(double now_s, float frame_ms, float n2g_ms);

    std::size_t Count() const {
        return count_;
    }
    /// Oldest sample is index 0; newest sample is Count() - 1.
    float FrameMsAt(std::size_t index) const;
    float N2gMsAt(std::size_t index) const;
    float CeilingMs() const {
        return kCeilingsMs[ceiling_tier_];
    }

private:
    void Push(float frame_ms, float n2g_ms);
    void UpdateCeiling();

    std::array<float, kSamples> frame_ms_{};
    std::array<float, kSamples> n2g_ms_{};
    std::size_t head_ = 0;
    std::size_t count_ = 0;
    std::size_t ceiling_tier_ = 0;
    double last_sample_s_ = 0.0;
    bool has_sample_ = false;
};

/// Computes a stable HUD card width from worst-case template text widths, with a 320 px floor
/// clamped to `max_avail_w` when positive.
float ComputeLockedHudWidth(float line1_tpl_w,
                            float line2_tpl_w,
                            float max_avail_w,
                            float padding_x = 24.0f);

/// Maps a latency/frame-time value in ms into [plot_top, plot_bottom], clamping to [0, ceiling_ms].
float HudGraphY(float value_ms, float ceiling_ms, float plot_top, float plot_bottom);

} // namespace den::app
