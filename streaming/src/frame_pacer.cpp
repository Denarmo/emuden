// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "den/streaming/frame_pacer.h"

#include <algorithm>

namespace den::streaming {

namespace {

double Ema(double current, double sample, double alpha) {
    return current <= 0.0 ? sample : (current * (1.0 - alpha) + sample * alpha);
}

} // namespace

FramePacer::FramePacer(FramePacingMode mode, int target_fps)
    : mode_(mode), target_fps_(std::max(30, target_fps)) {}

void FramePacer::SetMode(FramePacingMode mode) {
    mode_ = mode;
    // Immediately trim excess backlog if switching into WarpLowLatency.
    if (mode_ == FramePacingMode::WarpLowLatency) {
        while (queue_.size() > 1) {
            queue_.pop_front();
            ++frames_dropped_stale_;
        }
    }
}

void FramePacer::SetTargetFps(int fps) {
    target_fps_ = std::clamp(fps, 30, 240);
}

void FramePacer::Reset() {
    queue_.clear();
    avg_decode_ms_ = 0.0;
    avg_queue_ms_ = 0.0;
    avg_net_ms_ = 0.0;
    last_present_ms_ = -1.0;
    avg_present_interval_ms_ = 0.0;
    frames_enqueued_ = 0;
    frames_presented_ = 0;
    frames_dropped_stale_ = 0;
}

double FramePacer::FrameIntervalMs() const {
    return 1000.0 / static_cast<double>(std::max(30, target_fps_));
}

int FramePacer::PushDecoded(const DecodedFrameMeta& frame) {
    ++frames_enqueued_;
    avg_decode_ms_ = Ema(avg_decode_ms_, std::max(0.0, frame.decode_time_ms), 0.15);
    if (frame.capture_or_net_ms > 0.0) {
        avg_net_ms_ = Ema(avg_net_ms_, frame.capture_or_net_ms, 0.15);
    }

    int dropped = 0;
    std::size_t max_queue = 1;
    switch (mode_) {
    case FramePacingMode::WarpLowLatency:
        // Artemis Warp: never hold more than 1 latest frame; drop older frames immediately so
        // triple-buffer queue lag can never accumulate.
        max_queue = 1;
        break;
    case FramePacingMode::Balanced:
        // Keep up to 2 frames (1 active + 1 micro-smooth buffer).
        max_queue = 2;
        break;
    case FramePacingMode::Smooth:
        // Allow up to 3 frames to absorb Wi-Fi/WAN burstiness while pacing to VSync.
        max_queue = 3;
        break;
    }

    while (queue_.size() >= max_queue) {
        queue_.pop_front();
        ++frames_dropped_stale_;
        ++dropped;
    }
    queue_.push_back(frame);
    return dropped;
}

std::optional<DecodedFrameMeta> FramePacer::PopForPresent(double now_ms) {
    if (queue_.empty()) {
        return std::nullopt;
    }

    const double interval = FrameIntervalMs();

    if (mode_ == FramePacingMode::WarpLowLatency) {
        // If multiple frames somehow exist, always jump straight to the freshest one.
        while (queue_.size() > 1) {
            queue_.pop_front();
            ++frames_dropped_stale_;
        }
    } else if (mode_ == FramePacingMode::Balanced) {
        // Micro-smoothing: present immediately unless a previous frame was just shown less than
        // 50% of a frame interval ago AND we only have 1 frame queued.
        if (last_present_ms_ >= 0.0 && queue_.size() == 1 && (now_ms - last_present_ms_) < interval * 0.50) {
            return std::nullopt;
        }
    } else if (mode_ == FramePacingMode::Smooth) {
        // Adaptive VSync-aligned cadence: wait until ~90% of a frame interval has elapsed,
        // unless the queue has filled to 3 frames (catch-up to avoid unbounded lag).
        if (last_present_ms_ >= 0.0 && queue_.size() < 3 && (now_ms - last_present_ms_) < interval * 0.90) {
            return std::nullopt;
        }
    }

    DecodedFrameMeta chosen = queue_.front();
    queue_.pop_front();

    const double queue_ms = std::max(0.0, now_ms - chosen.enqueue_time_ms);
    avg_queue_ms_ = Ema(avg_queue_ms_, queue_ms, 0.20);
    if (last_present_ms_ >= 0.0 && now_ms > last_present_ms_) {
        avg_present_interval_ms_ = Ema(avg_present_interval_ms_, now_ms - last_present_ms_, 0.15);
    }
    last_present_ms_ = now_ms;
    ++frames_presented_;
    return chosen;
}

double FramePacer::NextPresentDelayMs(double now_ms) const {
    if (queue_.empty()) {
        return 0.0;
    }
    if (mode_ == FramePacingMode::WarpLowLatency || last_present_ms_ < 0.0) {
        return 0.0;
    }
    const double interval = FrameIntervalMs();
    const double elapsed = now_ms - last_present_ms_;
    if (mode_ == FramePacingMode::Balanced) {
        if (queue_.size() > 1) {
            return 0.0;
        }
        return std::max(0.0, interval * 0.50 - elapsed);
    }
    if (queue_.size() >= 3) {
        return 0.0;
    }
    return std::max(0.0, interval * 0.90 - elapsed);
}

PacerStats FramePacer::Stats() const {
    PacerStats stats;
    stats.mode = mode_;
    stats.avg_decode_ms = avg_decode_ms_;
    stats.avg_queue_ms = avg_queue_ms_;
    stats.estimated_net_to_glass_ms = avg_net_ms_ + avg_decode_ms_ + avg_queue_ms_;
    stats.presented_fps = avg_present_interval_ms_ > 0.1 ? (1000.0 / avg_present_interval_ms_) : 0.0;
    stats.frames_enqueued = frames_enqueued_;
    stats.frames_presented = frames_presented_;
    stats.frames_dropped_stale = frames_dropped_stale_;
    stats.queue_depth = queue_.size();
    return stats;
}

} // namespace den::streaming
