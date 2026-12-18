// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// The sync engine (docs/sync.md, section 3): which provider is active, what syncs, when a
// run starts, its status, the conflicts it kept, and games downloaded on request. The app
// creates one (app/screens/sync) and hands its link to the feature host.

#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "den/base/jobs.h"
#include "den/base/result.h"
#include "den/library/library.h"
#include "den/sync/provider.h"

namespace den::store {
class Settings;
}
namespace den::system {
class SettingsStore;
}
namespace den::plugins {
class Host;
class FeatureHost;
class SyncLink;
} // namespace den::plugins

namespace den::sync {

struct ProviderInfo {
    std::string id, name;
    std::vector<std::string> categories; // what the plugin offers
};

/// What the sync page and den.sync.status() show.
struct SyncState {
    bool running = false;
    std::int64_t last_sync = 0; // the end of the last run that reached the provider
    int done = 0, total = 0;    // files of the current (or last) run
    int uploaded = 0, downloaded = 0;
    int conflicts = 0;
    int waiting = 0;            // files of a running game, left for when it ends
    std::string current;        // the file being moved
    float fraction = -1;        // of it, negative when unknown
    std::uint64_t size = 0;     // of it, bytes; 0 when unknown
    /// The run is past saves, states, settings and BIOS files: it uploads games now, which
    /// stops when a game starts or the app ends, and goes on in the next run.
    bool games_pass = false;
    int games_done = 0, games_total = 0;
    std::vector<std::string> errors;
};

/// Policy used when a file changed on both this device and the remote store during a run.
enum class ConflictPolicy {
    NewerWins,
    KeepLocal,
    KeepOnline,
    AlwaysAsk,
};

/// A file that lost a conflict, kept under <data>/sync/conflicts.
struct Conflict {
    std::string path;           // portable name
    std::filesystem::path file; // the kept copy
    std::string from;           // the device it came from: its name, or "another device"
    std::int64_t time = 0;
    std::string game_id;
};

/// A game the provider has and this device may download.
struct RemoteGame {
    std::string system, name;
    std::vector<std::string> paths; // the index file first, then its members
    std::uint64_t size = 0;
    bool present = false;           // this device has it already
    bool on_lan = false;            // available from an EmuDEN PC host on the local network
    std::string lan_host;           // friendly name of the LAN host serving this game
};

struct LanRemoteFile {
    RemoteFile file;
    std::string host_name;
};

using LanCatalogFn = std::function<std::vector<LanRemoteFile>(const std::atomic<bool>* cancel)>;
using LanDownloadFn = std::function<Result<bool>(
    const std::string& portable_path,
    const std::filesystem::path& dest_part,
    const std::atomic<bool>* cancel,
    const std::function<void(double done, double total)>& on_progress)>;

/// What the game's details page says about its saves.
struct GameSync {
    bool active = false;     // a provider syncs saves or states on this device
    std::int64_t synced = 0; // the last time one of its files was synced, 0 = never
    bool conflict = false;
    bool waiting = false;    // it runs: its files sync when the session ends
};

/// What a game's check before it starts found (docs/sync.md, section 3.3).
struct GameCheck {
    bool reached = false;   // the provider answered
    int downloaded = 0;     // changed only online: taken, without asking
    int waiting = 0;        // changed only here: they go up when the game ends
    /// Changed on both sides since the last sync: the user chooses (ResolveGame).
    std::vector<std::string> conflicts;
    std::string online_device;     // where the online copies came from; "" when not known
    std::int64_t online_time = 0;  // the newest online copy of them, Unix seconds
    std::int64_t local_time = 0;   // the newest copy of them here
    std::string error;
};

/// A game's own sync while it goes on: the check before it starts, or its files going up
/// after it ended.
struct GameTransfer {
    std::string game_id;     // "" when none goes on
    int done = 0, total = 0; // its files
    std::string current;     // the file being moved
    float fraction = -1;     // of it, negative when unknown
    std::uint64_t size = 0;
};

/// Ends a game's check early (the user skipped it, or it took too long): once Abandon has
/// returned, the check writes no more files, so the game can start.
class CheckGate {
public:
    void Abandon() {
        std::lock_guard lock(mutex_);
        flag_.store(true);
    }
    bool Abandoned() const {
        return flag_.load();
    }
    const std::atomic<bool>* Flag() const {
        return &flag_;
    }
    /// Runs `write` unless the check was abandoned; false when it was.
    template <typename Fn>
    bool Write(Fn&& write) {
        std::lock_guard lock(mutex_);
        if (flag_.load()) {
            return false;
        }
        write();
        return true;
    }

private:
    std::mutex mutex_;
    std::atomic<bool> flag_{false};
};

struct EngineConfig {
    std::filesystem::path data_dir;
    Jobs* jobs = nullptr;
    store::Settings* settings = nullptr;     // the engine's own settings (sync.*) and config/settings.json
    system::SettingsStore* layers = nullptr; // console and game settings; may be null
    library::Library* library = nullptr;
    plugins::Host* consoles = nullptr;       // which consoles are PC ones; may be null
    plugins::FeatureHost* features = nullptr;
    std::string device;                      // this device's name, for conflict copies and play time
    /// This device's id in play time files; empty: made once and kept in sync.device_id.
    std::string device_id;
    std::function<std::int64_t()> now;       // Unix seconds; default: the clock
    /// Tests: the library's games, and the providers, instead of `library` and `features`.
    std::function<std::vector<library::Entry>()> entries;
    std::vector<ProviderInfo> providers;
    /// Tests: this device's play and where the other devices' goes, instead of `library`.
    std::function<std::map<std::string, library::PlayTotals>()> own_play;
    std::function<void(const std::map<std::string, library::PlayTotals>&)> set_other_play;
    /// Tests: makes the provider instead of the plugin or the folder store.
    std::function<std::unique_ptr<Provider>(const std::string& id)> provider_factory;
    /// Optional local-network ROM catalog & streaming transfer hooks (skip cloud download on LAN).
    LanCatalogFn lan_catalog;
    LanDownloadFn lan_download;
};

class Engine {
public:
    virtual ~Engine() = default;

    virtual std::vector<ProviderInfo> Providers() const = 0;
    virtual std::string Active() const = 0;          // "" when sync is off
    virtual void SetActive(const std::string& id) = 0;
    /// The categories on for the provider on this device (default: what it offers, without bios).
    virtual std::vector<std::string> Categories(const std::string& provider) const = 0;
    virtual void SetCategory(const std::string& provider, const std::string& category, bool on) = 0;
    virtual bool UploadGames() const = 0;
    virtual void SetUploadGames(bool on) = 0;
    virtual std::filesystem::path GamesFolder() const = 0;
    virtual void SetGamesFolder(const std::filesystem::path& folder) = 0;
    virtual int IntervalMinutes() const = 0; // 0: no timer
    virtual void SetIntervalMinutes(int minutes) = 0;
    virtual ConflictPolicy GetConflictPolicy() const {
        return ConflictPolicy::NewerWins;
    }
    virtual void SetConflictPolicy(ConflictPolicy policy) {
        (void)policy;
    }
    /// The folder store of a provider, empty when it uses its own remote.
    virtual std::filesystem::path Folder(const std::string& provider) const = 0;
    virtual Status CheckFolder(const std::filesystem::path& folder) const = 0;
    virtual Status UseFolder(const std::string& provider, const std::filesystem::path& folder) = 0;

    // Triggers. From any thread; a run that is asked for while one goes on follows it.
    virtual void SyncNow() = 0;
    /// A game session ended: that game's saves and states go up at once on a job of their
    /// own (not behind a run's game uploads), then the rest syncs.
    virtual void SyncGame(const std::string& game_id) = 0;
    /// Whether games' saves or states sync on this device.
    virtual bool SyncsSaves() const = 0;
    /// Blocking, before a game starts: its saves and states only, against the remote. What
    /// changed only online comes down; what changed only here waits for the game's end; files
    /// changed on both sides are left for ResolveGame. Waits at most `seconds` for a full run
    /// to give way; `gate` stops it. Never waits for game uploads.
    virtual GameCheck CheckGame(const std::string& game_id, CheckGate& gate, double seconds) = 0;
    /// The user's answer to the conflicts CheckGame found: the online copies (`use_online`) or
    /// this device's, which then go up when the game ends. The other is kept as a conflict copy.
    virtual Status ResolveGame(const std::string& game_id, bool use_online) = 0;
    /// Keeps both copies (online and local saved under Conflicts) while leaving local active.
    virtual Status KeepBothGame(const std::string& game_id) {
        return ResolveGame(game_id, false);
    }
    /// Blocking: one game's saves and states after it ended (SyncGame runs it on a job).
    virtual Status SyncGameOnce(const std::string& game_id, const std::atomic<bool>* cancel) = 0;
    /// The game check (`before`) or the upload after a game ended that goes on now.
    virtual GameTransfer GameProgress(bool before) const = 0;
    /// Games that ended whose saves and states are not up yet (SyncGame's jobs, queued or
    /// running).
    virtual int GameUploadsPending() const = 0;
    /// Main thread, every frame: the timer. `running_game` is the library id of the game
    /// that runs now ("" for none): its files are never replaced while it does.
    virtual void Pump(const std::string& running_game) = 0;
    /// The user deleted a synced file in EmuDEN: the remote copy goes on the next run.
    virtual void NoteDeleted(const std::filesystem::path& local_file) = 0;

    virtual SyncState State() const = 0;
    virtual std::vector<Conflict> Conflicts() const = 0;
    /// "Use this one instead": the kept copy replaces the current file, which is kept instead.
    virtual Status UseConflict(std::size_t index) = 0;
    virtual Status UseConflictFile(const std::filesystem::path& file) {
        const auto list = Conflicts();
        for (std::size_t i = 0; i < list.size(); ++i) {
            if (list[i].file == file) {
                return UseConflict(i);
            }
        }
        return Status::Fail("That conflict is gone.");
    }
    virtual void DismissConflict(std::size_t index) = 0;
    virtual void DismissConflictFile(const std::filesystem::path& file) {
        const auto list = Conflicts();
        for (std::size_t i = 0; i < list.size(); ++i) {
            if (list[i].file == file) {
                DismissConflict(i);
                return;
            }
        }
    }
    virtual GameSync GameState(const std::string& game_id) const = 0;

    /// Lists the active provider's games (a job); RemoteGames() has them when it is done.
    virtual JobPtr RefreshRemoteGames() = 0;
    virtual bool HasLanSource() const {
        return false;
    }
    virtual std::vector<RemoteGame> RemoteGames() const = 0;
    virtual JobPtr StartDownload(const RemoteGame& game) = 0;
    /// Uploads a single local game file into the active provider's `games/<system>/` folder
    /// and updates RemoteGames() immediately when finished.
    virtual JobPtr StartUploadGame(const std::string& system, const std::filesystem::path& local_file) {
        (void)system;
        (void)local_file;
        return {};
    }
    /// Deletes a game's files from the active provider's online library and removes it from
    /// RemoteGames() when finished. Keeps any local copy intact and prevents immediate re-upload.
    virtual JobPtr StartDeleteRemoteGame(const RemoteGame& game) {
        (void)game;
        return {};
    }
    /// Marks matching entries in RemoteGames() as no longer present on this device (after a
    /// local delete) so the cloud copy immediately becomes downloadable again.
    virtual void MarkLocalGameDeleted(const std::string& system, const std::string& name) {
        (void)system;
        (void)name;
    }
    /// Blocking: fetches a game's files from `provider` into the games folder and adds that
    /// folder to the library.
    virtual Status DownloadGame(const std::string& provider, const std::vector<std::string>& paths,
                                const std::atomic<bool>* cancel) = 0;

    /// Blocking: one run now (tests; the app's runs go through the triggers).
    virtual Status RunOnce(const std::vector<std::string>& first_games, const std::atomic<bool>* cancel) = 0;

    /// Grows whenever the state, the conflicts or the settings changed.
    virtual std::uint64_t Revision() const = 0;
    /// Grows only when the cached RemoteGames() list changes (refresh, upload, remote delete,
    /// local delete, or provider change) — never on transfer progress ticks.
    virtual std::uint64_t RemoteGamesRevision() const {
        return 0;
    }
    /// What den.sync of the providers reaches.
    virtual std::shared_ptr<plugins::SyncLink> Link() = 0;
    /// The app ends: provider calls that wait give up, no run starts.
    virtual void Stop() = 0;
};

std::shared_ptr<Engine> CreateEngine(EngineConfig config);

} // namespace den::sync
