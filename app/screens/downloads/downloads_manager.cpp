// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "den/app/downloads.h"

#include <chrono>
#include <format>
#include <map>
#include <utility>

#include "den/app/app.h"
#include "den/app/feature_api.h"
#include "den/app/games.h"
#include "den/app/pages.h"
#include "den/app/registry.h"
#include "den/app/sync_glue.h"
#include "den/base/files.h"
#include "den/library/names.h"
#include "library_online.h"

namespace den::app {

namespace {

enum class ActiveStopMode {
    None,
    CancelItem,
    PauseItem,
    PauseAll,
    PreemptForFront,
};

struct Payload {
    DownloadKind kind = DownloadKind::Game;
    sync::RemoteGame remote;
    std::string system;
    std::string core_id;
    std::string plugin_id;
    std::string done_verb;
    bool consent = false;
};

struct ManagerState {
    DownloadQueue queue;
    std::map<std::uint64_t, Payload> payloads;
    std::map<std::uint64_t, JobPtr> pending_jobs;
    JobPtr active_job;
    std::uint64_t active_uid = 0;
    ActiveStopMode stop_mode = ActiveStopMode::None;
    JobPtr check_updates_job;
    std::chrono::steady_clock::time_point last_tick{};
    bool has_tick = false;
    bool shutting_down = false;
};

ManagerState& State() {
    static ManagerState state;
    return state;
}

std::string CleanTitleFor(const sync::RemoteGame& remote) {
    const std::string cleaned = library::CleanDisplayName(remote.name);
    return cleaned.empty() ? remote.name : cleaned;
}

std::string GameSourceLabel(const sync::RemoteGame& remote) {
    if (remote.on_lan) {
        return remote.lan_host.empty() ? std::string("LAN") : ("LAN · " + remote.lan_host);
    }
    return "Cloud sync";
}

JobPtr MakePlaceholderJob(const DownloadRecord& rec) {
    auto job = std::make_shared<Job>(rec.title);
    job->SetMessage(rec.state == DownloadState::Paused ? "Paused" : "Queued");
    return job;
}

void SyncPlaceholderMessage(ManagerState& st, std::uint64_t uid) {
    const auto jit = st.pending_jobs.find(uid);
    const DownloadRecord* rec = st.queue.FindByUid(uid);
    if (jit != st.pending_jobs.end() && rec != nullptr) {
        jit->second->SetMessage(rec->state == DownloadState::Paused ? "Paused" : "Queued");
    }
}

void SyncAllPlaceholderMessages(ManagerState& st) {
    for (const DownloadRecord& rec : st.queue.Pending()) {
        SyncPlaceholderMessage(st, rec.uid);
    }
}

JobPtr StartJobForPayload(const Payload& payload) {
    Services& svc = Svc();
    switch (payload.kind) {
    case DownloadKind::Game: {
        sync::Engine* engine = SyncSvc();
        if (engine == nullptr) {
            return {};
        }
        return engine->StartDownload(payload.remote);
    }
    case DownloadKind::ConsoleInstall:
    case DownloadKind::ConsoleUpdate:
        if (svc.plugins == nullptr) {
            return {};
        }
        return payload.core_id.empty() ? svc.plugins->Install(payload.system)
                                       : svc.plugins->InstallCore(payload.system, payload.core_id);
    case DownloadKind::PluginInstall:
    case DownloadKind::PluginUpdate:
        if (FeatureHostSvc() == nullptr) {
            return {};
        }
        return FeatureHostSvc()->Install(payload.plugin_id, payload.consent);
    }
    return {};
}

void StartNextIfIdle(ManagerState& st) {
    if (st.shutting_down || st.active_job || st.queue.Active()) {
        return;
    }
    const DownloadRecord* next = st.queue.NextToStart();
    if (next == nullptr) {
        return;
    }
    const std::uint64_t uid = next->uid;
    const auto pit = st.payloads.find(uid);
    if (pit == st.payloads.end()) {
        st.queue.RemovePendingOrHistory(uid);
        st.pending_jobs.erase(uid);
        return;
    }
    if (!st.queue.BeginActive(uid)) {
        return;
    }
    st.pending_jobs.erase(uid);
    st.active_uid = uid;
    st.stop_mode = ActiveStopMode::None;
    st.active_job = StartJobForPayload(pit->second);
    if (!st.active_job) {
        st.queue.FinishActiveFailed("Could not start download.");
        st.active_uid = 0;
        if (Svc().stage) {
            Svc().stage->Toast("Could not start download.", 3.5f);
        }
    }
    RebuildTop();
}

void ToastDone(const DownloadRecord& rec, const Payload* payload) {
    if (!Svc().stage) {
        return;
    }
    if (rec.kind == DownloadKind::Game) {
        Svc().stage->Toast(std::format("{} downloaded.", rec.title), 3.5f);
    } else if (payload != nullptr && !payload->done_verb.empty()) {
        Svc().stage->Toast(std::format("{} {}.", rec.title, payload->done_verb), 3.5f);
    } else {
        Svc().stage->Toast(std::format("{} finished.", rec.title), 3.5f);
    }
}

void HandleActiveFinished(ManagerState& st) {
    const std::uint64_t uid = st.active_uid;
    const JobPtr job = std::move(st.active_job);
    const ActiveStopMode mode = st.stop_mode;
    st.active_job.reset();
    st.active_uid = 0;
    st.stop_mode = ActiveStopMode::None;

    const auto pit = st.payloads.find(uid);
    const Payload* payload = pit != st.payloads.end() ? &pit->second : nullptr;
    const std::optional<DownloadRecord> active_copy = st.queue.Active();

    if (mode == ActiveStopMode::PauseItem) {
        st.queue.RequeueActive(DownloadState::Paused, 0);
        if (const DownloadRecord* rec = st.queue.FindByUid(uid)) {
            st.pending_jobs[uid] = MakePlaceholderJob(*rec);
        }
        RebuildTop();
        return;
    }
    if (mode == ActiveStopMode::PauseAll) {
        st.queue.RequeueActive(DownloadState::Queued, 0);
        if (const DownloadRecord* rec = st.queue.FindByUid(uid)) {
            st.pending_jobs[uid] = MakePlaceholderJob(*rec);
        }
        RebuildTop();
        return;
    }
    if (mode == ActiveStopMode::PreemptForFront) {
        // Place the preempted item right behind the promoted item at index 0.
        st.queue.RequeueActive(DownloadState::Queued, 1);
        if (const DownloadRecord* rec = st.queue.FindByUid(uid)) {
            st.pending_jobs[uid] = MakePlaceholderJob(*rec);
        }
        RebuildTop();
        return;
    }

    const JobState state = job ? job->State() : JobState::Failed;
    if (state == JobState::Done) {
        std::string done_text = "Completed";
        if (payload != nullptr && payload->kind != DownloadKind::Game && !payload->done_verb.empty()) {
            done_text = payload->done_verb;
            if (!done_text.empty() && done_text[0] >= 'a' && done_text[0] <= 'z') {
                done_text[0] = static_cast<char>(done_text[0] - ('a' - 'A'));
            }
        }
        st.queue.FinishActiveCompleted(done_text);
        if (active_copy) {
            ToastDone(*active_copy, payload);
            if (active_copy->kind == DownloadKind::Game) {
                TouchGames();
            }
        }
        st.payloads.erase(uid);
    } else if (state == JobState::Cancelled || mode == ActiveStopMode::CancelItem) {
        st.queue.FinishActiveCancelled();
        st.payloads.erase(uid);
        if (active_copy && Svc().stage) {
            Svc().stage->Toast(std::format("{} cancelled.", active_copy->title), 2.5f);
        }
    } else {
        const std::string err = job ? job->Error() : std::string();
        st.queue.FinishActiveFailed(err.empty() ? "Download failed." : err);
        if (active_copy && Svc().stage) {
            Svc().stage->Toast(std::format("{}: {}", active_copy->title, err.empty() ? "Download failed." : err),
                               5.0f);
        }
    }
    RebuildTop();
}

void PumpDownloads() {
    ManagerState& st = State();
    if (st.shutting_down) {
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    const double dt = st.has_tick ? std::chrono::duration<double>(now - st.last_tick).count() : 0.0;
    st.last_tick = now;
    st.has_tick = true;

    // Check placeholder jobs for external Cancel() calls (e.g. from ConsoleScreen or ManageScreen).
    std::vector<std::uint64_t> cancelled_pending;
    for (const auto& [uid, job] : st.pending_jobs) {
        if (job && job->CancelRequested()) {
            cancelled_pending.push_back(uid);
        }
    }
    for (std::uint64_t uid : cancelled_pending) {
        CancelDownload(uid);
    }

    if (st.check_updates_job && st.check_updates_job->Finished()) {
        const JobState state = st.check_updates_job->State();
        const std::string err = st.check_updates_job->Error();
        st.check_updates_job.reset();
        if (Svc().stage) {
            if (state == JobState::Done) {
                const std::size_t count = ListPendingUpdates().size();
                Svc().stage->Toast(count == 0 ? std::string("Everything is up to date.")
                                              : (count == 1 ? std::string("1 update available.")
                                                            : std::format("{} updates available.", count)),
                                   3.5f);
            } else if (state == JobState::Failed) {
                Svc().stage->Toast(err.empty() ? std::string("Could not check for updates.") : err, 4.5f);
            }
        }
        RebuildTop();
    }

    if (st.active_job) {
        if (st.active_job->Finished()) {
            HandleActiveFinished(st);
        } else {
            st.queue.UpdateActiveProgress(st.active_job->Progress(), st.active_job->BytesDone(),
                                          st.active_job->BytesTotal(), st.active_job->Message(),
                                          st.active_job->CancelRequested());
        }
    }

    StartNextIfIdle(st);
    st.queue.TickSpeed(dt);
}

void ShutdownDownloads() {
    ManagerState& st = State();
    st.shutting_down = true;
    if (st.active_job) {
        st.active_job->Cancel();
        st.active_job.reset();
    }
    if (st.check_updates_job) {
        st.check_updates_job->Cancel();
        st.check_updates_job.reset();
    }
    st.pending_jobs.clear();
    st.payloads.clear();
}

void FinishEnqueueToast(const DownloadRecord& rec, const DownloadEnqueueResult& res, bool start_immediately) {
    if (!Svc().stage) {
        return;
    }
    if (!res.added && !res.moved_to_front) {
        Svc().stage->Toast(std::format("{} is already in the download queue.", rec.title), 2.5f);
        return;
    }
    if (start_immediately) {
        Svc().stage->Toast(std::format("Downloading {}.", rec.title), 2.5f);
        return;
    }
    const int pos = State().queue.QueuePosition(rec.key);
    if (pos > 0) {
        Svc().stage->Toast(std::format("Added {} to queue (#{}).", rec.title, pos), 2.5f);
    }
}

void PromoteToFrontAndStart(ManagerState& st, std::uint64_t uid) {
    st.queue.MoveToTop(uid);
    SyncAllPlaceholderMessages(st);
    if (st.active_job && st.active_uid != uid) {
        st.stop_mode = ActiveStopMode::PreemptForFront;
        st.active_job->Cancel();
    } else {
        StartNextIfIdle(st);
    }
    RebuildTop();
}

} // namespace

std::string GameDownloadKey(std::string_view system, std::string_view raw_name) {
    return "game:" + OnlineEntryId(system, raw_name);
}

std::string ConsoleDownloadKey(std::string_view system) {
    return "console:" + std::string(system);
}

std::string PluginDownloadKey(std::string_view plugin_id) {
    return "plugin:" + std::string(plugin_id);
}

DownloadEnqueueResult EnqueueGameDownload(const sync::RemoteGame& remote,
                                          const std::string& cover_path,
                                          bool front) {
    ManagerState& st = State();
    if (st.shutting_down || SyncSvc() == nullptr) {
        return {};
    }
    DownloadRecord rec;
    rec.key = GameDownloadKey(remote.system, remote.name);
    rec.kind = DownloadKind::Game;
    rec.title = CleanTitleFor(remote);
    rec.subtitle = SystemName(remote.system);
    rec.source = GameSourceLabel(remote);
    rec.cover_path = cover_path;
    rec.system = remote.system;
    rec.bytes_total = remote.size;
    rec.status_text = "Queued";

    const bool was_idle = !st.active_job && !st.queue.Active() && !st.queue.QueuePaused();
    const DownloadEnqueueResult res = st.queue.Enqueue(rec, front);
    if (res.added) {
        Payload payload;
        payload.kind = DownloadKind::Game;
        payload.remote = remote;
        payload.system = remote.system;
        st.payloads[res.uid] = std::move(payload);
        st.pending_jobs[res.uid] = MakePlaceholderJob(rec);
    }
    if (front && res.uid != 0 && st.active_uid != res.uid) {
        PromoteToFrontAndStart(st, res.uid);
        FinishEnqueueToast(rec, res, true);
    } else {
        if (was_idle && res.added) {
            StartNextIfIdle(st);
        }
        FinishEnqueueToast(rec, res, was_idle && res.added);
    }
    return res;
}

DownloadEnqueueResult EnqueueConsoleDownload(const std::string& system,
                                             const std::string& name,
                                             const std::string& done_verb,
                                             bool is_update,
                                             const std::string& core_id,
                                             bool front) {
    ManagerState& st = State();
    if (st.shutting_down || Svc().plugins == nullptr) {
        return {};
    }
    DownloadRecord rec;
    rec.key = ConsoleDownloadKey(system);
    rec.kind = is_update ? DownloadKind::ConsoleUpdate : DownloadKind::ConsoleInstall;
    rec.title = name.empty() ? SystemName(system) : name;
    rec.subtitle = is_update ? "Console update" : "Console core";
    if (const auto console = Svc().plugins->FindConsole(system)) {
        rec.source = console->source.empty() ? std::string("Official plugins") : console->source;
        if (!console->engine_name.empty()) {
            rec.subtitle = console->engine_name + (is_update ? " update" : "");
        }
    } else {
        rec.source = "Official plugins";
    }
    rec.system = system;
    rec.status_text = "Queued";

    const bool was_idle = !st.active_job && !st.queue.Active() && !st.queue.QueuePaused();
    const DownloadEnqueueResult res = st.queue.Enqueue(rec, front);
    if (res.added) {
        Payload payload;
        payload.kind = rec.kind;
        payload.system = system;
        payload.core_id = core_id;
        payload.done_verb = done_verb.empty() ? (is_update ? "updated" : "installed") : done_verb;
        st.payloads[res.uid] = std::move(payload);
        st.pending_jobs[res.uid] = MakePlaceholderJob(rec);
    }
    if (front && res.uid != 0 && st.active_uid != res.uid) {
        PromoteToFrontAndStart(st, res.uid);
        FinishEnqueueToast(rec, res, true);
    } else {
        if (was_idle && res.added) {
            StartNextIfIdle(st);
        }
        FinishEnqueueToast(rec, res, was_idle && res.added);
    }
    return res;
}

DownloadEnqueueResult EnqueuePluginDownload(const std::string& plugin_id,
                                            bool consent,
                                            bool is_update,
                                            bool front) {
    ManagerState& st = State();
    if (st.shutting_down || FeatureHostSvc() == nullptr) {
        return {};
    }
    plugins::FeaturePlugin plugin;
    if (!FindFeaturePlugin(plugin_id, plugin)) {
        return {};
    }
    DownloadRecord rec;
    rec.key = PluginDownloadKey(plugin_id);
    rec.kind = is_update ? DownloadKind::PluginUpdate : DownloadKind::PluginInstall;
    rec.title = plugin.name;
    rec.subtitle = is_update ? "Plugin update" : "Plugin";
    rec.source = plugin.source_name.empty() ? std::string("Official plugins") : plugin.source_name;
    rec.cover_path = PathToUtf8(plugin.icon);
    rec.plugin_id = plugin_id;
    rec.status_text = "Queued";

    const bool was_idle = !st.active_job && !st.queue.Active() && !st.queue.QueuePaused();
    const DownloadEnqueueResult res = st.queue.Enqueue(rec, front);
    if (res.added) {
        Payload payload;
        payload.kind = rec.kind;
        payload.plugin_id = plugin_id;
        payload.consent = consent;
        payload.done_verb = is_update ? "updated" : "installed";
        st.payloads[res.uid] = std::move(payload);
        st.pending_jobs[res.uid] = MakePlaceholderJob(rec);
    }
    if (front && res.uid != 0 && st.active_uid != res.uid) {
        PromoteToFrontAndStart(st, res.uid);
        FinishEnqueueToast(rec, res, true);
    } else {
        if (was_idle && res.added) {
            StartNextIfIdle(st);
        }
        FinishEnqueueToast(rec, res, was_idle && res.added);
    }
    return res;
}

std::size_t QueueAllUpdates() {
    const std::vector<PendingUpdate> updates = ListPendingUpdates();
    std::size_t queued = 0;
    std::size_t needs_review = 0;
    for (const PendingUpdate& update : updates) {
        if (update.queued_or_active) {
            continue;
        }
        if (update.is_console) {
            const auto res = EnqueueConsoleDownload(update.id, update.name, "updated", true);
            if (res.added) {
                ++queued;
            }
        } else if (update.needs_consent) {
            ++needs_review;
        } else {
            const auto res = EnqueuePluginDownload(update.id, false, true);
            if (res.added) {
                ++queued;
            }
        }
    }
    if (Svc().stage) {
        if (queued > 0 && needs_review > 0) {
            Svc().stage->Toast(std::format("Queued {} update{}. {} plugin{} need permission review.",
                                           queued, queued == 1 ? "" : "s", needs_review,
                                           needs_review == 1 ? "s" : ""),
                               4.5f);
        } else if (needs_review > 0 && queued == 0) {
            Svc().stage->Toast(needs_review == 1 ? std::string("1 plugin update needs permission review.")
                                                 : std::format("{} plugin updates need permission review.",
                                                               needs_review),
                               4.0f);
        }
    }
    return queued;
}

std::uint64_t DownloadsRevision() {
    return State().queue.Revision();
}

DownloadsOverview GetDownloadsOverview() {
    const ManagerState& st = State();
    DownloadsOverview out;
    out.queue_paused = st.queue.QueuePaused();
    if (const auto& active = st.queue.Active()) {
        out.has_active = true;
        out.active_count = 1;
        out.active_progress = active->progress;
    }
    for (const DownloadRecord& item : st.queue.Pending()) {
        if (item.state == DownloadState::Paused) {
            ++out.paused_count;
        } else {
            ++out.queued_count;
        }
    }
    out.speed_bps = st.queue.CurrentSpeedBps();
    for (const PendingUpdate& update : ListPendingUpdates()) {
        if (!update.queued_or_active) {
            ++out.updates_available;
        }
    }
    return out;
}

DownloadsSnapshot GetDownloadsSnapshot() {
    const ManagerState& st = State();
    DownloadsSnapshot snap;
    snap.active = st.queue.Active();
    snap.pending = st.queue.Pending();
    snap.history = st.queue.History();
    snap.speed_history = st.queue.SpeedHistory();
    snap.current_speed_bps = st.queue.CurrentSpeedBps();
    snap.peak_speed_bps = st.queue.PeakSpeedBps();
    snap.total_session_bytes = st.queue.TotalSessionBytes();
    snap.remaining_bytes = st.queue.RemainingBytes();
    snap.active_eta_seconds = st.queue.ActiveEtaSeconds();
    snap.queue_paused = st.queue.QueuePaused();
    return snap;
}

std::optional<DownloadRecord> FindDownload(std::string_view key) {
    if (const DownloadRecord* rec = State().queue.FindActiveOrPending(key)) {
        return *rec;
    }
    return std::nullopt;
}

int DownloadQueuePosition(std::string_view key) {
    return State().queue.QueuePosition(key);
}

JobPtr ActiveDownloadJobForKey(std::string_view key) {
    ManagerState& st = State();
    if (const auto& active = st.queue.Active(); active && active->key == key) {
        return st.active_job;
    }
    for (const DownloadRecord& rec : st.queue.Pending()) {
        if (rec.key == key) {
            if (const auto it = st.pending_jobs.find(rec.uid); it != st.pending_jobs.end()) {
                return it->second;
            }
        }
    }
    return {};
}

std::vector<PendingUpdate> ListPendingUpdates() {
    std::vector<PendingUpdate> out;
    const ManagerState& st = State();
    if (Svc().plugins != nullptr) {
        for (const plugins::Console& console : Svc().plugins->Consoles()) {
            if (!console.update_available) {
                continue;
            }
            PendingUpdate item;
            item.is_console = true;
            item.id = console.id;
            item.name = console.name;
            item.subtitle = !console.engine_name.empty() ? (console.engine_name + " update") : std::string("Console update");
            item.source = console.source.empty() ? std::string("Official plugins") : console.source;
            item.queued_or_active = st.queue.FindActiveOrPending(ConsoleDownloadKey(console.id)) != nullptr;
            out.push_back(std::move(item));
        }
    }
    if (plugins::FeatureHost* host = FeatureHostSvc()) {
        for (const plugins::FeaturePlugin& plugin : host->Plugins()) {
            if (!plugin.installed || !plugin.update_available) {
                continue;
            }
            PendingUpdate item;
            item.is_console = false;
            item.id = plugin.id;
            item.name = plugin.name;
            item.subtitle = plugin.version.empty() ? std::string("Plugin update")
                                                   : std::format("Plugin update ({})", plugin.version);
            item.source = plugin.source_name.empty() ? std::string("Official plugins") : plugin.source_name;
            item.icon_path = PathToUtf8(plugin.icon);
            item.needs_consent = plugin.needs_consent;
            item.queued_or_active = st.queue.FindActiveOrPending(PluginDownloadKey(plugin.id)) != nullptr;
            out.push_back(std::move(item));
        }
    }
    return out;
}

bool IsCheckingUpdates() {
    const ManagerState& st = State();
    return st.check_updates_job && !st.check_updates_job->Finished();
}

void CheckForUpdates() {
    ManagerState& st = State();
    if (st.shutting_down || Svc().plugins == nullptr || IsCheckingUpdates()) {
        return;
    }
    st.check_updates_job = Svc().plugins->Refresh();
    RebuildTop();
}

bool PauseDownload(std::uint64_t uid) {
    ManagerState& st = State();
    if (st.active_job && st.active_uid == uid) {
        st.stop_mode = ActiveStopMode::PauseItem;
        st.active_job->Cancel();
        RebuildTop();
        return true;
    }
    if (st.queue.PausePending(uid)) {
        SyncPlaceholderMessage(st, uid);
        RebuildTop();
        return true;
    }
    return false;
}

bool ResumeDownload(std::uint64_t uid) {
    ManagerState& st = State();
    if (!st.queue.ResumePending(uid)) {
        return false;
    }
    SyncAllPlaceholderMessages(st);
    StartNextIfIdle(st);
    RebuildTop();
    return true;
}

bool DownloadNow(std::uint64_t uid) {
    ManagerState& st = State();
    if (st.active_uid == uid && st.active_job) {
        return false;
    }
    if (st.queue.FindByUid(uid) == nullptr) {
        return false;
    }
    PromoteToFrontAndStart(st, uid);
    return true;
}

bool MoveDownloadUp(std::uint64_t uid) {
    if (!State().queue.MoveUp(uid)) {
        return false;
    }
    RebuildTop();
    return true;
}

bool MoveDownloadDown(std::uint64_t uid) {
    if (!State().queue.MoveDown(uid)) {
        return false;
    }
    RebuildTop();
    return true;
}

bool CancelDownload(std::uint64_t uid) {
    ManagerState& st = State();
    if (st.active_job && st.active_uid == uid) {
        st.stop_mode = ActiveStopMode::CancelItem;
        st.active_job->Cancel();
        RebuildTop();
        return true;
    }
    if (st.queue.RemovePendingOrHistory(uid)) {
        st.pending_jobs.erase(uid);
        st.payloads.erase(uid);
        RebuildTop();
        return true;
    }
    return false;
}

bool CancelDownloadByKey(std::string_view key) {
    const std::optional<DownloadRecord> rec = FindDownload(key);
    if (!rec) {
        return false;
    }
    return CancelDownload(rec->uid);
}

bool RetryDownload(std::uint64_t uid) {
    ManagerState& st = State();
    if (!st.queue.RetryHistory(uid)) {
        return false;
    }
    if (const DownloadRecord* rec = st.queue.FindByUid(uid)) {
        st.pending_jobs[uid] = MakePlaceholderJob(*rec);
    }
    StartNextIfIdle(st);
    RebuildTop();
    return true;
}

void PauseAllDownloads() {
    ManagerState& st = State();
    st.queue.PauseAll();
    if (st.active_job) {
        st.stop_mode = ActiveStopMode::PauseAll;
        st.active_job->Cancel();
    }
    RebuildTop();
}

void ResumeAllDownloads() {
    ManagerState& st = State();
    st.queue.ResumeAll();
    SyncAllPlaceholderMessages(st);
    StartNextIfIdle(st);
    RebuildTop();
}

void ClearDownloadHistory() {
    ManagerState& st = State();
    std::vector<std::uint64_t> ids;
    for (const DownloadRecord& rec : st.queue.History()) {
        ids.push_back(rec.uid);
    }
    st.queue.ClearHistory();
    for (std::uint64_t uid : ids) {
        st.payloads.erase(uid);
    }
    RebuildTop();
}

DEN_REGISTER_FRAME(PumpDownloads);
DEN_REGISTER_SHUTDOWN(ShutdownDownloads);

} // namespace den::app
