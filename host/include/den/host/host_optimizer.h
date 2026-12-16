// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <string>

#include "den/host/host_config.h"
#include "den/streaming/types.h"

namespace den::host {

struct HostHardwareProbe {
    std::string gpu_name = "Unknown GPU";
    std::uint64_t gpu_vram_mb = 0;
    bool hw_av1 = false;
    bool hw_hevc = false;
    bool hw_h264 = false;
    std::uint64_t link_speed_mbps = 1000;
    bool is_ethernet = true;
    bool virtual_display_ready = false;
    std::string virtual_display_driver;
};

struct HostOptimalProfile {
    streaming::Codec preferred_codec = streaming::Codec::H264;
    int max_bitrate_kbps = 50000;
    int max_fps = 60;
    int b_frames = 0;
    bool low_latency_mode = true;
    bool intra_refresh = true;
    int quality_vs_speed = 70; // 0..100
    double vbv_multiplier = 1.1;
    int fec_percentage = 15;
    bool enable_virtual_display = true;
    std::string summary;
};

/// Probes DXGI GPU, Media Foundation HW encoders, NIC link speed, and virtual display driver.
HostHardwareProbe ProbeHostHardware();

/// Computes the lowest-latency, highest-visual-quality streaming host profile for `probe`.
HostOptimalProfile ComputeOptimalHostProfile(const HostHardwareProbe& probe);

/// Applies the optimal hardware/network settings into `cfg` when `cfg.auto_optimize` is true.
void ApplyOptimalSettingsToConfig(const HostHardwareProbe& probe,
                                  const HostOptimalProfile& optimal,
                                  HostConfig& cfg);

} // namespace den::host
