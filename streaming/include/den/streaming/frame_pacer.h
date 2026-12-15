// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Artemis Warp-inspired ultra-low-latency frame pacer.
// Supports WarpLowLatency (immediate decode-to-present with stale-frame drop),
// Balanced (1-frame micro-smoothing), and Smooth (adaptive VSync-aligned cadence),
// while tracking live HUD latency metrics (decode ms, queue depth, net-to-glass ms).

#pragma once

#include <cstdint>
#include <deque>
#include <optional>

#include "den/streaming/types.h"

namespace den::streaming {

struct DecodedFrameMeta {
    std::uint32_t frame_index = 0;
    double capture_or_net_ms = 0.0; // host-to-client transport latency sample (ms)
    double enqueue_time_ms = 0.0;   // local monotonic timestamp when decoded (ms)
    double decode_time_ms = 0.0;    // hardware/software decoder time (ms)
    bool is_idr = false;
};

struct PacerStats {
    FramePacingMode mode = FramePacingMode::WarpLowLatency;
    double avg_decode_ms = 0.0;
    double avg_queue_ms = 0.0;
    double estimated_net_to_glass_ms = 0.0;
    double presented_fps = 0.0;
    std::uint64_t frames_enqueued = 0;
    std::uint64_t frames_presented = 0;
    std::uint64_t frames_dropped_stale = 0;
    std::size_t queue_depth = 0;
};

class FramePacer {
public:
    FramePacer(FramePacingMode mode = FramePacingMode::WarpLowLatency, int target_fps = 60);

    void SetMode(FramePacingMode mode);
    void SetTargetFps(int fps);
    void Reset();

    /// Pushes a newly decoded frame into the presentation queue.
    /// In WarpLowLatency mode, immediately evicts any older queued frames so latency stays sub-frame.
    /// Returns the number of stale frames dropped by this push.
    int PushDecoded(const DecodedFrameMeta& frame);

    /// Asks the pacer whether a frame should be presented at `now_ms`.
    /// Returns the frame to present, or nullopt if Smooth/Balanced mode is waiting for cadence.
    std::optional<DecodedFrameMeta> PopForPresent(double now_ms);

    /// Recommended wait in ms before the next presentation check (0 = present immediately).
    double NextPresentDelayMs(double now_ms) const;

    PacerStats Stats() const;

private:
    double FrameIntervalMs() const;

    FramePacingMode mode_ = FramePacingMode::WarpLowLatency;
    int target_fps_ = 60;
    std::deque<DecodedFrameMeta> queue_;

    double avg_decode_ms_ = 0.0;
    double avg_queue_ms_ = 0.0;
    double avg_net_ms_ = 0.0;
    double last_present_ms_ = -1.0;
    double avg_present_interval_ms_ = 0.0;
    std::uint64_t frames_enqueued_ = 0;
    std::uint64_t frames_presented_ = 0;
    std::uint64_t frames_dropped_stale_ = 0;
};

} // namespace den::streaming
