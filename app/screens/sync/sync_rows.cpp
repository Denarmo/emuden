// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Settings, Sync: the active provider, the categories of this device, Sync now, the last
// sync, conflicts, games to download, "Upload my games", the folders.

#include <algorithm>
#include <format>

#include "den/app/strings.h"
#include "den/app/games.h"
#include "den/app/feature_api.h"
#include "den/app/app.h"
#include "den/app/pages.h"
#include "den/app/registry.h"
#include "den/base/files.h"
#include "den/sync/names.h"
#include "den/app/sync_glue.h"

namespace den::app {

namespace {

const char* CategoryLabel(const std::string& category) {
    if (category == sync::SAVES) {
        return "Saves";
    }
    if (category == sync::STATES) {
        return "Save states";
    }
    if (category == sync::CONFIG) {
        return "Settings";
    }
    if (category == sync::GAMES) {
        return "Games";
    }
    return "BIOS files";
}

const char* CategoryHelp(const std::string& category) {
    if (category == sync::STATES) {
        return "Save states, screenshots, and resume states";
    }
    if (category == sync::CONFIG) {
        return "App settings, per-game settings, and play time (display, folders, and controllers stay local)";
    }
    if (category == sync::GAMES) {
        return "Online copy of your games. Each uploads once and downloads on demand";
    }
    if (category == sync::BIOS) {
        return "Only files in EmuDEN's BIOS folder";
    }
    return "Battery saves";
}

std::string StatusText() {
    const sync::SyncState state = SyncSvc()->State();
    if (state.running && state.games_pass) {
        return TrF("Uploading game {} of {}", std::min(state.games_done + 1, state.games_total),
                           state.games_total);
    }
    if (state.running) {
        return state.total > 0 ? TrF("Syncing {} of {}", std::min(state.done + 1, state.total), state.total)
                               : std::string("Syncing");
    }
    return SyncTimeText(state.last_sync);
}

// What moves now and how far it is: "Game.srm", "GT4.iso, 41% of 3.9 GB".
std::string CurrentText(const sync::SyncState& state) {
    const std::size_t slash = state.current.rfind('/');
    std::string text = slash == std::string::npos ? state.current : state.current.substr(slash + 1);
    if (state.fraction >= 0 && state.size > 0) {
        text += std::format(", {}% of {}", static_cast<int>(state.fraction * 100), SizeText(state.size));
    } else if (state.size >= (1u << 20)) {
        text += ", " + SizeText(state.size);
    }
    return text;
}

std::string StatusHelp() {
    const sync::SyncState state = SyncSvc()->State();
    if (state.running && !state.current.empty()) {
        return CurrentText(state);
    }
    if (state.running && state.total == 0 && !state.games_pass) {
        return "Checking for changes";
    }
    if (state.running && state.last_sync > 0 && state.games_pass) {
        return "Saves and settings synced. Uploading games one at a time";
    }
    if (!state.errors.empty()) {
        return state.errors.front();
    }
    if (state.waiting > 0) {
        return std::format("{} files wait until the game ends", state.waiting);
    }
    if (state.games_total > state.games_done) {
        return std::format("{} games left to upload next sync",
                           state.games_total - state.games_done);
    }
    return std::format("{} up, {} down last time", state.uploaded, state.downloaded);
}

void ChooseFolder(const std::string& title, const std::filesystem::path& start,
                  std::function<void(const std::filesystem::path&)> done) {
    PickOptions options;
    options.title = title;
    options.start = PathToUtf8(start);
    Pick(std::move(options), [done = std::move(done)](const std::string& path) { done(PathFromUtf8(path)); });
}

std::vector<ui::RowSpec> SyncRows() {
    std::vector<ui::RowSpec> rows;
    sync::Engine* engine = SyncSvc();
    if (engine == nullptr) {
        return rows;
    }
    const std::vector<sync::ProviderInfo> providers = engine->Providers();
    if (providers.empty()) {
        rows.push_back(ActionRow("sync.none", "Install a sync plugin", [] { Svc().stage->Push("plugins"); },
                                 "Google Drive, RomM or Syncthing, under Plugins"));
        return rows;
    }
    std::vector<std::string> names{"Off"};
    for (const sync::ProviderInfo& provider : providers) {
        names.push_back(provider.name);
    }
    rows.push_back(ChoiceRow(
        "sync.active", "Sync with", names,
        [providers] {
            const std::string active = SyncSvc()->Active();
            for (std::size_t i = 0; i < providers.size(); ++i) {
                if (providers[i].id == active) {
                    return static_cast<int>(i + 1);
                }
            }
            return 0;
        },
        [providers](int index) {
            SyncSvc()->SetActive(index <= 0 ? std::string() : providers[static_cast<std::size_t>(index - 1)].id);
            RebuildTop();
        }));
    const std::string active = engine->Active();
    const auto info = std::find_if(providers.begin(), providers.end(),
                                   [&](const sync::ProviderInfo& p) { return p.id == active; });
    if (info == providers.end()) {
        return rows;
    }
    rows.push_back(ActionRow(
        "sync.setup", TrF("Set up {}", info->name), [id = info->id] { Svc().stage->Push("plugin.view", {{"id", id}}); },
        "Sign in, choose the server or the folder"));
    ui::RowSpec status = ValueRow("sync.now", "Sync now", StatusText, [] { SyncSvc()->SyncNow(); });
    status.description = StatusHelp();
    status.live_description = StatusHelp;
    rows.push_back(std::move(status));
    rows.push_back(ValueRow(
        "sync.conflicts", "Conflicts",
        [] {
            const std::size_t count = SyncSvc()->Conflicts().size();
            return count == 0 ? std::string("None") : std::to_string(count);
        },
        [] { Svc().stage->Push("sync.conflicts"); }));
    rows.push_back(ChoiceRow(
        "sync.conflict_policy", "When both changed",
        {"Newer wins", "Keep this device", "Keep online", "Always ask"},
        [] {
            switch (SyncSvc()->GetConflictPolicy()) {
            case sync::ConflictPolicy::KeepLocal:
                return 1;
            case sync::ConflictPolicy::KeepOnline:
                return 2;
            case sync::ConflictPolicy::AlwaysAsk:
                return 3;
            case sync::ConflictPolicy::NewerWins:
            default:
                return 0;
            }
        },
        [](int index) {
            sync::ConflictPolicy policy = sync::ConflictPolicy::NewerWins;
            if (index == 1) {
                policy = sync::ConflictPolicy::KeepLocal;
            } else if (index == 2) {
                policy = sync::ConflictPolicy::KeepOnline;
            } else if (index == 3) {
                policy = sync::ConflictPolicy::AlwaysAsk;
            }
            SyncSvc()->SetConflictPolicy(policy);
        }));
    const std::vector<std::string> on = engine->Categories(active);
    for (const std::string& category : info->categories) {
        ui::RowSpec row = ToggleRow(
            "sync.category." + category, CategoryLabel(category),
            [active, category] {
                const std::vector<std::string> now = SyncSvc()->Categories(active);
                return std::find(now.begin(), now.end(), category) != now.end();
            },
            [active, category](bool value) {
                SyncSvc()->SetCategory(active, category, value);
                RebuildTop();
            });
        row.description = CategoryHelp(category);
        rows.push_back(std::move(row));
    }
    if (std::find(on.begin(), on.end(), sync::GAMES) != on.end()) {
        rows.push_back(ActionRow("sync.games", "Games", [] { Svc().stage->Push("sync.games"); },
                                 "Browse and download games uploaded from your devices"));
        ui::RowSpec upload = ToggleRow(
            "sync.upload_games", "Upload my games", [] { return SyncSvc()->UploadGames(); },
            [](bool value) { SyncSvc()->SetUploadGames(value); });
        upload.description = "Uploads each game once after saves sync, when nothing is running";
        rows.push_back(std::move(upload));
        rows.push_back(ValueRow(
            "sync.games_folder", "Downloaded games go to", [] { return PathToUtf8(SyncSvc()->GamesFolder()); },
            [] {
                ChooseFolder("Folder for downloaded games", SyncSvc()->GamesFolder(),
                             [](const std::filesystem::path& folder) {
                                 SyncSvc()->SetGamesFolder(folder);
                                 RebuildTop();
                             });
            }));
    }
    if (const std::filesystem::path folder = engine->Folder(active); !folder.empty()) {
        rows.push_back(ValueRow(
            "sync.folder", "Sync folder", [active] { return PathToUtf8(SyncSvc()->Folder(active)); },
            [active, folder] {
                ChooseFolder("The folder to sync", folder, [active](const std::filesystem::path& chosen) {
                    if (const Status used = SyncSvc()->UseFolder(active, chosen); !used.ok) {
                        Svc().stage->Toast(used.error, 5.0f);
                    }
                    RebuildTop();
                });
            }));
    }
    ui::RowSpec timer = ToggleRow(
        "sync.timer", "Every 15 minutes", [] { return SyncSvc()->IntervalMinutes() > 0; },
        [](bool value) { SyncSvc()->SetIntervalMinutes(value ? 15 : 0); });
    timer.description = "Also when the app starts and when a game ends";
    rows.push_back(std::move(timer));
    return rows;
}

} // namespace

DEN_REGISTER_SETTINGS_GROUP(50, "Sync", "Saves, states, settings, and online games",
                            10, "Cloud sync", SyncRows);

} // namespace den::app
