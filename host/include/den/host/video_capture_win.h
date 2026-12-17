// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

#include "den/base/result.h"
#include "den/streaming/types.h"

namespace den::host {

struct VideoStreamParams {
    int width = 1920;
    int height = 1080;
    int fps = 60;
    streaming::Codec codec = streaming::Codec::Hevc;
    int bitrate_kbps = 50000;
    int fec_percentage = 15;
    int packet_size = 1392;
    bool hdr = false;
    bool always_show_cursor_if_no_mouse = false;
    std::string target_gdi_device; // e.g., "\\.\DISPLAY4"
    std::string client_ip;
    std::uint16_t video_bind_port = 0; // 0 = auto bind near 47998/47968
};

struct VideoPipelineStats {
    double encoded_fps = 0.0;
    std::uint64_t frames_encoded = 0;
    std::uint64_t packets_sent = 0;
    std::string active_codec;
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

    Status ReservePort(std::uint16_t bind_port = 0, std::string_view client_ip = {});
    Status Start(const VideoStreamParams& params);
    void Stop();

    void RequestIdr();
    void NotifyMouseActivity();
    void SetTargetBitrateKbps(int kbps);
    void SetClientEndpoint(std::string_view ip, std::uint16_t port);

    std::uint16_t BoundPort() const {
        return bound_port_.load();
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
};

} // namespace den::host
