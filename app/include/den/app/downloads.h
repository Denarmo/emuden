// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// App-wide download manager and queue shared by Library, Details, Sync, Consoles, Plugins,
// the navigation rail, and the Downloads screen.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "den/base/jobs.h"
#include "den/sync/engine.h"
#include "download_queue.h"

namespace den::app {

struct PendingUpdate {
    bool is_console = false;
    std::string id;
    std::string name;
    std::string subtitle;
    std::string source;
    std::string icon_path;
    bool needs_consent = false;
    bool queued_or_active = false;
};

struct DownloadsOverview {
    bool has_active = false;
    bool queue_paused = false;
    std::size_t active_count = 0;
    std::size_t queued_count = 0;
    std::size_t paused_count = 0;
    std::size_t updates_available = 0;
    float active_progress = -1.0f;
    double speed_bps = 0.0;
};

struct DownloadsSnapshot {
    std::optional<DownloadRecord> active;
    std::vector<DownloadRecord> pending;
    std::vector<DownloadRecord> history;
    std::array<double, DownloadQueue::SPEED_HISTORY_LEN> speed_history{};
    double current_speed_bps = 0.0;
    double peak_speed_bps = 0.0;
    std::uint64_t total_session_bytes = 0;
    std::uint64_t remaining_bytes = 0;
    double active_eta_seconds = -1.0;
    bool queue_paused = false;
};

std::string GameDownloadKey(std::string_view system, std::string_view raw_name);
std::string ConsoleDownloadKey(std::string_view system);
std::string PluginDownloadKey(std::string_view plugin_id);

DownloadEnqueueResult EnqueueGameDownload(const sync::RemoteGame& remote,
                                          const std::string& cover_path = {},
                                          bool front = false);
DownloadEnqueueResult EnqueueConsoleDownload(const std::string& system,
                                             const std::string& name,
                                             const std::string& done_verb,
                                             bool is_update,
                                             const std::string& core_id = {},
                                             bool front = false);
DownloadEnqueueResult EnqueuePluginDownload(const std::string& plugin_id,
                                            bool consent,
                                            bool is_update,
                                            bool front = false);
/// Queues every available console update and every plugin update that needs no new consent.
/// Returns how many updates were added.
std::size_t QueueAllUpdates();

std::uint64_t DownloadsRevision();
DownloadsOverview GetDownloadsOverview();
DownloadsSnapshot GetDownloadsSnapshot();
std::optional<DownloadRecord> FindDownload(std::string_view key);
/// 0 = active, 1..N = pending (1-based), -1 = absent.
int DownloadQueuePosition(std::string_view key);
/// Returns the running job when active, or a placeholder job while queued/paused.
JobPtr ActiveDownloadJobForKey(std::string_view key);

std::vector<PendingUpdate> ListPendingUpdates();
bool IsCheckingUpdates();
void CheckForUpdates();

bool PauseDownload(std::uint64_t uid);
bool ResumeDownload(std::uint64_t uid);
bool DownloadNow(std::uint64_t uid);
bool MoveDownloadUp(std::uint64_t uid);
bool MoveDownloadDown(std::uint64_t uid);
bool CancelDownload(std::uint64_t uid);
bool CancelDownloadByKey(std::string_view key);
bool RetryDownload(std::uint64_t uid);
void PauseAllDownloads();
void ResumeAllDownloads();
void ClearDownloadHistory();

} // namespace den::app
