// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Pre-stream active network quality probing, automatic optimal profile selection,
// and mid-stream GCC/AIMD congestion control for Artemis PC Streaming.

#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "den/streaming/types.h"

namespace den::streaming {

struct NetworkMetrics {
    double min_rtt_ms = 0.0;
    double avg_rtt_ms = 0.0;
    double p95_rtt_ms = 0.0;
    double jitter_ms = 0.0;
    double packet_loss_pct = 0.0;
    double estimated_mbps = 0.0;
    int samples_sent = 0;
    int samples_received = 0;
    bool is_lan = false;
    bool probe_succeeded = false;
};

struct ProbeConfig {
    std::string host_address;
    std::uint16_t port = 47989;
    int probe_count = 6;
    int timeout_ms = 1200;
};

/// Returns true if an IPv4 address string belongs to RFC 1918 / loopback / link-local LAN space.
bool IsPrivateLanAddress(const std::string& address);

/// Pure calculation of RTT/jitter/loss/throughput metrics from collected RTT samples (ms; <0 = lost).
NetworkMetrics ComputeMetricsFromSamples(const std::vector<double>& rtt_samples_ms,
                                         std::size_t bytes_per_sample,
                                         double total_elapsed_s,
                                         bool is_lan);

/// Active pre-stream probe against a Moonlight/Apollo/Sunshine host (run on a worker thread / Job).
NetworkMetrics ProbeHostNetwork(const ProbeConfig& config);

/// Maps measured network metrics to a discrete quality tier.
NetworkTier ClassifyNetworkTier(const NetworkMetrics& metrics, bool metered = false);

/// Selects the optimal initial streaming profile given measured network quality, client capabilities,
/// and user preferences. When `settings.auto_quality` is true, automatically chooses the best
/// `(codec, resolution, fps, bitrate, fec_percentage, frame_pacing, hdr)` for the link.
ResolvedStreamProfile SelectOptimalProfile(const NetworkMetrics& metrics,
                                           const ClientCapabilities& caps,
                                           const StreamSettings& settings);

/// Live telemetry sample fed to the mid-stream congestion controller every ~500 ms.
struct StreamTelemetry {
    double timestamp_s = 0.0;
    double rtt_ms = 0.0;
    double jitter_ms = 0.0;
    double packet_loss_pct = 0.0;
    double decode_ms = 0.0;
    double received_kbps = 0.0;
    int dropped_frames = 0;
    int unrecoverable_frames = 0;
    double stall_ms = 0.0;
};

struct AdaptationDecision {
    int target_bitrate_kbps = 0;
    int target_fec_percentage = 15;
    FramePacingMode recommended_pacing = FramePacingMode::WarpLowLatency;
    bool request_idr = false;
    bool bitrate_changed = false;
    bool congested = false;
    std::string reason;
};

/// GCC / AIMD-style mid-stream congestion controller.
/// - Smoothly ramps bitrate up on clean links toward `max_bitrate_kbps`.
/// - Cuts bitrate immediately and boosts FEC parity on loss or RTT-gradient spikes.
/// - Protects against decoder queue buildup and requests IDR keyframes on stalls (with cooldown).
class AdaptiveBitrateController {
public:
    AdaptiveBitrateController() = default;
    explicit AdaptiveBitrateController(const ResolvedStreamProfile& initial_profile, bool enabled = true);

    void Reset(const ResolvedStreamProfile& profile, bool enabled);
    void SetEnabled(bool enabled) {
        enabled_ = enabled;
    }
    bool Enabled() const {
        return enabled_;
    }

    /// Evaluates one telemetry window (typically every 500 ms).
    AdaptationDecision Update(const StreamTelemetry& telemetry);

    int CurrentBitrateKbps() const {
        return current_bitrate_kbps_;
    }
    int CurrentFecPercentage() const {
        return current_fec_pct_;
    }
    double BaselineRttMs() const {
        return baseline_rtt_ms_;
    }
    int TargetFps() const {
        return target_fps_;
    }

    static constexpr double WINDOW_SECONDS = 0.5;
    static constexpr double IDR_COOLDOWN_SECONDS = 0.75;

private:
    bool enabled_ = true;
    int current_bitrate_kbps_ = 25000;
    int min_bitrate_kbps_ = 4000;
    int max_bitrate_kbps_ = 60000;
    int base_fec_pct_ = 15;
    int current_fec_pct_ = 15;
    int target_fps_ = 60;
    FramePacingMode base_pacing_ = FramePacingMode::WarpLowLatency;
    FramePacingMode current_pacing_ = FramePacingMode::WarpLowLatency;

    double baseline_rtt_ms_ = 0.0;
    double prev_rtt_ms_ = 0.0;
    double last_update_s_ = -1.0;
    double last_idr_s_ = -10.0;
    int clean_windows_ = 0;
    int congested_windows_ = 0;
};

} // namespace den::streaming
