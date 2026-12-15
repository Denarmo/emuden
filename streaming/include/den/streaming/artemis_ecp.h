// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Emulator Control Protocol (ECP Level 2) session controller for EmuDEN's Artemis PC Streaming engine.
// Handles hello, get_schema, configure, launch, live set_setting (auto_quality, bitrate, frame_pacing,
// trackpad_mode, etc.), pause/resume, volume, perf telemetry HUD events, and stop.

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "den/base/json.h"
#include "den/platform/stream.h"
#include "den/streaming/fec_reassembler.h"
#include "den/streaming/frame_pacer.h"
#include "den/streaming/network_quality.h"
#include "den/streaming/types.h"

namespace den::streaming {

struct ArtemisHudPerf {
    double fps = 0.0;
    double target_fps = 60.0;
    double frame_ms = 0.0;
    double rtt_ms = 0.0;
    double jitter_ms = 0.0;
    double packet_loss_pct = 0.0;
    double decode_ms = 0.0;
    double net_to_glass_ms = 0.0;
    int bitrate_kbps = 0;
    int fec_percentage = 15;
    std::string codec = "hevc";
    std::string tier = "good_wifi";
    std::string pacing = "warp_low_latency";
};

/// 4-byte little-endian length-prefixed JSON wire helpers matching `den::engine::ecp`.
std::optional<JsonValue> ReadEcpFrame(pal::Stream& stream);
bool WriteEcpFrame(pal::Stream& stream, const JsonValue& message);
std::string EncodeCompactJson(const JsonValue& value);

/// Stateful ECP Level 2 handler for the Artemis streaming engine.
/// Can be driven directly in unit tests via `HandleMessage()` or over a `pal::Stream` via `RunLoop()`.
class ArtemisEcpSession {
public:
    explicit ArtemisEcpSession(ClientCapabilities caps = {});

    /// Builds the engine's initial ECP Level 2 `hello` message.
    JsonValue BuildHelloMessage() const;

    /// Builds the complete typed `settings` schema array for `get_schema` and `--ecp-schema`.
    JsonValue BuildSchemaArray() const;

    /// Builds an ECP `perf` event payload carrying standard + streaming HUD telemetry.
    JsonValue BuildPerfEvent(const ArtemisHudPerf& perf) const;

    /// Processes one incoming ECP JSON frame from EmuDEN and returns zero or more outbound frames.
    std::vector<JsonValue> HandleMessage(const JsonValue& message);

    /// Drives the session on a connected ECP byte stream until `stop` or stream EOF.
    int RunLoop(pal::Stream& stream);

    const StreamSettings& Settings() const {
        return settings_;
    }
    const ResolvedStreamProfile& ActiveProfile() const {
        return profile_;
    }
    const HostProfile& ActiveHost() const {
        return host_;
    }
    const AdaptiveBitrateController& AbrController() const {
        return abr_;
    }
    const FramePacer& Pacer() const {
        return pacer_;
    }
    bool Launched() const {
        return launched_;
    }
    bool Paused() const {
        return paused_;
    }
    bool StopRequested() const {
        return stop_requested_;
    }
    int VolumePercent() const {
        return volume_percent_;
    }
    bool Muted() const {
        return muted_;
    }

    static constexpr int ECP_PROTOCOL_VERSION = 1;
    static constexpr const char* ENGINE_ID = "io.github.denarmo.artemis";
    static constexpr const char* ENGINE_VERSION = "1.0.0";

private:
    bool ApplySetting(const std::string& key, const JsonValue& value);
    void RecomputeProfile(const NetworkMetrics& metrics);

    ClientCapabilities caps_;
    StreamSettings settings_;
    HostProfile host_;
    NetworkMetrics last_metrics_;
    ResolvedStreamProfile profile_;
    AdaptiveBitrateController abr_;
    FramePacer pacer_;
    bool launched_ = false;
    bool paused_ = false;
    bool stop_requested_ = false;
    int volume_percent_ = 100;
    bool muted_ = false;
};

} // namespace den::streaming
