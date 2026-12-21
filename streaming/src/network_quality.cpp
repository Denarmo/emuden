// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "den/streaming/network_quality.h"

#include <algorithm>
#include <cmath>
#include <format>
#include <numeric>

#include "den/platform/net.h"
#include "den/platform/pal.h"

namespace den::streaming {

namespace {

struct ResolutionSpec {
    int width;
    int height;
};

ResolutionSpec ParseResolutionChoice(std::string_view choice, const ClientCapabilities& caps) {
    const int native_w = std::max(640, caps.display_width);
    const int native_h = std::max(360, caps.display_height);
    if (choice == "native") {
        return {native_w, native_h};
    }
    if (choice == "2160p") {
        return {3840, 2160};
    }
    if (choice == "1440p") {
        return {2560, 1440};
    }
    if (choice == "1080p") {
        return {1920, 1080};
    }
    if (choice == "720p") {
        return {1280, 720};
    }
    if (choice == "540p") {
        return {960, 540};
    }
    if (choice == "480p") {
        return {854, 480};
    }
    return {native_w, native_h};
}

int ParseFpsChoice(std::string_view choice, int fallback) {
    if (choice == "120") {
        return 120;
    }
    if (choice == "90") {
        return 90;
    }
    if (choice == "60") {
        return 60;
    }
    if (choice == "30") {
        return 30;
    }
    return fallback;
}

Codec PickBestCodec(Codec requested, const ClientCapabilities& caps, NetworkTier tier) {
    if (requested != Codec::Auto) {
        return requested;
    }
    // Modern codecs give ~30-45% better quality-per-bit than H.264; on constrained links
    // AV1/HEVC dramatically cuts macroblocking.
    if (caps.supports_av1 && tier != NetworkTier::Cellular) {
        return Codec::Av1;
    }
    if (caps.supports_hevc) {
        return Codec::Hevc;
    }
    if (caps.supports_av1) {
        return Codec::Av1;
    }
    return Codec::H264;
}

double CodecEfficiencyFactor(Codec codec) {
    // Low-latency 0 B-frame HW encoders gain less compression efficiency than offline encodes;
    // avoid cutting bitrate too aggressively or fine text and foliage soften.
    switch (codec) {
    case Codec::Av1:
        return 0.90;
    case Codec::Hevc:
        return 0.95;
    case Codec::H264:
    case Codec::Auto:
        return 1.0;
    case Codec::DenWave:
        return 1.15;
    }
    return 1.0;
}

int SnapBitrate(int kbps, int min_kbps, int max_kbps) {
    const int clamped = std::clamp(kbps, min_kbps, max_kbps);
    return ((clamped + 250) / 500) * 500;
}

ResolutionSpec FitToHeight(int target_h, const ClientCapabilities& caps) {
    const int native_w = std::max(640, caps.display_width);
    const int native_h = std::max(360, caps.display_height);
    const int h = std::min(target_h, native_h);
    const double aspect = static_cast<double>(native_w) / static_cast<double>(native_h);
    int w = static_cast<int>(std::lround(static_cast<double>(h) * aspect));
    w = std::max(640, (w + 1) & ~1);
    const int even_h = std::max(360, (h + 1) & ~1);
    return {w, even_h};
}

} // namespace

bool IsPrivateLanAddress(const std::string& address) {
    const auto parsed = pal::net::Address::Parse(address);
    if (!parsed) {
        return false;
    }
    const std::uint32_t ip = parsed->ip;
    const std::uint8_t a = static_cast<std::uint8_t>((ip >> 24) & 0xff);
    const std::uint8_t b = static_cast<std::uint8_t>((ip >> 16) & 0xff);
    if (a == 127 || a == 10) {
        return true;
    }
    if (a == 172 && b >= 16 && b <= 31) {
        return true;
    }
    if (a == 192 && b == 168) {
        return true;
    }
    if (a == 169 && b == 254) {
        return true;
    }
    return false;
}

NetworkMetrics ComputeMetricsFromSamples(const std::vector<double>& rtt_samples_ms,
                                         std::size_t bytes_per_sample,
                                         double total_elapsed_s,
                                         bool is_lan) {
    NetworkMetrics m;
    m.is_lan = is_lan;
    m.samples_sent = static_cast<int>(rtt_samples_ms.size());
    std::vector<double> valid;
    valid.reserve(rtt_samples_ms.size());
    for (const double s : rtt_samples_ms) {
        if (s >= 0.0 && std::isfinite(s)) {
            valid.push_back(s);
        }
    }
    m.samples_received = static_cast<int>(valid.size());
    if (m.samples_sent == 0) {
        return m;
    }
    m.packet_loss_pct =
        100.0 * static_cast<double>(m.samples_sent - m.samples_received) / static_cast<double>(m.samples_sent);
    if (valid.empty()) {
        return m;
    }
    m.probe_succeeded = true;

    // Interarrival RFC-3550-style jitter on arrival order before sorting.
    double jitter = 0.0;
    for (std::size_t i = 1; i < valid.size(); ++i) {
        const double diff = std::fabs(valid[i] - valid[i - 1]);
        jitter += (diff - jitter) / 4.0;
    }
    m.jitter_ms = jitter;

    const double sum = std::accumulate(valid.begin(), valid.end(), 0.0);
    m.avg_rtt_ms = sum / static_cast<double>(valid.size());

    std::sort(valid.begin(), valid.end());
    m.min_rtt_ms = valid.front();
    const std::size_t p95_idx = std::min(valid.size() - 1, static_cast<std::size_t>(std::ceil(valid.size() * 0.95)) - 1);
    m.p95_rtt_ms = valid[p95_idx];

    // Estimate available throughput from measured burst rate when payload bytes are provided,
    // otherwise calibrate conservatively from RTT, loss, and LAN locality.
    if (bytes_per_sample > 0 && total_elapsed_s > 0.001) {
        const double total_bits = static_cast<double>(bytes_per_sample * valid.size()) * 8.0;
        m.estimated_mbps = (total_bits / total_elapsed_s) / 1'000'000.0;
    } else if (is_lan) {
        if (m.min_rtt_ms <= 3.0 && m.jitter_ms <= 1.5 && m.packet_loss_pct <= 0.1) {
            m.estimated_mbps = 250.0;
        } else if (m.min_rtt_ms <= 10.0 && m.jitter_ms <= 3.0 && m.packet_loss_pct <= 0.5) {
            m.estimated_mbps = 150.0;
        } else if (m.min_rtt_ms <= 10.0 && m.packet_loss_pct <= 0.5) {
            m.estimated_mbps = 85.0;
        } else {
            m.estimated_mbps = 35.0;
        }
    } else {
        // TCP Mathis-style BDP heuristic for WAN links when no bulk probe server is available.
        const double rtt_s = std::max(0.005, m.avg_rtt_ms / 1000.0);
        const double loss_frac = std::max(0.0005, m.packet_loss_pct / 100.0);
        const double est_bps = (1460.0 * 8.0 * 1.22) / (rtt_s * std::sqrt(loss_frac));
        m.estimated_mbps = std::clamp(est_bps / 1'000'000.0, 2.0, 150.0);
    }
    return m;
}

NetworkMetrics ProbeHostNetwork(const ProbeConfig& config) {
    const bool is_lan = IsPrivateLanAddress(config.host_address);
    const auto addr = pal::net::Address::Parse(config.host_address);
    const int count = std::clamp(config.probe_count, 1, 16);
    if (!addr) {
        NetworkMetrics failed;
        failed.is_lan = is_lan;
        failed.samples_sent = count;
        failed.packet_loss_pct = 100.0;
        return failed;
    }

    pal::net::Address target = *addr;
    if (target.port == 0) {
        target.port = config.port;
    }

    std::vector<double> rtts;
    rtts.reserve(static_cast<std::size_t>(count));
    const double per_probe_limit = std::max(0.15, static_cast<double>(config.timeout_ms) / 1000.0 / count);

    if (count >= 2) {
        // Wake Wi-Fi power-save sleep before timing so the first wakeup spike does not poison LAN jitter.
        if (auto warm = pal::net::ConnectTcp(target)) {
            const double w0 = pal::NowSeconds();
            while (pal::NowSeconds() - w0 < per_probe_limit) {
                if ((*warm)->Ready()) {
                    break;
                }
                pal::SleepMs(1);
            }
        }
    }

    const double probe_start = pal::NowSeconds();

    for (int i = 0; i < count; ++i) {
        const double t0 = pal::NowSeconds();
        auto conn = pal::net::ConnectTcp(target);
        if (!conn) {
            rtts.push_back(-1.0);
            continue;
        }
        bool ready = false;
        while (pal::NowSeconds() - t0 < per_probe_limit) {
            if ((*conn)->Ready()) {
                ready = true;
                break;
            }
            pal::SleepMs(1);
        }
        if (ready) {
            rtts.push_back((pal::NowSeconds() - t0) * 1000.0);
        } else {
            rtts.push_back(-1.0);
        }
    }

    const double elapsed = std::max(0.001, pal::NowSeconds() - probe_start);
    return ComputeMetricsFromSamples(rtts, 0, elapsed, is_lan);
}

NetworkTier ClassifyNetworkTier(const NetworkMetrics& metrics, bool metered) {
    if (!metrics.probe_succeeded) {
        return metered ? NetworkTier::Cellular : NetworkTier::BalancedWan;
    }
    if (metered) {
        if (metrics.packet_loss_pct > 2.5 || metrics.min_rtt_ms > 80.0 || metrics.estimated_mbps < 10.0) {
            return NetworkTier::Cellular;
        }
        return NetworkTier::Constrained;
    }
    if (metrics.is_lan && metrics.min_rtt_ms <= 4.0 && metrics.jitter_ms <= 1.5 &&
        metrics.packet_loss_pct <= 0.1 && metrics.estimated_mbps >= 100.0) {
        return NetworkTier::UltraLan;
    }
    if (metrics.is_lan && metrics.min_rtt_ms <= 20.0 && metrics.jitter_ms <= 8.0 &&
        metrics.packet_loss_pct <= 1.0 && metrics.estimated_mbps >= 25.0) {
        return NetworkTier::GoodWifi;
    }
    if (metrics.min_rtt_ms <= 12.0 && metrics.jitter_ms <= 4.0 &&
        metrics.packet_loss_pct <= 0.5 && metrics.estimated_mbps >= 45.0) {
        return NetworkTier::GoodWifi;
    }
    if (metrics.min_rtt_ms <= 28.0 && metrics.jitter_ms <= 8.0 &&
        metrics.packet_loss_pct <= 1.0 && metrics.estimated_mbps >= 25.0) {
        return NetworkTier::FastWan;
    }
    if (metrics.min_rtt_ms <= 55.0 && metrics.jitter_ms <= 15.0 &&
        metrics.packet_loss_pct <= 2.5 && metrics.estimated_mbps >= 12.0) {
        return NetworkTier::BalancedWan;
    }
    if (metrics.min_rtt_ms <= 110.0 && metrics.packet_loss_pct <= 5.0 && metrics.estimated_mbps >= 5.0) {
        return NetworkTier::Constrained;
    }
    return NetworkTier::Cellular;
}

ResolvedStreamProfile SelectOptimalProfile(const NetworkMetrics& metrics,
                                           const ClientCapabilities& caps,
                                           const StreamSettings& settings) {
    NetworkTier tier = ClassifyNetworkTier(metrics, caps.is_metered);

    // Preset overrides when user picks an explicit quality tier.
    if (!settings.auto_quality || settings.quality_preset != QualityPreset::Auto) {
        switch (settings.quality_preset) {
        case QualityPreset::UltraLan:
            tier = NetworkTier::UltraLan;
            break;
        case QualityPreset::Balanced:
            tier = NetworkTier::BalancedWan;
            break;
        case QualityPreset::LowLatency:
            tier = metrics.is_lan ? NetworkTier::GoodWifi : NetworkTier::FastWan;
            break;
        case QualityPreset::Cellular:
            tier = NetworkTier::Cellular;
            break;
        case QualityPreset::Auto:
            break;
        }
    }

    ResolvedStreamProfile profile;
    profile.tier = tier;
    profile.codec = PickBestCodec(settings.codec, caps, tier);
    profile.virtual_display = settings.virtual_display;
    profile.audio_channels = AudioChannelCount(settings.audio_mode);

    const int panel_hz = std::clamp(caps.display_refresh_hz, 30, 240);
    ResolutionSpec auto_res{1920, 1080};
    int auto_fps = 60;
    int base_bitrate = 25000;
    int min_bitrate = 4000;
    int max_bitrate = 60000;
    int fec = 15;
    FramePacingMode auto_pacing = FramePacingMode::WarpLowLatency;

    switch (tier) {
    case NetworkTier::UltraLan:
        auto_res = {std::max(640, caps.display_width), std::max(360, caps.display_height)};
        auto_fps = panel_hz;
        base_bitrate = (auto_res.height >= 2160 || auto_fps >= 120) ? 105000 : 75000;
        min_bitrate = 25000;
        max_bitrate = 150000;
        fec = 10;
        auto_pacing = FramePacingMode::WarpLowLatency;
        break;
    case NetworkTier::GoodWifi:
        auto_res = FitToHeight(1440, caps);
        auto_fps = panel_hz;
        base_bitrate = auto_fps >= 90 ? 75000 : 50000;
        min_bitrate = 15000;
        max_bitrate = 110000;
        fec = 15;
        auto_pacing = FramePacingMode::WarpLowLatency;
        break;
    case NetworkTier::FastWan:
        auto_res = FitToHeight(1080, caps);
        auto_fps = metrics.is_lan ? panel_hz : std::min(60, panel_hz);
        base_bitrate = 24000;
        min_bitrate = 8000;
        max_bitrate = 45000;
        fec = 15;
        auto_pacing = FramePacingMode::WarpLowLatency;
        break;
    case NetworkTier::BalancedWan:
        auto_res = FitToHeight(1080, caps);
        auto_fps = std::min(60, panel_hz);
        base_bitrate = 16000;
        min_bitrate = 5000;
        max_bitrate = 30000;
        fec = 20;
        auto_pacing = FramePacingMode::Balanced;
        break;
    case NetworkTier::Constrained:
        auto_res = FitToHeight(720, caps);
        auto_fps = metrics.packet_loss_pct > 3.0 ? 30 : std::min(60, panel_hz);
        base_bitrate = auto_fps >= 60 ? 10000 : 7000;
        min_bitrate = 3000;
        max_bitrate = 18000;
        fec = 25;
        auto_pacing = FramePacingMode::Balanced;
        break;
    case NetworkTier::Cellular:
        auto_res = FitToHeight(720, caps);
        auto_fps = 30;
        base_bitrate = 5000;
        min_bitrate = 2000;
        max_bitrate = 10000;
        fec = 30;
        auto_pacing = FramePacingMode::Smooth;
        break;
    }

    // Low-latency esports preset prioritizes minimal frame time over raw pixels.
    if (settings.quality_preset == QualityPreset::LowLatency) {
        auto_res = FitToHeight(1080, caps);
        auto_fps = panel_hz;
        auto_pacing = FramePacingMode::WarpLowLatency;
        fec = std::min(fec, 15);
    }

    // DenWave carries full 4:4:4 chroma without 4:2:0 blocking; on Wi-Fi/WAN links, downscaling
    // transport resolution and upscaling on the guest GPU (FSR 1 / Neural CNN) cuts both bitrate
    // and CPU encode/decode load by 2.25x to 5x while keeping edges clean.
    if (profile.codec == Codec::DenWave && settings.resolution == "auto") {
        switch (tier) {
        case NetworkTier::UltraLan:
            if (metrics.probe_succeeded && metrics.estimated_mbps < 140.0) {
                auto_res = FitToHeight(720, caps);
                base_bitrate = auto_fps >= 90 ? 55000 : 38000;
            }
            break;
        case NetworkTier::GoodWifi:
            auto_res = FitToHeight(720, caps);
            base_bitrate = auto_fps >= 90 ? 45000 : 30000;
            min_bitrate = 12000;
            max_bitrate = 75000;
            break;
        case NetworkTier::FastWan:
        case NetworkTier::BalancedWan:
            auto_res = FitToHeight(540, caps);
            base_bitrate = auto_fps >= 90 ? 28000 : 18000;
            min_bitrate = 6000;
            max_bitrate = 40000;
            break;
        case NetworkTier::Constrained:
        case NetworkTier::Cellular:
            auto_res = FitToHeight(480, caps);
            base_bitrate = auto_fps >= 60 ? 15000 : 10000;
            min_bitrate = 4000;
            max_bitrate = 25000;
            break;
        }
    }

    if (settings.resolution != "auto") {
        auto_res = ParseResolutionChoice(settings.resolution, caps);
    }
    if (settings.fps != "auto") {
        auto_fps = ParseFpsChoice(settings.fps, auto_fps);
    }

    profile.width = auto_res.width;
    profile.height = auto_res.height;
    profile.fps = auto_fps;
    profile.upscaler = settings.upscaler;
    // HDR stays off by default; only enable when explicitly requested and supported.
    profile.hdr = settings.hdr && caps.supports_hdr;

    // Apply codec efficiency scaling and cap to safe share (70%) of measured bandwidth when probed.
    int tuned_bitrate = static_cast<int>(std::lround(static_cast<double>(base_bitrate) * CodecEfficiencyFactor(profile.codec)));
    if (profile.codec == Codec::DenWave && settings.resolution != "auto" && profile.height < 1080) {
        const double px_scale =
            std::clamp((static_cast<double>(profile.width) * static_cast<double>(profile.height)) /
                           (1920.0 * 1080.0),
                       0.30, 1.0);
        tuned_bitrate = static_cast<int>(std::lround(static_cast<double>(tuned_bitrate) * std::sqrt(px_scale)));
    }
    if (profile.hdr) {
        tuned_bitrate = static_cast<int>(std::lround(static_cast<double>(tuned_bitrate) * 1.15));
    }
    if (metrics.probe_succeeded && metrics.estimated_mbps > 1.0) {
        const int bandwidth_cap_kbps = static_cast<int>(metrics.estimated_mbps * 1000.0 * 0.70);
        tuned_bitrate = std::min(tuned_bitrate, std::max(min_bitrate, bandwidth_cap_kbps));
        max_bitrate = std::min(max_bitrate, std::max(min_bitrate, static_cast<int>(metrics.estimated_mbps * 1000.0 * 0.85)));
    }

    if (settings.bitrate_kbps > 0) {
        profile.bitrate_kbps = std::clamp(settings.bitrate_kbps, 1000, 150000);
        profile.min_bitrate_kbps = std::min(min_bitrate, profile.bitrate_kbps);
        profile.max_bitrate_kbps = std::max(profile.bitrate_kbps, max_bitrate);
    } else {
        profile.bitrate_kbps = SnapBitrate(tuned_bitrate, min_bitrate, max_bitrate);
        profile.min_bitrate_kbps = min_bitrate;
        profile.max_bitrate_kbps = max_bitrate;
    }

    profile.fec_percentage = fec;
    profile.frame_pacing = settings.auto_quality ? auto_pacing : settings.frame_pacing;
    profile.summary = std::format("{} · {}x{}@{} · {} · {:.1f} Mbps · {}% FEC · {}",
                                  TierLabel(profile.tier), profile.width, profile.height, profile.fps,
                                  ToString(profile.codec), static_cast<double>(profile.bitrate_kbps) / 1000.0,
                                  profile.fec_percentage, ToString(profile.frame_pacing));
    return profile;
}

AdaptiveBitrateController::AdaptiveBitrateController(const ResolvedStreamProfile& initial_profile, bool enabled) {
    Reset(initial_profile, enabled);
}

void AdaptiveBitrateController::Reset(const ResolvedStreamProfile& profile, bool enabled) {
    enabled_ = enabled;
    current_bitrate_kbps_ = std::max(1000, profile.bitrate_kbps);
    min_bitrate_kbps_ = std::clamp(profile.min_bitrate_kbps, 1000, current_bitrate_kbps_);
    max_bitrate_kbps_ = std::max(current_bitrate_kbps_, profile.max_bitrate_kbps);
    base_fec_pct_ = std::clamp(profile.fec_percentage, 5, 35);
    current_fec_pct_ = base_fec_pct_;
    target_fps_ = std::max(30, profile.fps);
    base_pacing_ = profile.frame_pacing;
    current_pacing_ = profile.frame_pacing;
    baseline_rtt_ms_ = 0.0;
    prev_rtt_ms_ = 0.0;
    last_update_s_ = -1.0;
    last_idr_s_ = -10.0;
    clean_windows_ = 0;
    congested_windows_ = 0;
}

AdaptationDecision AdaptiveBitrateController::Update(const StreamTelemetry& t) {
    AdaptationDecision d;
    d.target_bitrate_kbps = current_bitrate_kbps_;
    d.target_fec_percentage = current_fec_pct_;
    d.recommended_pacing = current_pacing_;

    // Always allow IDR stall recovery even if auto-quality bitrate adaptation is off.
    const bool wants_idr = (t.stall_ms >= 350.0) || (t.unrecoverable_frames > 0);
    if (wants_idr && (t.timestamp_s - last_idr_s_ >= IDR_COOLDOWN_SECONDS)) {
        d.request_idr = true;
        last_idr_s_ = t.timestamp_s;
        d.reason = t.unrecoverable_frames > 0 ? "unrecoverable packet loss" : "stream stall";
    }

    if (!enabled_) {
        return d;
    }

    if (last_update_s_ >= 0.0 && (t.timestamp_s - last_update_s_) < (WINDOW_SECONDS * 0.8)) {
        return d;
    }
    last_update_s_ = t.timestamp_s;

    if (t.rtt_ms > 0.0) {
        if (baseline_rtt_ms_ <= 0.0) {
            baseline_rtt_ms_ = t.rtt_ms;
        } else if (t.rtt_ms < baseline_rtt_ms_) {
            baseline_rtt_ms_ = t.rtt_ms;
        } else {
            // Very slow upward drift so route changes eventually recalibrate without masking spikes.
            baseline_rtt_ms_ = baseline_rtt_ms_ * 0.995 + t.rtt_ms * 0.005;
        }
    }

    const double rtt_excess = t.rtt_ms > 0.0 && baseline_rtt_ms_ > 0.0 ? (t.rtt_ms - baseline_rtt_ms_) : 0.0;
    const double rtt_gradient = prev_rtt_ms_ > 0.0 ? (t.rtt_ms - prev_rtt_ms_) : 0.0;
    prev_rtt_ms_ = t.rtt_ms;

    const double rtt_spike_threshold = std::max(12.0, baseline_rtt_ms_ * 0.50);
    const double frame_budget_ms = 1000.0 / static_cast<double>(std::max(30, target_fps_));

    const bool severe_loss = t.packet_loss_pct >= 5.0 || t.unrecoverable_frames > 0;
    const bool moderate_loss = t.packet_loss_pct >= 2.0;
    const bool rtt_spike = rtt_excess >= rtt_spike_threshold || (rtt_gradient >= 10.0 && t.jitter_ms >= 10.0);
    const bool high_jitter = t.jitter_ms >= 15.0;
    const bool decode_overload = t.decode_ms > frame_budget_ms * 0.85;

    const int prev_bitrate = current_bitrate_kbps_;

    if (severe_loss || moderate_loss || rtt_spike || high_jitter) {
        clean_windows_ = 0;
        ++congested_windows_;
        d.congested = true;
        const double factor = severe_loss ? 0.65 : (moderate_loss ? 0.75 : 0.82);
        current_bitrate_kbps_ =
            std::max(min_bitrate_kbps_, static_cast<int>(std::lround(current_bitrate_kbps_ * factor)));
        current_fec_pct_ = std::min(35, current_fec_pct_ + (severe_loss ? 8 : 5));
        if (congested_windows_ >= 2 && current_pacing_ == FramePacingMode::WarpLowLatency) {
            current_pacing_ = FramePacingMode::Balanced;
        }
        d.reason = severe_loss ? "severe packet loss" : (moderate_loss ? "packet loss" : "latency/jitter spike");
    } else if (decode_overload) {
        clean_windows_ = 0;
        current_bitrate_kbps_ =
            std::max(min_bitrate_kbps_, static_cast<int>(std::lround(current_bitrate_kbps_ * 0.90)));
        d.reason = "decoder load guard";
    } else if (t.packet_loss_pct < 0.2 && rtt_excess < 5.0 && t.jitter_ms < 5.0 &&
               t.decode_ms <= frame_budget_ms * 0.70) {
        congested_windows_ = 0;
        ++clean_windows_;
        if (clean_windows_ >= 2) {
            const int step = std::max(1000, static_cast<int>(std::lround(current_bitrate_kbps_ * 0.08)));
            current_bitrate_kbps_ = std::min(max_bitrate_kbps_, current_bitrate_kbps_ + step);
            if (current_fec_pct_ > base_fec_pct_) {
                current_fec_pct_ = std::max(base_fec_pct_, current_fec_pct_ - 2);
            }
            if (clean_windows_ >= 4) {
                current_pacing_ = base_pacing_;
            }
            d.reason = "clean link ramp-up";
        }
    } else {
        congested_windows_ = std::max(0, congested_windows_ - 1);
    }

    d.target_bitrate_kbps = current_bitrate_kbps_;
    d.target_fec_percentage = current_fec_pct_;
    d.recommended_pacing = current_pacing_;
    d.bitrate_changed = current_bitrate_kbps_ != prev_bitrate;
    return d;
}

} // namespace den::streaming
