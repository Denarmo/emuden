// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>

#include "den/base/result.h"
#include "den/streaming/types.h"

namespace den::host {

/// Token-bucket frame rate pacer that absorbs jitter and short bursts without dropping valid
/// frames while capping sustained capture rates at `target_fps`.
class CaptureRatePacer {
public:
    void Reset(int target_fps, std::uint64_t now_us) {
        fps_ = std::max(30, target_fps);
        tokens_ = kBurstCapacity;
        last_us_ = now_us;
        initialized_ = true;
    }

    bool TryConsume(std::uint64_t now_us) {
        Refill(now_us);
        if (tokens_ + 1e-9 < 1.0) {
            return false;
        }
        tokens_ = std::max(0.0, tokens_ - 1.0);
        return true;
    }

    std::uint32_t WaitMsUntilReady(std::uint64_t now_us) const {
        const double cur = PeekTokens(now_us);
        if (cur + 1e-9 >= 1.0) {
            return 0u;
        }
        const double frame_us = 1000000.0 / static_cast<double>(std::max(30, fps_));
        const double need_us = (1.0 - cur) * frame_us;
        const std::uint32_t ms = static_cast<std::uint32_t>((need_us + 999.0) / 1000.0);
        const std::uint32_t frame_ms =
            std::max<std::uint32_t>(1u, static_cast<std::uint32_t>((frame_us + 999.0) / 1000.0));
        return std::clamp<std::uint32_t>(ms, 1u, frame_ms);
    }

private:
    static constexpr double kBurstCapacity = 2.0;

    double PeekTokens(std::uint64_t now_us) const {
        if (!initialized_ || now_us <= last_us_) {
            return tokens_;
        }
        const double dt_s = static_cast<double>(now_us - last_us_) / 1000000.0;
        return std::min(kBurstCapacity, tokens_ + dt_s * static_cast<double>(std::max(30, fps_)));
    }

    void Refill(std::uint64_t now_us) {
        if (!initialized_) {
            Reset(fps_, now_us);
            return;
        }
        if (now_us > last_us_) {
            tokens_ = PeekTokens(now_us);
            last_us_ = now_us;
        }
    }

    int fps_ = 60;
    double tokens_ = kBurstCapacity;
    std::uint64_t last_us_ = 0;
    bool initialized_ = false;
};

struct VideoStreamParams {
    int width = 1920;
    int height = 1080;
    int fps = 60;
    streaming::Codec codec = streaming::Codec::Hevc;
    int bitrate_kbps = 50000;
    int quality_vs_speed = 65;
    int fec_percentage = 15;
    int packet_size = 1392;
    bool hdr = false;
    bool always_show_cursor_if_no_mouse = false;
    std::string target_gdi_device; // e.g., "\\.\DISPLAY4"
    std::string client_ip;
    std::uint16_t video_bind_port = 0; // 0 = auto bind near 47998/47968
    /// Optional callback invoked before recreating D3D11/DXGI on a fresh capture thread (e.g.
    /// after Windows sign-in). Returns the preferred GDI device name, or empty for primary.
    std::function<std::string()> on_capture_recovery;
    /// Optional callback invoked when the captured monitor's desktop coordinates change.
    std::function<void(int left, int top, int right, int bottom)> on_capture_rect_changed;
};

struct CaptureRecoveryCheck {
    bool set_desktop_ok = true;
    bool factory_is_current = true;
    int consecutive_dupl_failures = 0;
    std::uint32_t last_acquire_hr = 0;
};

/// Returns true when DXGI recovery must recycle onto a brand-new capture thread and D3D11 device.
bool ShouldRecycleCaptureSession(const CaptureRecoveryCheck& c);

struct CursorVisibilityInput {
    bool has_dxgi_pointer = false;
    bool dxgi_pointer_visible = false;
    bool dxgi_has_shape = false;
    bool dxgi_shape_has_opaque = false;
    bool ci_ok = false;
    bool win32_showing = false;
    bool win32_suppressed = false;
    bool has_hcursor = false;
    bool secure_or_nondefault_desktop = false;
    bool foreground_fullscreen_or_clipped = false;
    bool no_hw_mouse = false;
    bool always_show_if_no_mouse = false;
    bool has_recent_mouse_activity = false;
    bool on_output = true;
    bool hide_cursor = false;
};

struct CursorVisibilityResult {
    bool visible = false;
    bool use_dxgi_shape = false;
    bool allow_fallback_arrow = false;
};

/// Evaluates whether the streamed host cursor should be composited and whether DXGI's cached
/// pointer shape vs. Win32/fallback arrow should be used, ensuring games can still hide their
/// in-game cursor while UAC overlays, returning to desktop, or switching to trackpad restores it.
CursorVisibilityResult EvaluateHostCursorVisibility(const CursorVisibilityInput& in);

/// Returns true if a BGRA8888 cursor buffer contains at least one non-zero alpha pixel.
bool CursorBgraHasVisiblePixels(std::span<const std::uint8_t> bgra);

struct ObservedCursorSnapshot {
    std::uint64_t updated_ms = 0;
    int x = 0;
    int y = 0;
    bool pos_valid = false;
    bool non_default_desktop = false;
    bool ci_ok = false;
    bool win32_showing = false;
    bool has_hcursor = false;
};

struct VideoPipelineStats {
    double encoded_fps = 0.0;
    double unique_fps = 0.0;
    std::uint64_t frames_encoded = 0;
    std::uint64_t unique_frames_captured = 0;
    std::uint64_t duplicate_frames_encoded = 0;
    std::uint64_t accumulated_frames_dropped = 0;
    std::uint64_t sender_queue_dropped = 0;
    std::uint64_t too_soon_dropped = 0;
    std::uint64_t encode_overwritten_dropped = 0;
    std::uint64_t encode_slot_busy_dropped = 0;
    std::uint64_t encode_failed = 0;
    double avg_capture_ms = 0.0;
    double avg_encode_ms = 0.0;
    int last_nvenc_status = 0;
    std::uint64_t packets_sent = 0;
    std::string active_codec;
    std::string encoder_backend;
    bool client_ping_received = false;
    bool uses_d3d_input = false;
    int bitrate_kbps = 0;
    int fec_percentage = 0;
    std::string capture_gdi;
    bool cursor_visible = false;
    int cursor_x = 0;
    int cursor_y = 0;
    std::string last_error;
};

/// Pure-GPU DXGI Desktop Duplication -> D3D11 VideoProcessor BGRA-to-NV12 -> HW Media Foundation
/// Encoder -> Moonlight/Apollo RTP + nanors GF(256) FEC UDP sender.
class VideoCapturePipeline {
public:
    VideoCapturePipeline();
    ~VideoCapturePipeline();

    VideoCapturePipeline(const VideoCapturePipeline&) = delete;
    VideoCapturePipeline& operator=(const VideoCapturePipeline&) = delete;

    Status ReservePort(std::uint16_t bind_port = 0, std::string_view client_ip = {}, bool probe_stun = false);
    Status Start(const VideoStreamParams& params);
    void Stop();

    void RequestIdr();
    void NotifyMouseActivity();
    void SetCursorHidden(bool hidden);
    void UpdateObservedInputCursor(const ObservedCursorSnapshot& obs);
    void SetTargetBitrateKbps(int kbps);
    void SetClientEndpoint(std::string_view ip, std::uint16_t port);

    std::uint16_t BoundPort() const {
        return bound_port_.load();
    }
    std::string ExternalIp() const;
    std::uint16_t ExternalPort() const {
        return external_port_.load();
    }
    bool Running() const {
        return running_.load();
    }
    VideoPipelineStats Stats() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::atomic<bool> running_{false};
    std::atomic<std::uint16_t> bound_port_{0};
    std::atomic<std::uint16_t> external_port_{0};
};

} // namespace den::host
