// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Pure-logic serial download queue, bandwidth sampler, and ETA/speed formatting.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace den::app {

enum class DownloadKind {
    Game,
    ConsoleInstall,
    ConsoleUpdate,
    PluginInstall,
    PluginUpdate,
};

enum class DownloadState {
    Queued,
    Downloading,
    Paused,
    Completed,
    Failed,
    Cancelled,
};

struct DownloadRecord {
    std::uint64_t uid = 0;
    std::string key;
    DownloadKind kind = DownloadKind::Game;
    DownloadState state = DownloadState::Queued;
    std::string title;
    std::string subtitle;
    std::string source;
    std::string cover_path;
    std::string system;
    std::string plugin_id;
    std::uint64_t bytes_done = 0;
    std::uint64_t bytes_total = 0;
    float progress = -1.0f;
    double speed_bps = 0.0;
    std::string status_text;
    std::string error;
    bool cancelling = false;
};

struct DownloadEnqueueResult {
    std::uint64_t uid = 0;
    bool added = false;
    bool moved_to_front = false;
};

class DownloadQueue {
public:
    static constexpr std::size_t SPEED_HISTORY_LEN = 60;
    static constexpr std::size_t MAX_HISTORY = 50;
    static constexpr double SAMPLE_INTERVAL_SEC = 0.5;

    DownloadEnqueueResult Enqueue(DownloadRecord item, bool front = false);

    const DownloadRecord* NextToStart() const;
    bool BeginActive(std::uint64_t uid);
    void UpdateActiveProgress(float progress, std::uint64_t bytes_done, std::uint64_t bytes_total,
                              std::string status_text, bool cancelling);
    void TickSpeed(double dt_sec);

    void FinishActiveCompleted(std::string status_text = "Completed");
    void FinishActiveFailed(std::string error);
    void FinishActiveCancelled();
    void RequeueActive(DownloadState target_state, std::size_t insert_index);

    bool PausePending(std::uint64_t uid);
    bool ResumePending(std::uint64_t uid);
    bool MoveToTop(std::uint64_t uid);
    bool MoveUp(std::uint64_t uid);
    bool MoveDown(std::uint64_t uid);
    bool RemovePendingOrHistory(std::uint64_t uid);
    bool RetryHistory(std::uint64_t uid);
    void PauseAll();
    void ResumeAll();
    void ClearHistory();

    const DownloadRecord* FindActiveOrPending(std::string_view key) const;
    const DownloadRecord* FindByUid(std::uint64_t uid) const;
    /// 0 = active, 1..N = pending (1-based), -1 = absent.
    int QueuePosition(std::string_view key) const;

    std::uint64_t RemainingBytes() const;
    /// Seconds remaining for the active download, or negative when unknown.
    double ActiveEtaSeconds() const;

    const std::optional<DownloadRecord>& Active() const {
        return active_;
    }
    const std::vector<DownloadRecord>& Pending() const {
        return pending_;
    }
    const std::vector<DownloadRecord>& History() const {
        return history_;
    }
    const std::array<double, SPEED_HISTORY_LEN>& SpeedHistory() const {
        return speed_history_;
    }
    double CurrentSpeedBps() const {
        return current_speed_bps_;
    }
    double PeakSpeedBps() const {
        return peak_speed_bps_;
    }
    std::uint64_t TotalSessionBytes() const {
        return total_session_bytes_;
    }
    bool QueuePaused() const {
        return queue_paused_;
    }
    std::uint64_t Revision() const {
        return revision_;
    }

private:
    std::vector<DownloadRecord>::iterator FindPendingIt(std::uint64_t uid);
    void PushSpeedSample(double sample_bps);
    void PushHistory(DownloadRecord item);

    std::uint64_t next_uid_ = 1;
    std::uint64_t revision_ = 0;
    bool queue_paused_ = false;
    std::optional<DownloadRecord> active_;
    std::vector<DownloadRecord> pending_;
    std::vector<DownloadRecord> history_;

    std::array<double, SPEED_HISTORY_LEN> speed_history_{};
    double current_speed_bps_ = 0.0;
    double peak_speed_bps_ = 0.0;
    std::uint64_t total_session_bytes_ = 0;
    std::uint64_t last_sample_bytes_ = 0;
    double sample_accum_sec_ = 0.0;
};

std::string FormatSpeed(double bps);
std::string FormatEta(double seconds);

} // namespace den::app
