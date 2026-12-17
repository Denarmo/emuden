// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

#include "den/base/result.h"

namespace den::host {

struct AudioStreamParams {
    int channels = 2;
    int bitrate_bps = 160000;
    std::uint16_t audio_bind_port = 0; // 0 = auto bind near 48000/47966
    std::string client_ip;
};

/// WASAPI loopback 48 kHz capture -> 5ms Opus encoder -> RTP PT=97 UDP sender.
class AudioCapturePipeline {
public:
    AudioCapturePipeline();
    ~AudioCapturePipeline();

    AudioCapturePipeline(const AudioCapturePipeline&) = delete;
    AudioCapturePipeline& operator=(const AudioCapturePipeline&) = delete;

    Status ReservePort(std::uint16_t bind_port = 0, std::string_view client_ip = {});
    Status Start(const AudioStreamParams& params);
    void Stop();
    void SetClientEndpoint(std::string_view ip, std::uint16_t port);

    std::uint16_t BoundPort() const {
        return bound_port_.load();
    }
    bool Running() const {
        return running_.load();
    }

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::atomic<bool> running_{false};
    std::atomic<std::uint16_t> bound_port_{0};
};

} // namespace den::host
