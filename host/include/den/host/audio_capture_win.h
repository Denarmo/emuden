// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "den/base/result.h"

namespace den::host {

struct AudioEndpointInfo {
    std::string id;
    std::string friendly_name;
};

/// Selects the best virtual audio playback sink for silent host streaming, or -1 if none exists.
int SelectVirtualAudioSinkIndex(const std::vector<AudioEndpointInfo>& endpoints);

/// Suppresses local host speaker playback while streaming (virtual sink switch preferred,
/// with default-endpoint mute fallback paired with process loopback) and restores on stop/crash.
class HostAudioSilencer {
public:
    explicit HostAudioSilencer(std::filesystem::path backup_path = {});
    ~HostAudioSilencer();

    HostAudioSilencer(const HostAudioSilencer&) = delete;
    HostAudioSilencer& operator=(const HostAudioSilencer&) = delete;

    /// Restores default audio endpoints and mute states left behind by a crashed host process.
    void RecoverStaleBackupIfNeeded();

    /// Switches default render endpoints to a virtual audio sink (e.g. Steam Streaming Speakers)
    /// and returns that endpoint's device ID for loopback capture, or std::nullopt if unavailable.
    std::optional<std::string> ActivateVirtualSink();

    /// Mutes active default render endpoints (called only after process loopback capture starts).
    bool MuteActiveDefaultEndpoints();

    /// Restores previously saved default render endpoints and mute states.
    void RestoreLocalPlayback();

    std::string ActiveMode() const;
    bool IsLocalAudioMuted() const;

private:
    struct SavedMute {
        std::string id;
        bool was_muted = false;
    };

    void ClearStateLocked();
    bool SaveBackupLocked() const;
    void RestoreLocked(const std::string& def_console,
                       const std::string& def_multimedia,
                       const std::string& def_comms,
                       const std::vector<SavedMute>& mutes);

    std::filesystem::path backup_path_;
    mutable std::mutex mutex_;
    bool has_pending_restore_ = false;
    std::string saved_console_;
    std::string saved_multimedia_;
    std::string saved_comms_;
    std::vector<SavedMute> saved_mutes_;
    std::string active_mode_ = "none";
};

struct AudioStreamParams {
    int channels = 2;
    int bitrate_bps = 160000;
    std::uint16_t audio_bind_port = 0; // 0 = auto bind near 48000/47966
    std::string client_ip;
    std::string capture_device_id; // Optional specific IMMDevice ID (e.g. virtual audio sink)
    bool use_process_loopback = false; // Capture pre-endpoint-mute mix (Windows 10 2004+/11)
    std::function<void()> on_process_loopback_started;
};

/// WASAPI loopback 48 kHz capture -> 5ms Opus encoder -> RTP PT=97 UDP sender.
class AudioCapturePipeline {
public:
    AudioCapturePipeline();
    ~AudioCapturePipeline();

    AudioCapturePipeline(const AudioCapturePipeline&) = delete;
    AudioCapturePipeline& operator=(const AudioCapturePipeline&) = delete;

    Status ReservePort(std::uint16_t bind_port = 0, std::string_view client_ip = {}, bool probe_stun = false);
    Status Start(const AudioStreamParams& params);
    void Stop();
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

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::atomic<bool> running_{false};
    std::atomic<std::uint16_t> bound_port_{0};
    std::atomic<std::uint16_t> external_port_{0};
};

} // namespace den::host
