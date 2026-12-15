// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <system_error>
#include <utility>

#include "den/base/files.h"
#include "den/base/log.h"
#include "den/base/names.h"
#include "den/library/names.h"
#include "cover_files.h"
#include "hacks_store.h"
#include "library_impl.h"

namespace den::library {

namespace fs = std::filesystem;

namespace {

constexpr std::uint64_t MAX_DELETE_INDEX = 1u << 20;

bool IsProtectedSystem(const std::string& system) {
    const std::string lower = ToLower(system);
    for (const char* blocked : {"steam", "pc", "windows", "linux", "macos", "gog", "epic", "heroic",
                                "lutris", "itch", "droiddeck", "pcstream", "psremote", "android"}) {
        if (lower == blocked) {
            return true;
        }
    }
    return false;
}

bool IsIndexExtension(const fs::path& file) {
    const std::string ext = ToLower(PathToUtf8(file.extension()));
    return ext == ".cue" || ext == ".m3u" || ext == ".gdi" || ext == ".ccd";
}

struct LibraryRuntime {
    std::mutex mutex;
    std::condition_variable idle;
    bool closed = false;
    int active_lookups = 0;
    Artwork* artwork = nullptr;
    const store::Settings* settings = nullptr;
};

std::mutex& RuntimeMapMutex() {
    static std::mutex m;
    return m;
}

std::map<const Library*, std::shared_ptr<LibraryRuntime>>& RuntimeMap() {
    static std::map<const Library*, std::shared_ptr<LibraryRuntime>> map;
    return map;
}

std::shared_ptr<LibraryRuntime> AcquireRuntime(const Library* library) {
    std::lock_guard lock(RuntimeMapMutex());
    const auto it = RuntimeMap().find(library);
    return it != RuntimeMap().end() ? it->second : nullptr;
}

bool NameMatchesEntry(const Entry& entry, const std::string& raw_name, const std::string& display,
                      const std::string& key, int disc) {
    if (EqualsNoCase(entry.original_name, raw_name) || EqualsNoCase(entry.name, display) ||
        EqualsNoCase(entry.name, raw_name)) {
        return true;
    }
    if (!key.empty()) {
        const std::string& entry_source = entry.original_name.empty() ? entry.name : entry.original_name;
        if (MatchKey(entry_source) == key && (entry.disc == disc || entry.disc == 0 || disc == 0)) {
            return true;
        }
    }
    return false;
}

} // namespace

std::string FolderKey(const std::string& path) {
    return PathKey(PathFromUtf8(path));
}

bool IsUnder(const std::string& file, const std::string& folder_key) {
    return IsUnderKey(PathFromUtf8(file), folder_key);
}

void SortByName(std::vector<Entry>& entries) {
    std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) {
        const std::string left = ToLower(a.name);
        const std::string right = ToLower(b.name);
        return left != right ? left < right : a.id < b.id;
    });
}

RealLibrary::RealLibrary(const Config& config)
    : config_(config), dir_(config.data_dir / "library"),
      artwork_(dir_ / "artwork",
               config.offline ? HttpFetcher() : config.http ? config.http : HttpFetcher(PlatformGet),
               config.offline || config.http ? HeaderFetcher() : HeaderFetcher(PlatformGetWithHeaders),
               config.http ? 0 : config.cover_request_interval_ms) {
    const auto saved = LoadSaved(dir_ / "library.json");
    if (saved) {
        saved_ = *saved;
    } else {
        // The first run adds no folder of its own; an earlier app's list is taken over.
        fs::path profile = config.import_profile;
        if (profile.empty()) {
            profile = PathFromUtf8(GetEnv("EMUDEN_IMPORT_PROFILE"));
        }
        if (!profile.empty()) {
            const Status imported = ImportFolders(profile);
            log::Info("library", "import from {}: {}", PathToUtf8(profile),
                      imported ? std::to_string(saved_.folders.size()) + " folders" : imported.error);
        }
        SaveSaved(dir_ / "library.json", saved_);
    }
    entries_ = LoadEntryCache(dir_ / "cache.json");
    for (Entry& entry : entries_) {
        ApplyRecord(entry);
        if (!entry.cover.empty() && !IsRegularFile(PathFromUtf8(entry.cover))) {
            entry.cover.clear();
            entry.placeholder_cover = false;
        }
    }
    SortByName(entries_);
    hacks_ = CreateHacks({this, config.data_dir, [this] { return SystemsCopy(); },
                          [this](Entry entry) { AdoptEntry(std::move(entry)); },
                          [this](const std::string& id) { DropEntry(id); }});
    if (!saved_.folders.empty() && config_.jobs != nullptr) {
        Scan();
    }
    auto runtime = std::make_shared<LibraryRuntime>();
    runtime->artwork = &artwork_;
    runtime->settings = config_.settings;
    std::lock_guard lock(RuntimeMapMutex());
    RuntimeMap()[this] = std::move(runtime);
}

RealLibrary::~RealLibrary() {
    std::shared_ptr<LibraryRuntime> runtime;
    {
        std::lock_guard lock(RuntimeMapMutex());
        if (const auto it = RuntimeMap().find(this); it != RuntimeMap().end()) {
            runtime = std::move(it->second);
            RuntimeMap().erase(it);
        }
    }
    if (runtime) {
        std::unique_lock lock(runtime->mutex);
        runtime->closed = true;
        runtime->idle.wait(lock, [&] { return runtime->active_lookups == 0; });
    }
    if (scan_job_) {
        scan_job_->Cancel();
    }
    std::unique_lock lock(gate_->mutex);
    gate_->closed = true;
    gate_->idle.wait(lock, [&] { return !gate_->running; });
}

std::vector<Folder> RealLibrary::Folders() const {
    std::lock_guard lock(mutex_);
    return saved_.folders;
}

Status RealLibrary::AddFolder(const std::string& path, const std::string& system) {
    const fs::path folder = PathFromUtf8(path).lexically_normal();
    if (path.empty() || !IsDirectory(folder)) {
        return Status::Fail("There is no folder " + path);
    }
    {
        std::lock_guard lock(mutex_);
        if (!system.empty() && systems_.Find(system) == nullptr) {
            return Status::Fail("Unknown console " + system);
        }
        if (!AddFolderLocked(PathToUtf8(folder), system)) {
            return Status::Fail("That folder is already in the library");
        }
        SaveSaved(dir_ / "library.json", saved_);
        ++revision_;
    }
    if (config_.jobs != nullptr) {
        Scan();
    }
    return {};
}

Status RealLibrary::RemoveFolder(const std::string& path) {
    std::lock_guard lock(mutex_);
    const std::string key = FolderKey(path);
    const std::size_t before = saved_.folders.size();
    std::erase_if(saved_.folders, [&](const Folder& f) { return FolderKey(f.path) == key; });
    if (saved_.folders.size() == before) {
        return Status::Fail("That folder is not in the library");
    }
    std::erase_if(entries_, [&](const Entry& entry) { return IsUnder(entry.path, key); });
    SaveSaved(dir_ / "library.json", saved_);
    SaveEntryCache(dir_ / "cache.json", entries_);
    ++revision_;
    return {};
}

Status RealLibrary::DeleteGame(const std::string& id) {
    fs::path primary;
    std::vector<fs::path> to_delete;
    bool deleting_primary = false;
    {
        std::lock_guard lock(mutex_);
        const auto found = std::find_if(entries_.begin(), entries_.end(),
                                        [&](const Entry& entry) { return entry.id == id; });
        if (found == entries_.end()) {
            return Status::Fail("That game is no longer in the library.");
        }
        if (IsProtectedSystem(found->system) || found->path.empty()) {
            return Status::Fail("This game cannot be deleted from EmuDEN.");
        }
        primary = PathFromUtf8(found->path);
        if (IsDirectory(primary)) {
            return Status::Fail("Cannot delete a folder as a game.");
        }

        std::set<std::string> other_keys;
        for (const Entry& other : entries_) {
            if (other.id != id && !other.path.empty()) {
                other_keys.insert(PathKey(PathFromUtf8(other.path)));
            }
        }
        const std::string primary_key = PathKey(primary);
        if (IsRegularFile(primary) && !other_keys.contains(primary_key)) {
            deleting_primary = true;
            to_delete.push_back(primary);
            std::error_code size_ec;
            if (IsIndexExtension(primary) && fs::file_size(primary, size_ec) <= MAX_DELETE_INDEX && !size_ec) {
                const std::string index_text = ToLower(ReadTextFile(primary).value_or(""));
                for (const fs::path& sibling : ListDirectory(primary.parent_path())) {
                    if (sibling == primary || !IsRegularFile(sibling)) {
                        continue;
                    }
                    const std::string name = ToLower(PathToUtf8(sibling.filename()));
                    if (!name.empty() && index_text.find(name) != std::string::npos &&
                        !other_keys.contains(PathKey(sibling))) {
                        to_delete.push_back(sibling);
                    }
                }
            }
        }
    }

    std::error_code ec;
    for (const fs::path& file : to_delete) {
        std::error_code file_ec;
        fs::remove(file, file_ec);
        if (file == primary) {
            ec = file_ec;
        }
    }
    std::error_code exists_ec;
    if (deleting_primary && fs::exists(primary, exists_ec)) {
        return Status::Fail("Could not delete " + PathToUtf8(primary.filename()) +
                            (ec ? (": " + ec.message()) : ""));
    }

    std::lock_guard lock(mutex_);
    std::erase_if(entries_, [&](const Entry& entry) { return entry.id == id; });
    SaveEntryCache(dir_ / "cache.json", entries_);
    rescan_ = rescan_ || scan_active_;
    ++revision_;
    return {};
}

JobPtr RealLibrary::Scan() {
    std::lock_guard lock(mutex_);
    if (config_.jobs == nullptr) {
        return nullptr;
    }
    if (scan_active_ && scan_job_ && !scan_job_->Finished()) {
        // Folders added meanwhile are picked up by one more pass.
        rescan_ = true;
        return scan_job_;
    }
    scan_active_ = true;
    rescan_ = false;
    scan_job_ = config_.jobs->Run("Scanning the library", [this, gate = gate_](Job& job) {
        {
            std::lock_guard enter(gate->mutex);
            if (gate->closed) {
                return Status{};
            }
            gate->running = true;
        }
        do {
            RunScan(job);
        } while (TakeRescan(job));
        std::lock_guard leave(gate->mutex);
        gate->running = false;
        gate->idle.notify_all();
        return Status{};
    });
    return scan_job_;
}

void RealLibrary::SetSystems(std::vector<SystemDef> systems) {
    std::lock_guard lock(mutex_);
    systems_.Set(std::move(systems));
    ++revision_;
}

Status RealLibrary::ImportFolders(const fs::path& old_profile) {
    const auto folders = ReadOldGameFolders(old_profile);
    if (!folders) {
        return Status::Fail("No earlier profile in " + PathToUtf8(old_profile));
    }
    Status status;
    bool added = false;
    {
        std::lock_guard lock(mutex_);
        for (const std::string& folder : *folders) {
            const fs::path path = PathFromUtf8(folder).lexically_normal();
            if (!IsDirectory(path)) {
                status.notes.push_back("Not found: " + folder);
            } else if (AddFolderLocked(PathToUtf8(path), {})) {
                status.notes.push_back("Added " + folder);
                added = true;
            }
        }
        if (added) {
            SaveSaved(dir_ / "library.json", saved_);
            ++revision_;
        }
    }
    if (added && config_.jobs != nullptr && constructed_) {
        Scan();
    }
    return status;
}

void RealLibrary::MarkConstructed() {
    constructed_ = true;
}

Hacks* RealLibrary::HackStore() {
    return hacks_.get();
}

// A game whose console is gone (its plugin was removed) stays in the cache, hidden, until
// the next scan drops it; reinstalling the plugin brings it back.
bool RealLibrary::Shown(const Entry& entry) const {
    return entry.system.empty() || systems_.Find(entry.system) != nullptr;
}

SystemTable RealLibrary::Consoles() const {
    return SystemsCopy();
}

SystemTable RealLibrary::SystemsCopy() const {
    std::lock_guard lock(mutex_);
    return systems_;
}

bool RealLibrary::AddFolderLocked(const std::string& path, const std::string& system) {
    const std::string key = FolderKey(path);
    for (const Folder& folder : saved_.folders) {
        if (FolderKey(folder.path) == key) {
            return false;
        }
    }
    saved_.folders.push_back({path, system});
    return true;
}

SystemTable Library::Consoles() const {
    return SystemTable();
}

std::string Library::ResolveCoverForName(const std::string& system, const std::string& name,
                                         const std::function<bool()>& stopping) {
    if (name.empty() || (stopping && stopping())) {
        return {};
    }
    const ParsedName parsed = ParseGameName(name);
    const std::string display = parsed.display.empty() ? name : parsed.display;
    const std::string key = MatchKey(name);

    // Return immediately if an already-indexed entry matches with an existing cover file.
    std::string fallback_cover;
    for (const Entry& entry : Entries()) {
        if (entry.system != system || entry.cover.empty() || !IsRegularFile(PathFromUtf8(entry.cover))) {
            continue;
        }
        if (NameMatchesEntry(entry, name, display, key, parsed.disc)) {
            if (!entry.placeholder_cover) {
                return entry.cover;
            }
            if (fallback_cover.empty()) {
                fallback_cover = entry.cover;
            }
        }
    }
    if (!fallback_cover.empty()) {
        return fallback_cover;
    }

    const std::shared_ptr<LibraryRuntime> runtime = AcquireRuntime(this);
    if (!runtime) {
        return {};
    }
    {
        std::lock_guard lock(runtime->mutex);
        if (runtime->closed || runtime->artwork == nullptr) {
            return {};
        }
        ++runtime->active_lookups;
    }
    struct LookupGuard {
        LibraryRuntime& rt;
        ~LookupGuard() {
            std::lock_guard lock(rt.mutex);
            --rt.active_lookups;
            rt.idle.notify_all();
        }
    } guard{*runtime};

    if (stopping && stopping()) {
        return {};
    }
    Entry lookup;
    lookup.id = "remote:" + system + ":" + name;
    lookup.system = system;
    lookup.original_name = name;
    lookup.name = display;
    lookup.disc = parsed.disc;

    const SystemTable systems = Consoles();
    const SystemDef* sys = systems.Find(system);
    runtime->artwork->SetHackOptions(ReadHackOptions(runtime->settings));
    const ArtworkResult result = runtime->artwork->Resolve(lookup, sys, stopping);
    if (stopping && stopping() && result.source == ArtworkSource::Placeholder) {
        return {};
    }
    return result.path.empty() ? std::string() : PathToUtf8(result.path);
}

std::unique_ptr<Library> CreateLibrary(const Config& config) {
    auto library = std::make_unique<RealLibrary>(config);
    library->MarkConstructed();
    return library;
}

} // namespace den::library
