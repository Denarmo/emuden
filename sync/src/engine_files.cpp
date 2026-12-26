// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// The conflict copies, the state the pages show, and games: the remote list and downloads
// into the games folder, which joins the library.

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <system_error>
#include <thread>

#include "den/base/files.h"
#include "den/base/hash.h"
#include "den/base/json.h"
#include "den/base/log.h"
#include "den/library/library.h"
#include "den/library/names.h"
#include "engine_impl.h"

namespace den::sync {

namespace fs = std::filesystem;

namespace {

bool IsIndex(const std::string& name) {
    const std::string lower = ToLower(name);
    return lower.ends_with(".cue") || lower.ends_with(".m3u") || lower.ends_with(".gdi") || lower.ends_with(".ccd");
}

// yyyymmdd-hhmmss in UTC, from the days since 1970 (H. Hinnant's civil_from_days).
std::string Stamp(std::int64_t unix_seconds) {
    const std::int64_t days = unix_seconds >= 0 ? unix_seconds / 86400 : (unix_seconds - 86399) / 86400;
    const std::int64_t seconds = unix_seconds - days * 86400;
    const std::int64_t z = days + 719468;
    const std::int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const std::int64_t doe = z - era * 146097;
    const std::int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const std::int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const std::int64_t mp = (5 * doy + 2) / 153;
    const std::int64_t day = doy - (153 * mp + 2) / 5 + 1;
    const std::int64_t month = mp < 10 ? mp + 3 : mp - 9;
    const std::int64_t year = yoe + era * 400 + (month <= 2 ? 1 : 0);
    char text[32];
    std::snprintf(text, sizeof(text), "%04d%02d%02d-%02d%02d%02d", static_cast<int>(year), static_cast<int>(month),
                  static_cast<int>(day), static_cast<int>(seconds / 3600), static_cast<int>(seconds / 60 % 60),
                  static_cast<int>(seconds % 60));
    return text;
}

std::string FormatBytes(double bytes) {
    const double mib = bytes / (1024.0 * 1024.0);
    char buf[32];
    if (mib >= 1024.0) {
        std::snprintf(buf, sizeof(buf), "%.2f GiB", mib / 1024.0);
    } else if (mib >= 1.0) {
        std::snprintf(buf, sizeof(buf), "%.1f MiB", mib);
    } else {
        std::snprintf(buf, sizeof(buf), "%.0f KiB", bytes / 1024.0);
    }
    return buf;
}

std::string ParentDir(std::string_view path) {
    const std::size_t slash = path.rfind('/');
    return slash == std::string_view::npos ? std::string() : ToLower(path.substr(0, slash));
}

fs::path RelAfterCategory(const std::string& path, const std::string& system) {
    const std::size_t first = path.find('/');
    if (first == std::string::npos) {
        return {};
    }
    const std::size_t second = path.find('/', first + 1);
    if (second == std::string::npos) {
        return PathFromUtf8(system);
    }
    return PathFromUtf8(system) / PathFromUtf8(path.substr(second + 1));
}

bool IsBlockedPcSystem(const std::string& system, const std::set<std::string>& pc) {
    if (pc.contains(system)) {
        return true;
    }
    for (const char* blocked :
         {"steam", "pc", "windows", "linux", "macos", "gog", "epic", "heroic", "lutris", "itch", "droiddeck"}) {
        if (system == blocked) {
            return true;
        }
    }
    return false;
}

struct CancelWatcher {
    std::atomic<bool> cancel{false};
    std::mutex mutex;
    std::condition_variable cv;
    bool finished = false;
    std::thread thread;

    CancelWatcher(Job& job, const std::atomic<bool>& engine_stop)
        : thread([this, &job, &engine_stop] {
              std::unique_lock lock(mutex);
              while (!finished) {
                  if (job.CancelRequested() || engine_stop.load()) {
                      cancel.store(true);
                      break;
                  }
                  cv.wait_for(lock, std::chrono::milliseconds(50), [&] { return finished; });
              }
          }) {}

    ~CancelWatcher() {
        {
            std::lock_guard lock(mutex);
            finished = true;
        }
        cv.notify_all();
        if (thread.joinable()) {
            thread.join();
        }
    }
};

} // namespace

void EngineImpl::LoadConflicts() {
    const auto text = ReadTextFile(config_.data_dir / "sync" / "conflicts.json");
    const auto root = text ? ParseJson(*text) : std::nullopt;
    if (!root || root->kind != JsonValue::Kind::Array) {
        return;
    }
    for (const JsonValue& item : root->items) {
        Conflict conflict;
        conflict.path = item.String("path");
        conflict.file = PathFromUtf8(item.String("file"));
        conflict.from = item.String("from");
        conflict.game_id = item.String("game");
        if (const JsonValue* time = item.Find("time")) {
            conflict.time = static_cast<std::int64_t>(time->number);
        }
        if (IsRegularFile(conflict.file)) {
            conflicts_.push_back(std::move(conflict));
        }
    }
}

void EngineImpl::SaveConflicts() const {
    JsonValue list = JsonArray();
    for (const Conflict& conflict : conflicts_) {
        list.items.push_back(JsonObject({{"path", JsonString(conflict.path)},
                                         {"file", JsonString(PathToUtf8(conflict.file))},
                                         {"from", JsonString(conflict.from)},
                                         {"game", JsonString(conflict.game_id)},
                                         {"time", JsonNumber(static_cast<double>(conflict.time))}}));
    }
    std::error_code ec;
    fs::create_directories(config_.data_dir / "sync", ec);
    WriteFileAtomic(config_.data_dir / "sync" / "conflicts.json", WriteJson(list));
}

// The loser keeps the remote file's name with ".conflict-<device>-<yyyymmdd-hhmmss>" (plus -2, -3... on collision).
bool EngineImpl::KeepLoser(const std::string& path, const fs::path& copy, const std::string& from,
                           const std::string& game_id) {
    const std::string copy_hash = Sha256File(copy).value_or("");
    {
        std::lock_guard lock(mutex_);
        if (!copy_hash.empty()) {
            for (const Conflict& existing : conflicts_) {
                if (existing.path == path && Sha256File(existing.file).value_or("") == copy_hash) {
                    std::error_code rm_ec;
                    fs::remove(copy, rm_ec);
                    return false;
                }
            }
        }
    }
    const std::int64_t now = Now();
    const std::string device = SafeFileName(from.empty() ? "device" : from);
    const std::string base_name = path + ".conflict-" + device + "-" + Stamp(now);
    fs::path kept = config_.data_dir / "sync" / "conflicts" / PathFromUtf8(base_name);
    std::error_code ec;
    for (int suffix = 2; fs::exists(kept, ec) && suffix < 1000; ++suffix) {
        kept = config_.data_dir / "sync" / "conflicts" / PathFromUtf8(base_name + "-" + std::to_string(suffix));
    }
    fs::create_directories(kept.parent_path(), ec);
    fs::rename(copy, kept, ec);
    if (ec) {
        fs::copy_file(copy, kept, fs::copy_options::overwrite_existing, ec);
        fs::remove(copy, ec);
    }
    std::lock_guard lock(mutex_);
    conflicts_.push_back({path, kept, from, now, game_id});
    SaveConflicts();
    ++revision_;
    return true;
}

std::vector<Conflict> EngineImpl::Conflicts() const {
    std::lock_guard lock(mutex_);
    return conflicts_;
}

Status EngineImpl::UseConflictFile(const fs::path& file) {
    Conflict conflict;
    {
        std::lock_guard lock(mutex_);
        const auto found = std::find_if(conflicts_.begin(), conflicts_.end(),
                                        [&](const Conflict& c) { return c.file == file; });
        if (found == conflicts_.end()) {
            return Status::Fail("That conflict is gone.");
        }
        conflict = *found;
        if (!conflict.game_id.empty() && conflict.game_id == running_game_) {
            return Status::Fail("Close the game first.");
        }
    }
    const GameIndex games = Games();
    std::unique_lock<std::timed_mutex> held;
    if (!LockFiles(held, &stop_)) {
        return Status::Fail("The app is closing.");
    }
    const auto target = TargetOf(conflict.path, games, config_.data_dir, GamesFolder());
    if (!target) {
        return Status::Fail("This device does not have that game any more.");
    }
    std::error_code ec;
    const fs::path swap = config_.data_dir / "sync" / "conflicts" / "swap.tmp";
    if (CategoryOf(conflict.path) == CONFIG) {
        // On a job: the settings stores lock for every call, as they do for the main thread.
        auto files = MakeConfigFiles();
        for (const LocalItem& item : files->Export(games)) {
            if (item.path == conflict.path) {
                WriteFileAtomic(swap, item.text);
            }
        }
        const Status applied = files->Import(conflict.path, ReadTextFile(conflict.file).value_or(""), games);
        if (!applied.ok) {
            return applied;
        }
    } else {
        fs::create_directories(target->file.parent_path(), ec);
        if (fs::is_regular_file(target->file, ec)) {
            fs::copy_file(target->file, swap, fs::copy_options::overwrite_existing, ec);
        }
        fs::path part = target->file;
        part += ".sync-part";
        fs::copy_file(conflict.file, part, fs::copy_options::overwrite_existing, ec);
        fs::rename(part, target->file, ec);
        if (ec) {
            fs::remove(part, ec);
            return Status::Fail("The file could not be replaced.");
        }
        SetFileTime(target->file, Now()); // newer than the remote one: it goes up next
    }
    fs::remove(conflict.file, ec);
    {
        std::lock_guard lock(mutex_);
        std::erase_if(conflicts_, [&](const Conflict& c) { return c.file == conflict.file; });
        SaveConflicts();
        ++revision_;
    }
    if (fs::is_regular_file(swap, ec)) {
        KeepLoser(conflict.path, swap, config_.device, conflict.game_id);
    }
    Touch();
    return {};
}

Status EngineImpl::UseConflict(std::size_t index) {
    fs::path file;
    {
        std::lock_guard lock(mutex_);
        if (index >= conflicts_.size()) {
            return Status::Fail("That conflict is gone.");
        }
        file = conflicts_[index].file;
    }
    return UseConflictFile(file);
}

void EngineImpl::DismissConflictFile(const fs::path& file) {
    std::lock_guard lock(mutex_);
    const auto found = std::find_if(conflicts_.begin(), conflicts_.end(),
                                    [&](const Conflict& c) { return c.file == file; });
    if (found != conflicts_.end()) {
        std::error_code ec;
        fs::remove(found->file, ec);
        conflicts_.erase(found);
        SaveConflicts();
        ++revision_;
    }
}

void EngineImpl::DismissConflict(std::size_t index) {
    fs::path file;
    {
        std::lock_guard lock(mutex_);
        if (index >= conflicts_.size()) {
            return;
        }
        file = conflicts_[index].file;
    }
    DismissConflictFile(file);
}

SyncState EngineImpl::State() const {
    std::lock_guard lock(mutex_);
    SyncState state = state_;
    state.conflicts = static_cast<int>(conflicts_.size());
    return state;
}

GameSync EngineImpl::GameState(const std::string& game_id) const {
    GameSync out;
    const std::string active = Active();
    if (active.empty()) {
        return out;
    }
    const std::vector<std::string> categories = Categories(active);
    out.active = std::find(categories.begin(), categories.end(), SAVES) != categories.end() ||
                 std::find(categories.begin(), categories.end(), STATES) != categories.end();
    std::lock_guard lock(mutex_);
    if (const auto found = game_synced_.find(game_id); found != game_synced_.end()) {
        out.synced = found->second;
    }
    out.waiting = !game_id.empty() && game_id == running_game_;
    out.conflict = std::any_of(conflicts_.begin(), conflicts_.end(),
                               [&](const Conflict& c) { return c.game_id == game_id; });
    return out;
}

JobPtr EngineImpl::RefreshRemoteGames() {
    if (config_.jobs == nullptr) {
        return {};
    }
    std::weak_ptr<EngineImpl> self = shared_from_this();
    return config_.jobs->Run("Remote games", [self](Job& job) {
        const auto engine = self.lock();
        if (!engine) {
            return Status();
        }
        const std::string id = engine->Active();
        std::vector<RemoteFile> merged_files;
        std::set<std::string> seen_paths;
        std::map<std::string, std::string> lan_host_by_path;

        if (engine->config_.lan_catalog) {
            for (LanRemoteFile& item : engine->config_.lan_catalog(&engine->stop_)) {
                const std::string lower = ToLower(item.file.path);
                if (lower.empty()) {
                    continue;
                }
                lan_host_by_path.try_emplace(lower, item.host_name);
                if (seen_paths.insert(lower).second) {
                    merged_files.push_back(std::move(item.file));
                }
            }
        }

        if (!id.empty()) {
            std::unique_ptr<Provider> provider = engine->MakeProvider(id, &engine->stop_);
            if (!provider) {
                if (merged_files.empty()) {
                    return Status::Fail("The sync plugin is not installed.");
                }
            } else {
                // Listing changes nothing, so it does not wait for a sync run, which can take long
                // while games go up.
                Result<std::vector<RemoteFile>> files = provider->List(std::string(GAMES) + "/");
                if (!files) {
                    if (merged_files.empty()) {
                        return files.status();
                    }
                } else {
                    for (RemoteFile& file : files.value()) {
                        const std::string lower = ToLower(file.path);
                        if (seen_paths.insert(lower).second) {
                            merged_files.push_back(std::move(file));
                        }
                    }
                }
            }
        } else if (!engine->config_.lan_catalog) {
            return Status::Fail("Choose a sync provider first.");
        }

        const std::set<std::string> pc = engine->PcSystems();
        const GameIndex games = engine->Games();
        const fs::path folder = engine->GamesFolder();
        std::map<std::string, std::vector<RemoteFile>> by_system;
        for (RemoteFile& file : merged_files) {
            const std::string lower = ToLower(file.path);
            const std::string system = SystemOf(lower);
            if (CategoryOf(lower) == GAMES && !system.empty() && IsPortablePath(lower) && !IsPcPath(lower, pc)) {
                by_system[system].push_back(std::move(file));
            }
        }
        std::vector<RemoteGame> out;
        for (auto& [system, list] : by_system) {
            std::set<std::string> claimed;
            const auto add = [&](const RemoteFile& lead, std::vector<const RemoteFile*> members) {
                RemoteGame game;
                game.system = system;
                const std::string name = lead.path.substr(lead.path.rfind('/') + 1);
                game.name = PathToUtf8(PathFromUtf8(name).stem());
                game.paths.push_back(lead.path);
                game.size = lead.size;
                if (auto lh = lan_host_by_path.find(ToLower(lead.path)); lh != lan_host_by_path.end()) {
                    game.on_lan = true;
                    game.lan_host = lh->second;
                }
                for (const RemoteFile* member : members) {
                    game.paths.push_back(member->path);
                    game.size += member->size;
                    if (!game.on_lan) {
                        if (auto lh = lan_host_by_path.find(ToLower(member->path)); lh != lan_host_by_path.end()) {
                            game.on_lan = true;
                            game.lan_host = lh->second;
                        }
                    }
                }
                game.present = games.Find(system, game.name) != nullptr ||
                               IsRegularFile(folder / RelAfterCategory(lead.path, system));
                out.push_back(std::move(game));
            };
            // An index (cue, m3u) takes the files whose names start with its own in the same folder.
            for (const RemoteFile& file : list) {
                const std::string name = file.path.substr(file.path.rfind('/') + 1);
                if (!IsIndex(name)) {
                    continue;
                }
                const std::string dir = ParentDir(file.path);
                const std::string stem = ToLower(PathToUtf8(PathFromUtf8(name).stem()));
                std::vector<const RemoteFile*> members;
                for (const RemoteFile& other : list) {
                    const std::string other_name = ToLower(other.path.substr(other.path.rfind('/') + 1));
                    if (&other != &file && !IsIndex(other_name) && ParentDir(other.path) == dir &&
                        other_name.starts_with(stem)) {
                        members.push_back(&other);
                        claimed.insert(other.path);
                    }
                }
                claimed.insert(file.path);
                add(file, members);
            }
            for (const RemoteFile& file : list) {
                if (!claimed.contains(file.path)) {
                    add(file, {});
                }
            }
        }
        std::sort(out.begin(), out.end(), [](const RemoteGame& a, const RemoteGame& b) {
            return a.system != b.system ? a.system < b.system : ToLower(a.name) < ToLower(b.name);
        });
        {
            std::lock_guard lock(engine->mutex_);
            engine->remote_games_ = std::move(out);
        }
        engine->TouchRemoteGames();
        (void)job;
        return Status();
    });
}

std::vector<RemoteGame> EngineImpl::RemoteGames() const {
    std::lock_guard lock(mutex_);
    return remote_games_;
}

JobPtr EngineImpl::StartDownload(const RemoteGame& game) {
    if (config_.jobs == nullptr) {
        return {};
    }
    std::weak_ptr<EngineImpl> self = shared_from_this();
    return config_.jobs->Run("Download " + game.name, [self, game](Job& job) {
        const auto engine = self.lock();
        if (!engine) {
            return Status();
        }
        job.SetMessage("Queued");

        std::atomic<bool> cancel{false};
        std::mutex watch_mutex;
        std::condition_variable watch_cv;
        bool finished = false;
        std::thread watcher([&] {
            std::unique_lock lock(watch_mutex);
            while (!finished) {
                if (job.CancelRequested() || engine->stop_.load()) {
                    cancel.store(true);
                    break;
                }
                watch_cv.wait_for(lock, std::chrono::milliseconds(50), [&] { return finished; });
            }
        });
        struct WatcherJoin {
            std::mutex& m;
            std::condition_variable& cv;
            bool& done;
            std::thread& t;
            ~WatcherJoin() {
                {
                    std::lock_guard lock(m);
                    done = true;
                }
                cv.notify_all();
                t.join();
            }
        } join_guard{watch_mutex, watch_cv, finished, watcher};

        const std::size_t count = game.paths.size();
        std::vector<double> file_done(count, 0.0);
        std::vector<double> file_total(count, 0.0);
        std::vector<double> file_frac(count, -1.0);
        std::mutex progress_mutex;

        const auto on_progress = [&](std::size_t idx, std::size_t total_files, const std::string&, double done,
                                     double total) {
            std::lock_guard lock(progress_mutex);
            if (idx >= file_done.size()) {
                return;
            }
            if (total > 0.0) {
                file_done[idx] = std::clamp(done, 0.0, total);
                file_total[idx] = total;
                file_frac[idx] = file_done[idx] / total;
            } else if (done > 1.0) {
                file_done[idx] = done;
            } else if (done > 0.0) {
                file_frac[idx] = std::clamp(done, 0.0, 1.0);
            }

            double known_total_sum = 0.0;
            bool all_have_total = total_files > 0;
            for (std::size_t i = 0; i < file_total.size(); ++i) {
                if (file_total[i] > 0.0) {
                    known_total_sum += file_total[i];
                } else {
                    all_have_total = false;
                }
            }
            const double overall_total =
                all_have_total ? known_total_sum : std::max(static_cast<double>(game.size), known_total_sum);

            if (overall_total > 0.0) {
                double bytes_done = 0.0;
                bool any_byte_progress = false;
                for (std::size_t i = 0; i < file_done.size(); ++i) {
                    if (file_done[i] > 0.0) {
                        bytes_done += file_done[i];
                        any_byte_progress = true;
                    } else if (file_frac[i] >= 0.0) {
                        const double weight =
                            file_total[i] > 0.0
                                ? file_total[i]
                                : (total_files > 0 ? overall_total / static_cast<double>(total_files) : 0.0);
                        if (weight > 0.0) {
                            bytes_done += file_frac[i] * weight;
                            any_byte_progress = true;
                        }
                    }
                }
                if (any_byte_progress || idx > 0) {
                    const double clamped_done = std::min(bytes_done, overall_total);
                    const float frac = static_cast<float>(std::clamp(clamped_done / overall_total, 0.0, 1.0));
                    job.SetBytes(static_cast<std::uint64_t>(std::max(0.0, clamped_done)),
                                 static_cast<std::uint64_t>(std::max(0.0, overall_total)));
                    job.SetProgress(frac);
                    job.SetMessage(FormatBytes(clamped_done) + " / " + FormatBytes(overall_total));
                    return;
                }
            } else {
                double frac_sum = 0.0;
                bool any_frac = false;
                for (std::size_t i = 0; i < file_frac.size(); ++i) {
                    if (file_frac[i] >= 0.0) {
                        frac_sum += file_frac[i];
                        any_frac = true;
                    }
                }
                if (any_frac && total_files > 0) {
                    job.SetProgress(
                        static_cast<float>(std::clamp(frac_sum / static_cast<double>(total_files), 0.0, 1.0)));
                    job.SetMessage(total_files > 1
                                       ? ("File " + std::to_string(idx + 1) + " of " + std::to_string(total_files))
                                       : "Downloading");
                    return;
                }
            }
            job.SetMessage(total_files > 1 ? ("File " + std::to_string(idx + 1) + " of " + std::to_string(total_files))
                                           : "Connecting\xE2\x80\xA6");
        };

        const Status status = engine->DownloadGameWithProgress(engine->Active(), game.paths, &cancel, on_progress);
        if (status.ok) {
            const std::uint64_t total = job.BytesTotal() > 0 ? job.BytesTotal() : game.size;
            if (total > 0) {
                job.SetBytes(total, total);
            }
            job.SetProgress(1.0f);
            job.SetMessage("Done");
        }
        return status;
    });
}

JobPtr EngineImpl::StartUploadGame(const std::string& system, const fs::path& local_file) {
    if (config_.jobs == nullptr) {
        return {};
    }
    std::weak_ptr<EngineImpl> self = shared_from_this();
    const std::string stem = PathToUtf8(local_file.stem());
    return config_.jobs->Run("Upload " + (stem.empty() ? std::string("game") : stem), [self, system, local_file](Job& job) {
        const auto engine = self.lock();
        if (!engine) {
            return Status();
        }
        job.SetMessage("Queued");

        const std::string id = engine->Active();
        if (id.empty()) {
            return Status::Fail("Choose a sync provider first.");
        }
        const std::string sys = ToLower(system);
        if (sys.empty()) {
            return Status::Fail("Choose a console first.");
        }
        const std::set<std::string> pc = engine->PcSystems();
        const std::string filename = PathToUtf8(local_file.filename());
        const std::string remote_path = std::string(GAMES) + "/" + sys + "/" + filename;
        if (filename.empty() || !IsPortablePath(remote_path) || SystemOf(remote_path) != sys) {
            return Status::Fail("That file name cannot be synced.");
        }
        if (IsBlockedPcSystem(sys, pc) || IsPcPath(remote_path, pc)) {
            return Status::Fail("Games of PC consoles never sync.");
        }
        std::error_code ec;
        if (!fs::is_regular_file(local_file, ec)) {
            return Status::Fail("The game file could not be found.");
        }
        const std::uint64_t size = fs::file_size(local_file, ec);
        if (ec) {
            return Status::Fail("The game file could not be read.");
        }

        CancelWatcher watcher(job, engine->stop_);
        const auto cancelled = [&] { return watcher.cancel.load() || engine->stop_.load(); };
        if (cancelled()) {
            return Status::Fail("cancelled");
        }

        std::unique_ptr<Provider> provider = engine->MakeProvider(id, &watcher.cancel);
        if (!provider) {
            return Status::Fail("The sync plugin is not installed.");
        }

        engine->YieldGames();
        std::unique_lock<std::mutex> run(engine->run_mutex_, std::defer_lock);
        while (!run.try_lock()) {
            if (cancelled()) {
                return Status::Fail("cancelled");
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        if (cancelled()) {
            return Status::Fail("cancelled");
        }

        std::string rev;
        {
            std::lock_guard files(engine->files_mutex_);
            const Journal journal(engine->SyncDir(id) / "journal.json");
            if (const auto found = journal.entries.find(remote_path); found != journal.entries.end()) {
                rev = found->second.rev;
            }
        }

        {
            std::lock_guard lock(engine->mutex_);
            engine->state_.current = remote_path;
            engine->state_.fraction = -1;
            engine->state_.size = size;
        }
        engine->Touch();
        job.SetMessage("Uploading\xE2\x80\xA6");

        std::mutex progress_mutex;
        float max_frac = -1.0f;
        const double total_bytes = static_cast<double>(size);
        const auto on_progress = [&](double done, double total) {
            std::lock_guard lock(progress_mutex);
            const double effective_total = total > 0.0 ? total : total_bytes;
            double bytes_done = done;
            float frac = -1.0f;
            if (total <= 0.0 && done > 0.0 && done <= 1.0) {
                frac = static_cast<float>(std::clamp(done, 0.0, 1.0));
                bytes_done = static_cast<double>(frac) * effective_total;
            } else if (effective_total > 0.0) {
                bytes_done = std::clamp(done, 0.0, effective_total);
                frac = static_cast<float>(std::clamp(bytes_done / effective_total, 0.0, 1.0));
            }
            if (frac < 0.0f) {
                return;
            }
            max_frac = std::max(max_frac, frac);
            job.SetProgress(max_frac);
            {
                std::lock_guard eng_lock(engine->mutex_);
                engine->state_.fraction = max_frac;
                if (effective_total > 0.0) {
                    engine->state_.size = static_cast<std::uint64_t>(effective_total);
                }
                ++engine->revision_;
            }
            if (effective_total > 0.0) {
                const double shown_done = std::clamp(static_cast<double>(max_frac) * effective_total, 0.0, effective_total);
                job.SetMessage(FormatBytes(shown_done) + " / " + FormatBytes(effective_total));
            }
        };

        const std::int64_t modified = FileTime(local_file);
        const Result<std::string> put = provider->Put(remote_path, local_file, rev, modified, on_progress);
        {
            std::lock_guard lock(engine->mutex_);
            engine->state_.current.clear();
            engine->state_.fraction = -1;
            engine->state_.size = 0;
        }
        if (cancelled()) {
            engine->Touch();
            return Status::Fail("cancelled");
        }
        if (!put) {
            engine->Touch();
            return put.status();
        }

        {
            std::lock_guard files(engine->files_mutex_);
            Journal journal(engine->SyncDir(id) / "journal.json");
            journal.entries[remote_path] = {GameHash(size), put.value(), size, engine->Now()};
            journal.deleted.erase(remote_path);
            journal.Save();
        }

        {
            std::lock_guard lock(engine->mutex_);
            if (id == engine->Active()) {
                const std::string game_name = PathToUtf8(local_file.stem());
                bool updated = false;
                for (RemoteGame& g : engine->remote_games_) {
                    const bool path_match =
                        std::find(g.paths.begin(), g.paths.end(), remote_path) != g.paths.end();
                    const bool name_match = g.system == sys && EqualsNoCase(g.name, game_name);
                    if (path_match || name_match) {
                        g.present = true;
                        if (!path_match) {
                            g.paths.push_back(remote_path);
                            g.size += size;
                        } else if (g.paths.size() == 1) {
                            g.size = size;
                        }
                        updated = true;
                        break;
                    }
                }
                if (!updated) {
                    RemoteGame uploaded;
                    uploaded.system = sys;
                    uploaded.name = game_name.empty() ? filename : game_name;
                    uploaded.paths = {remote_path};
                    uploaded.size = size;
                    uploaded.present = true;
                    engine->remote_games_.push_back(std::move(uploaded));
                    std::sort(engine->remote_games_.begin(), engine->remote_games_.end(),
                              [](const RemoteGame& a, const RemoteGame& b) {
                                  return a.system != b.system ? a.system < b.system
                                                              : ToLower(a.name) < ToLower(b.name);
                              });
                }
            }
        }
        engine->TouchRemoteGames();
        job.SetProgress(1.0f);
        job.SetMessage("Done");
        return Status();
    });
}

JobPtr EngineImpl::StartDeleteRemoteGame(const RemoteGame& game) {
    if (config_.jobs == nullptr || game.paths.empty()) {
        return {};
    }
    std::weak_ptr<EngineImpl> self = shared_from_this();
    return config_.jobs->Run("Delete " + game.name, [self, game](Job& job) {
        const auto engine = self.lock();
        if (!engine) {
            return Status();
        }
        job.SetMessage("Queued");

        const std::string id = engine->Active();
        if (id.empty()) {
            return Status::Fail("Choose a sync provider first.");
        }
        const std::set<std::string> pc = engine->PcSystems();
        for (const std::string& path : game.paths) {
            const std::string lower = ToLower(path);
            const std::string sys = SystemOf(lower);
            if (CategoryOf(lower) != GAMES || !IsPortablePath(lower) || sys.empty()) {
                return Status::Fail(path + " is not a game's file");
            }
            if (IsPcPath(lower, pc) || IsBlockedPcSystem(sys, pc)) {
                return Status::Fail("Games of PC consoles never sync.");
            }
        }

        CancelWatcher watcher(job, engine->stop_);
        const auto cancelled = [&] { return watcher.cancel.load() || engine->stop_.load(); };
        if (cancelled()) {
            return Status::Fail("cancelled");
        }

        std::unique_ptr<Provider> provider = engine->MakeProvider(id, &watcher.cancel);
        if (!provider) {
            return Status::Fail("The sync plugin is not installed.");
        }

        engine->YieldGames();
        std::unique_lock<std::mutex> run(engine->run_mutex_, std::defer_lock);
        while (!run.try_lock()) {
            if (cancelled()) {
                return Status::Fail("cancelled");
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        if (cancelled()) {
            return Status::Fail("cancelled");
        }

        job.SetMessage("Deleting\xE2\x80\xA6");
        const std::size_t count = game.paths.size();
        for (std::size_t i = 0; i < count; ++i) {
            if (cancelled()) {
                std::lock_guard lock(engine->mutex_);
                engine->state_.current.clear();
                engine->state_.fraction = -1;
                engine->state_.size = 0;
                engine->Touch();
                return Status::Fail("cancelled");
            }
            const std::string& path = game.paths[i];
            {
                std::lock_guard lock(engine->mutex_);
                engine->state_.current = path;
                engine->state_.fraction = static_cast<float>(i) / static_cast<float>(count);
                engine->state_.size = 0;
            }
            engine->Touch();
            const Status del = provider->Delete(path);
            if (cancelled()) {
                std::lock_guard lock(engine->mutex_);
                engine->state_.current.clear();
                engine->state_.fraction = -1;
                engine->state_.size = 0;
                engine->Touch();
                return Status::Fail("cancelled");
            }
            if (!del.ok) {
                std::lock_guard lock(engine->mutex_);
                engine->state_.current.clear();
                engine->state_.fraction = -1;
                engine->state_.size = 0;
                engine->Touch();
                return del;
            }
            job.SetProgress(static_cast<float>(i + 1) / static_cast<float>(count));
        }

        {
            std::lock_guard lock(engine->mutex_);
            engine->state_.current.clear();
            engine->state_.fraction = -1;
            engine->state_.size = 0;
        }

        const GameIndex games = engine->Games();
        const fs::path folder = engine->GamesFolder();
        {
            std::lock_guard files(engine->files_mutex_);
            Journal journal(engine->SyncDir(id) / "journal.json");
            for (const std::string& path : game.paths) {
                const std::string lower = ToLower(path);
                const std::string sys = SystemOf(lower);
                const bool local_present =
                    games.Find(sys, game.name) != nullptr || IsRegularFile(folder / RelAfterCategory(path, sys));
                if (local_present) {
                    if (!journal.entries.contains(path)) {
                        journal.entries[path] = {GameHash(game.size), std::string(), game.size, engine->Now()};
                    }
                    journal.deleted.erase(path);
                } else {
                    journal.entries.erase(path);
                    journal.deleted.erase(path);
                }
            }
            journal.Save();
        }

        {
            std::lock_guard lock(engine->mutex_);
            if (id == engine->Active()) {
                std::erase_if(engine->remote_games_, [&](const RemoteGame& remote) {
                    if (EqualsNoCase(remote.system, game.system) && EqualsNoCase(remote.name, game.name)) {
                        return true;
                    }
                    return std::any_of(remote.paths.begin(), remote.paths.end(), [&](const std::string& p) {
                        return std::find(game.paths.begin(), game.paths.end(), p) != game.paths.end();
                    });
                });
            }
        }
        engine->TouchRemoteGames();
        job.SetProgress(1.0f);
        job.SetMessage("Deleted");
        return Status();
    });
}

void EngineImpl::MarkLocalGameDeleted(const std::string& system, const std::string& name) {
    if (system.empty() || name.empty()) {
        return;
    }
    const std::string key = library::MatchKey(name);
    const std::string cleaned = library::CleanDisplayName(name);
    bool changed = false;
    {
        std::lock_guard lock(mutex_);
        for (RemoteGame& g : remote_games_) {
            if (!EqualsNoCase(g.system, system) || !g.present) {
                continue;
            }
            bool matches = EqualsNoCase(g.name, name) || (!cleaned.empty() && EqualsNoCase(g.name, cleaned)) ||
                           EqualsNoCase(library::CleanDisplayName(g.name), name);
            if (!matches && !key.empty() && library::MatchKey(g.name) == key) {
                matches = true;
            }
            if (!matches) {
                for (const std::string& path : g.paths) {
                    const std::string stem = PathToUtf8(PathFromUtf8(path).stem());
                    if (EqualsNoCase(stem, name)) {
                        matches = true;
                        break;
                    }
                }
            }
            if (matches) {
                g.present = false;
                changed = true;
            }
        }
    }
    if (changed) {
        TouchRemoteGames();
    }
}

Status EngineImpl::DownloadGame(const std::string& provider_id, const std::vector<std::string>& paths,
                                const std::atomic<bool>* cancel) {
    return DownloadGameWithProgress(provider_id, paths, cancel, {});
}

Status EngineImpl::DownloadGameWithProgress(const std::string& provider_id, const std::vector<std::string>& paths,
                                            const std::atomic<bool>* cancel, const DownloadProgress& on_progress) {
    const std::atomic<bool>* stop_flag = cancel != nullptr ? cancel : &stop_;
    const auto cancelled = [&] { return stop_flag->load() || stop_.load(); };
    if (cancelled()) {
        return Status::Fail("cancelled");
    }
    const std::set<std::string> pc = PcSystems();
    const fs::path folder = GamesFolder();
    std::set<std::string> systems;
    for (const std::string& path : paths) {
        const std::string lower = ToLower(path);
        const std::string sys = SystemOf(lower);
        if (CategoryOf(lower) != GAMES || !IsPortablePath(lower) || sys.empty()) {
            return Status::Fail(path + " is not a game's file");
        }
        if (IsPcPath(lower, pc)) {
            return Status::Fail("Games of PC consoles never sync.");
        }
        systems.insert(sys);
    }
    std::unique_ptr<Provider> provider;
    auto ensure_provider = [&]() -> Provider* {
        if (!provider && !provider_id.empty()) {
            provider = MakeProvider(provider_id, stop_flag);
        }
        return provider.get();
    };
    if (!config_.lan_download && !ensure_provider()) {
        return Status::Fail("The sync plugin is not installed.");
    }
    YieldGames();
    std::unique_lock<std::mutex> run(run_mutex_, std::defer_lock);
    while (!run.try_lock()) {
        if (cancelled()) {
            return Status::Fail("cancelled");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    if (cancelled()) {
        return Status::Fail("cancelled");
    }
    // A game from the library is never uploaded back: the journal knows it from here on.
    for (std::size_t i = 0; i < paths.size(); ++i) {
        if (cancelled()) {
            std::lock_guard lock(mutex_);
            state_.current.clear();
            state_.fraction = -1;
            state_.size = 0;
            return Status::Fail("cancelled");
        }
        const std::string& path = paths[i];
        // games/<system>/<file> lands as <games folder>/<system>/<file>: never in a folder
        // the user's own games are in.
        const fs::path target = folder / RelAfterCategory(path, SystemOf(ToLower(path)));
        std::error_code ec;
        fs::create_directories(target.parent_path(), ec);
        fs::path part = target;
        part += ".sync-part";
        {
            std::lock_guard lock(mutex_);
            state_.current = path;
            state_.fraction = -1;
            state_.size = 0;
        }
        Touch();
        if (on_progress) {
            on_progress(i, paths.size(), path, 0.0, 0.0);
        }
        auto forward_progress = [&](double done, double total) {
            {
                std::lock_guard lock(mutex_);
                state_.fraction =
                    total > 0 ? static_cast<float>(done / total) : done <= 1 ? static_cast<float>(done) : -1;
                if (total > 0) {
                    state_.size = static_cast<std::uint64_t>(total);
                }
                ++revision_;
            }
            if (on_progress) {
                on_progress(i, paths.size(), path, done, total);
            }
        };

        Status got = Status::Fail("Not available on LAN or cloud.");
        bool got_from_lan = false;
        if (config_.lan_download) {
            const Result<bool> lan_res = config_.lan_download(path, part, stop_flag, forward_progress);
            if (lan_res.ok() && lan_res.value()) {
                got = Status{};
                got_from_lan = true;
            } else if (!lan_res.ok()) {
                got = lan_res.status();
            }
        }
        if (!got_from_lan && !cancelled()) {
            if (Provider* p = ensure_provider()) {
                got = p->Get(path, part, forward_progress);
            } else if (got.ok) {
                got = Status::Fail("The game is not available from LAN hosts.");
            }
        }
        if (cancelled()) {
            fs::remove(part, ec);
            {
                std::lock_guard lock(mutex_);
                state_.current.clear();
                state_.fraction = -1;
                state_.size = 0;
            }
            Touch();
            return Status::Fail("cancelled");
        }
        if (got.ok) {
            fs::rename(part, target, ec);
        }
        if (got.ok && !ec) {
            const std::uint64_t size = fs::file_size(target, ec);
            if (!provider_id.empty()) {
                std::lock_guard files(files_mutex_);
                Journal journal(SyncDir(provider_id) / "journal.json");
                journal.entries[path] = {GameHash(size), std::string(), size, Now()};
                journal.Save();
            }
            if (on_progress) {
                on_progress(i, paths.size(), path, static_cast<double>(size), static_cast<double>(size));
            }
        }
        if (!got.ok || ec) {
            fs::remove(part, ec);
            {
                std::lock_guard lock(mutex_);
                state_.current.clear();
                state_.fraction = -1;
                state_.size = 0;
            }
            Touch();
            return Status::Fail(got.ok ? "The game could not be written." : got.error);
        }
    }
    {
        std::lock_guard lock(mutex_);
        state_.current.clear();
        state_.fraction = -1;
        state_.size = 0;
        for (RemoteGame& g : remote_games_) {
            if (!g.paths.empty() && std::all_of(g.paths.begin(), g.paths.end(), [&](const std::string& p) {
                    return std::find(paths.begin(), paths.end(), p) != paths.end();
                })) {
                g.present = true;
            }
        }
    }
    Touch();
    // Each console's folder joins the library with its console set, then a scan finds them.
    if (config_.library != nullptr && config_.jobs != nullptr) {
        library::Library* library = config_.library;
        config_.jobs->PostToMain([library, folder, systems] {
            const std::vector<library::Folder> known = library->Folders();
            for (const std::string& system : systems) {
                const std::string path = PathToUtf8(folder / PathFromUtf8(system));
                const bool present = std::any_of(known.begin(), known.end(),
                                                 [&](const library::Folder& f) { return f.path == path; });
                if (!present) {
                    if (const Status added = library->AddFolder(path, system); !added) {
                        log::Warn("sync", "{} did not join the library: {}", path, added.error);
                    }
                }
            }
            library->Scan();
        });
    }
    return {};
}

std::string FormatBytes(double bytes) {
    const double mib = bytes / (1024.0 * 1024.0);
    char buf[32];
    if (mib >= 1024.0) {
        std::snprintf(buf, sizeof(buf), "%.2f GiB", mib / 1024.0);
    } else if (mib >= 1.0) {
        std::snprintf(buf, sizeof(buf), "%.1f MiB", mib);
    } else {
        std::snprintf(buf, sizeof(buf), "%.0f KiB", bytes / 1024.0);
    }
    return buf;
}

std::string ParentDir(std::string_view path) {
    const std::size_t slash = path.rfind('/');
    return slash == std::string_view::npos ? std::string() : ToLower(path.substr(0, slash));
}

fs::path RelAfterCategory(const std::string& path, const std::string& system) {
    const std::size_t first = path.find('/');
    if (first == std::string::npos) {
        return {};
    }
    const std::size_t second = path.find('/', first + 1);
    if (second == std::string::npos) {
        return PathFromUtf8(system);
    }
    return PathFromUtf8(system) / PathFromUtf8(path.substr(second + 1));
}

bool IsBlockedPcSystem(const std::string& system, const std::set<std::string>& pc) {
    if (pc.contains(system)) {
        return true;
    }
    for (const char* blocked :
         {"steam", "pc", "windows", "linux", "macos", "gog", "epic", "heroic", "lutris", "itch", "droiddeck"}) {
        if (system == blocked) {
            return true;
        }
    }
    return false;
}

struct CancelWatcher {
    std::atomic<bool> cancel{false};
    std::mutex mutex;
    std::condition_variable cv;
    bool finished = false;
    std::thread thread;

    CancelWatcher(Job& job, const std::atomic<bool>& engine_stop)
        : thread([this, &job, &engine_stop] {
              std::unique_lock lock(mutex);
              while (!finished) {
                  if (job.CancelRequested() || engine_stop.load()) {
                      cancel.store(true);
                      break;
                  }
                  cv.wait_for(lock, std::chrono::milliseconds(50), [&] { return finished; });
              }
          }) {}

    ~CancelWatcher() {
        {
            std::lock_guard lock(mutex);
            finished = true;
        }
        cv.notify_all();
        if (thread.joinable()) {
            thread.join();
        }
    }
};

} // namespace den::sync
