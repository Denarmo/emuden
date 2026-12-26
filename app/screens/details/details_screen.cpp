// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// A game's page: cover, name, console, records and the actions. Route "details", param id.

#include <algorithm>
#include <cmath>
#include <format>
#include <mutex>
#include <optional>

#include "den/app/collections.h"
#include "den/app/downloads.h"
#include "den/app/feature_api.h"
#include "den/app/game_widgets.h"
#include "den/app/games.h"
#include "den/app/strings.h"
#include "den/app/sync_glue.h"
#include "den/app/app.h"
#include "den/app/frame.h"
#include "den/app/player.h"
#include "den/app/registry.h"
#include "den/base/files.h"
#include "den/app/game_prefs.h"
#include "den/app/launch.h"
#include "den/app/model_widgets.h"
#include "den/library/manuals.h"
#include "den/library/names.h"
#include "den/player/cheats.h"
#include "den/plugins/title_mods.h"
#include "library_online.h"
#include "page_widths.h"

namespace den::app {

namespace {

constexpr float COVER_SIDE_W = 300, COVER_SIDE_H = 400;

struct CoverLookupState {
    std::mutex mutex;
    std::string id;
    std::string path;
    bool ready = false;
};

std::optional<sync::RemoteGame> FindRemoteByOnlineId(sync::Engine* engine, const std::string& id) {
    std::string system;
    std::string raw_name;
    if (engine == nullptr || !ParseOnlineEntryId(id, system, raw_name)) {
        return std::nullopt;
    }
    for (const sync::RemoteGame& remote : engine->RemoteGames()) {
        if (EqualsNoCase(remote.system, system) && EqualsNoCase(remote.name, raw_name)) {
            return remote;
        }
    }
    return std::nullopt;
}

std::optional<sync::RemoteGame> FindRemoteForLocalGame(sync::Engine* engine, const library::Entry& game) {
    if (engine == nullptr ||
        !OnlineGamesSyncEnabled(engine->Active(), engine->Categories(engine->Active()))) {
        return std::nullopt;
    }
    const std::vector<sync::RemoteGame> remotes = engine->RemoteGames();
    if (remotes.empty()) {
        return std::nullopt;
    }
    std::vector<OnlineGameSummary> summaries;
    summaries.reserve(remotes.size());
    for (const sync::RemoteGame& remote : remotes) {
        summaries.push_back({remote.system, remote.name, remote.size, remote.present});
    }
    const LocalGameIdentity local{game.system, game.name, game.original_name,
                                  PathToUtf8(PathFromUtf8(game.path).stem())};
    if (const std::optional<std::size_t> idx = FindMatchingRemoteGameIndex(local, summaries)) {
        return remotes[*idx];
    }
    const std::string local_key =
        library::MatchKey(game.original_name.empty() ? game.name : game.original_name);
    if (!local_key.empty()) {
        for (const sync::RemoteGame& remote : remotes) {
            if (EqualsNoCase(remote.system, game.system) && library::MatchKey(remote.name) == local_key) {
                return remote;
            }
        }
    }
    return std::nullopt;
}

class DetailsScreen final : public ui::Page {
public:
    ~DetailsScreen() override {
        if (cover_job_) {
            cover_job_->Cancel();
        }
    }

    void Build() override {
        Services& svc = Svc();
        sync::Engine* sync_engine = SyncSvc();
        revision_ = GamesRevision();
        sync_revision_ = sync_engine != nullptr ? sync_engine->RemoteGamesRevision() : 0;
        store_revision_ = system::HasStore() ? system::Store().Revision() : 0;
        plugins_revision_ = svc.plugins ? svc.plugins->Revision() : 0;
        downloads_revision_ = DownloadsRevision();
        const std::string id = Param("id");
        download_btn_ = nullptr;
        delete_online_btn_ = nullptr;

        ui::Node& root = Root();
        width_ = PageWidth();
        height_ = PageHeight();
        const Services::SafePadding safe = SafeMargins();
        const bool stacked = height_ > width_;
        const bool narrow = width_ < FULL_RAIL_MIN_PAGE;
        root.axis = stacked ? ui::Axis::Column : ui::Axis::Row;
        root.scrollable = stacked;
        // A narrow page gets a smaller cover and margins, so the facts keep their width.
        const float pad_x = svc.theme->margin * (narrow ? 1.0f : 2.0f);
        const float cover_w = stacked ? std::clamp((width_ - pad_x * 2) * 0.48f, 150.0f, 220.0f)
                              : (narrow ? std::clamp((width_ - pad_x * 2) * 0.36f, 140.0f, COVER_SIDE_W)
                                        : COVER_SIDE_W);
        root.gap = stacked ? 18 : (narrow ? 28 : 56);
        // Centred when it all fits; on a small screen the facts and buttons scroll under the
        // title, above the hint bar.
        root.align = stacked || compact_ ? ui::Align::Stretch : ui::Align::Center;
        root.justify = stacked ? ui::Align::Start : ui::Align::Center;
        side_ = nullptr;
        root.pad_left = pad_x + safe.left;
        root.pad_right = pad_x + safe.right;
        root.pad_top = std::max(static_cast<float>(PAD), safe.top + 10.0f);
        root.pad_bottom = (compact_ || stacked ? PAD + HINTS : PAD) + safe.bottom;

        if (IsOnlineEntryId(id)) {
            BuildOnlineDetails(id, sync_engine, root, cover_w, pad_x, stacked, narrow);
            return;
        }

        const auto found = svc.library->Find(id);
        if (!found) {
            root.Emplace<ui::Label>(Tr("launch.gone"));
            return;
        }
        const library::Entry game = *found;
        backdrop_.Set(game.cover);

        ui::Node* cover = root.Add(ui::MakeBox(ui::Axis::Column, 0));
        cover->justify = ui::Align::Center;
        cover->align = stacked ? ui::Align::Center : ui::Align::Start;
        auto* view = cover->Emplace<CoverView>(game.name, game.cover, cover_w, cover_w * COVER_SIDE_H / COVER_SIDE_W);
        view->overlay_title = game.placeholder_cover;
        view->hack = IsHackGame(game);

        ui::Node* side = root.Add(ui::MakeBox(ui::Axis::Column, 6));
        if (stacked) {
            // Let the whole stacked page scroll naturally.
        } else if (compact_ || narrow) {
            side->grow = 1;
        } else {
            side->width = 520;
        }
        side_ = side;
        if (stacked) {
            auto* title = side->Emplace<Paragraph>(game.name, width_ - root.pad_left - root.pad_right);
            title->size = svc.theme->text_heading + 4;
            title->font = gfx::FONT_BOLD;
        } else if (narrow) {
            // Long names wrap rather than lose their end.
            auto* title = side->Emplace<Paragraph>(game.name, width_ - pad_x * 2 - cover_w - root.gap);
            title->size = svc.theme->text_heading + 4;
            title->font = gfx::FONT_BOLD;
        } else {
            side->Emplace<ui::Label>(game.name, svc.theme->text_title, gfx::FONT_BOLD);
        }
        auto* console = side->Emplace<ui::Label>(SystemName(game.system), svc.theme->text_heading, gfx::FONT_BOLD);
        console->tone = ui::Tone::Dim;
        console->pad_bottom = 6;
        ui::Node* body = !stacked && compact_ ? side->Add(ui::MakeList(6)) : side;
        if (!stacked && compact_) {
            body->id = "details.body";
        }
        const auto fact = [&](const std::string& text) {
            body->Emplace<ui::Label>(text)->tone = ui::Tone::Dim;
        };
        fact(TrF("details.play_time", game.play_seconds > 0 ? PlayTimeText(game.play_seconds)
                                                            : Tr("records.not_played")));
        fact(TrF("details.last_played", LastPlayedText(game.last_played)));
        if (game.play_count > 0) {
            fact(TrF("details.times_played", game.play_count));
            fact(TrF("details.average", PlayTimeText(game.play_seconds / game.play_count)));
        }
        if (game.added > 0) {
            fact(TrF("details.added", LastPlayedText(game.added)));
        }
        std::string in;
        for (const std::string& name : Collections()) {
            if (InCollection(name, id)) {
                in += (in.empty() ? "" : ", ") + name;
            }
        }
        if (!in.empty()) {
            fact(TrF("details.collections", in));
        }
        if (!game.path.empty()) {
            fact(TrF("details.file", PathToUtf8(PathFromUtf8(game.path).filename())));
        }
        if (game.size_bytes > 0) {
            fact(TrF("details.size", SizeText(game.size_bytes)));
        }
        if (const auto core = CoreForGame(game)) {
            const std::string name = core->name.empty() ? core->id : core->name;
            fact(TrF("details.core", core->installed ? name : TrF("details.core_missing", name)));
        }
        const auto console_of = svc.plugins->FindConsole(game.system);
        const bool supports_title_mods = game.system == "switch2" || game.system == "switch";
        const std::string title_id =
            supports_title_mods ? plugins::ExtractTitleIdHex(game.id) : std::string();
        const std::size_t active_mods =
            supports_title_mods && !title_id.empty()
                ? plugins::ActiveTitleModCount(svc.data_dir, game.system, title_id)
                : 0;
        if (active_mods > 0) {
            fact(std::format("Mods: {} active", active_mods));
        }
        if (sync::Engine* engine = SyncSvc(); engine && console_of && console_of->sync) {
            const sync::GameSync saves = engine->GameState(id);
            if (saves.active) {
                fact(saves.conflict  ? std::string("Saves synced, with a conflict: see Settings, Sync")
                     : saves.waiting ? std::string("Saves sync when the game ends")
                     : saves.synced > 0 ? TrF("Saves synced {}", SyncTimeText(saves.synced))
                                        : std::string("Saves not synced yet"));
            }
        }

        body->Emplace<ui::Node>()->height = 12;
        ui::Node* actions = compact_ ? body : side->Add(ui::MakeBox(ui::Axis::Column, 8));
        const auto action = [&](const char* node_id, const std::string& text, std::function<void()> fn) {
            auto* button = actions->Emplace<ui::Button>(text, std::move(fn));
            button->id = node_id;
            button->centered = false;
        };
        action("details.play", game.last_played > 0 ? Tr("details.continue") : Tr("details.play"),
               [id] { StartGame(id); });
        const auto console_info = svc.plugins->FindConsole(game.system);
        if (game.last_played > 0 && console_info && console_info->runner == plugins::Runner::Core) {
            action("details.restart", Tr("details.restart"), [id] { StartGame(id, true); });
        }
        if (console_info && console_info->runner == plugins::Runner::Core) {
            action("details.together", "Play together", [id] { Svc().stage->Push("together", {{"id", id}}); });
        }
        if (supports_title_mods) {
            plugins::FeaturePlugin mod_plugin;
            if (FindFeaturePlugin("emuden.switch2.mods", mod_plugin) && mod_plugin.installed) {
                const std::string mods_label =
                    active_mods > 0 ? std::format("Browse Mods ({} active)", active_mods) : std::string("Browse Mods");
                action("details.mods", mods_label,
                       [game_id = game.id, title_id, game_name = game.name, system = game.system] {
                           Svc().stage->Push("plugin.view", {{"id", "emuden.switch2.mods"},
                                                             {"game_id", game_id},
                                                             {"title_id", title_id},
                                                             {"game_name", game_name},
                                                             {"system", system}});
                       });
            }
        }
        const bool supports_cheats = console_info &&
                                     (console_info->runner == plugins::Runner::Core ||
                                      console_info->runner == plugins::Runner::Engine) &&
                                     game.system != "steam" && game.system != "pcstream" &&
                                     game.system != "psremote";
        if (supports_cheats) {
            std::string cheats_label = "Cheats";
            const auto saved_cheats = player::ReadCheats(player::CheatFile(svc.data_dir, game.system, game.id));
            if (saved_cheats && !saved_cheats.value().empty()) {
                std::size_t enabled_count = 0;
                for (const player::Cheat& cheat : saved_cheats.value()) {
                    if (cheat.enabled) {
                        ++enabled_count;
                    }
                }
                cheats_label = enabled_count > 0 ? std::format("Cheats ({} on)", enabled_count)
                                                 : std::format("Cheats ({})", saved_cheats.value().size());
            }
            action("details.cheats", cheats_label, [id] { Svc().stage->Push("game.cheats", {{"id", id}}); });
        }
        action("details.favourite", game.favourite ? Tr("details.unfavourite") : Tr("details.favourite"),
               [id, now = game.favourite] { Svc().library->SetFavourite(id, !now); });
        action("details.collect", Tr("details.collect"), [id] { Svc().stage->Push("collect", {{"id", id}}); });
        if (console_info && console_info->runner == plugins::Runner::Core) {
            action("details.find_cover", "Find cover", [id] { Svc().stage->Push("find_cover", {{"id", id}}); });
        }
        {
            const bool has_manual = library::FindLocalManual(svc.data_dir, game).has_value();
            action("details.manual", has_manual ? "Read Manual (3D)" : "Browse Manual",
                   [id] { Svc().stage->Push("manual", {{"id", id}}); });
        }
        action("details.settings", Tr("details.settings"),
               [id] { Svc().stage->Push("game_settings", {{"id", id}}); });
        action("details.hide", Tr("details.hide"), [id, name = game.name] {
            Svc().stage->Confirm(Tr("details.hide_title"), TrF("details.hide_message", name), Tr("details.hide"),
                                 [id] {
                                     SetHidden(id, true);
                                     Svc().stage->Pop();
                                 });
        });
        if (CanDeleteLocalGame(game.system, game.path)) {
            action("details.delete_local", "Delete from device", [this, game] {
                if (RunningGame() == game.id) {
                    Svc().stage->Toast("Close the game before deleting it.", 3.0f);
                    return;
                }
                const std::string filename = PathToUtf8(PathFromUtf8(game.path).filename());
                const std::string detail =
                    game.size_bytes > 0
                        ? std::format("Permanently delete \"{}\" ({}, {}) from this device? Saves and play time stay.",
                                      game.name, filename, SizeText(game.size_bytes))
                        : std::format("Permanently delete \"{}\" ({}) from this device? Saves and play time stay.",
                                      game.name, filename);
                const std::weak_ptr<bool> alive = alive_;
                Svc().stage->Confirm("Delete from device?", detail, "Delete", [alive, game] {
                    if (alive.expired() || Svc().library == nullptr) {
                        return;
                    }
                    if (RunningGame() == game.id) {
                        Svc().stage->Toast("Close the game before deleting it.", 3.0f);
                        return;
                    }
                    const Status deleted = Svc().library->DeleteGame(game.id);
                    if (!deleted.ok) {
                        Svc().stage->Toast(deleted.error, 4.0f);
                        return;
                    }
                    if (IsHidden(game.id)) {
                        SetHidden(game.id, false);
                    }
                    if (sync::Engine* eng = SyncSvc()) {
                        const std::string raw =
                            game.original_name.empty() ? game.name : game.original_name;
                        eng->MarkLocalGameDeleted(game.system, raw);
                        const std::string stem = PathToUtf8(PathFromUtf8(game.path).stem());
                        if (!stem.empty()) {
                            eng->MarkLocalGameDeleted(game.system, stem);
                        }
                    }
                    TouchGames();
                    Svc().stage->Toast("Deleted from this device.", 3.0f);
                    Svc().stage->Pop();
                });
            });
        }
        if (const std::optional<sync::RemoteGame> remote = FindRemoteForLocalGame(sync_engine, game)) {
            const bool deleting = delete_job_ && !delete_job_->Finished();
            auto* btn = actions->Emplace<ui::Button>(
                deleting ? "Deleting\xE2\x80\xA6" : "Delete from online library",
                [this, game_name = game.name, remote = *remote] {
                    ConfirmDeleteOnline(game_name, remote, false);
                });
            btn->id = "details.delete_online";
            btn->centered = false;
            delete_online_btn_ = btn;
        }
        if (stacked && Svc().input->TouchOnly()) {
            action("details.back", Tr("common.back"), [] { Svc().stage->Pop(); });
        }
    }

    void OnShow() override {
        if (shown_once_) {
            Rebuild();
        }
        shown_once_ = true;
    }

    void Update(ui::Context&) override {
        DrainCoverResult();

        if (IsOnlineEntryId(Param("id")) && download_btn_ != nullptr) {
            std::string system;
            std::string raw_name;
            if (ParseOnlineEntryId(Param("id"), system, raw_name)) {
                const std::string dl_key = GameDownloadKey(system, raw_name);
                if (const auto dl = FindDownload(dl_key)) {
                    download_btn_->text = OnlineDownloadButtonText(*dl);
                }
            }
        }

        if (delete_job_) {
            if (delete_job_->Finished()) {
                const JobState st = delete_job_->State();
                const std::string err = delete_job_->Error();
                const bool pop_after = delete_is_online_only_;
                delete_job_.reset();
                delete_is_online_only_ = false;
                if (st == JobState::Done) {
                    TouchGames();
                    Svc().stage->Toast("Deleted from online library.", 3.5f);
                    if (pop_after) {
                        Svc().stage->Pop();
                        return;
                    }
                } else if (st == JobState::Cancelled) {
                    Svc().stage->Toast("Delete cancelled.", 2.5f);
                } else {
                    Svc().stage->Toast(err.empty() ? "Delete failed." : err, 4.0f);
                }
                Rebuild();
                return;
            }
            if (delete_online_btn_ != nullptr) {
                delete_online_btn_->text = "Deleting\xE2\x80\xA6";
            }
        }

        const std::uint64_t now_sync_rev = SyncSvc() ? SyncSvc()->RemoteGamesRevision() : 0;
        const std::uint64_t now_store_rev = system::HasStore() ? system::Store().Revision() : 0;
        const std::uint64_t now_plugins_rev = Svc().plugins ? Svc().plugins->Revision() : 0;
        const std::uint64_t now_dl_rev = DownloadsRevision();
        if (PageWidth() != width_ || PageHeight() != height_) {
            compact_ = false; // measured again at the new size
            Rebuild();
        } else if (height_ <= width_ && !compact_ && side_ && side_->rect.h > Root().rect.h - PAD * 2 - HINTS) {
            compact_ = true;
            Rebuild();
        } else if (GamesRevision() != revision_ || now_sync_rev != sync_revision_ ||
                   now_store_rev != store_revision_ || now_plugins_rev != plugins_revision_ ||
                   now_dl_rev != downloads_revision_) {
            Rebuild();
        }
    }

    void Draw(ui::Context& ctx, const gfx::Rect& area) override {
        backdrop_.Draw(ctx, gfx::Rect{0, 0, ctx.canvas->Width(), ctx.canvas->Height()});
        ui::Page::Draw(ctx, area);
    }

    bool OnNav(input::Nav nav) override {
        if (nav == input::Nav::Extra && !IsOnlineEntryId(Param("id"))) {
            if (const auto game = Svc().library->Find(Param("id"))) {
                Svc().library->SetFavourite(game->id, !game->favourite);
            }
            return true;
        }
        return false;
    }

    std::vector<ui::Hint> Hints() const override {
        if (IsOnlineEntryId(Param("id"))) {
            return {{input::Nav::Confirm, Tr("hint.select")}, {input::Nav::Back, Tr("common.back")}};
        }
        return {{input::Nav::Confirm, Tr("hint.select")},
                {input::Nav::Extra, Tr("hint.favourite")},
                {input::Nav::Back, Tr("common.back")}};
    }

private:
    void BuildOnlineDetails(const std::string& id, sync::Engine* sync_engine, ui::Node& root, float cover_w,
                            float pad_x, bool stacked, bool narrow) {
        Services& svc = Svc();
        const std::optional<sync::RemoteGame> remote = FindRemoteByOnlineId(sync_engine, id);
        if (!remote) {
            root.Emplace<ui::Label>("This game is no longer in your online library.");
            if (svc.input->TouchOnly()) {
                auto* back = root.Emplace<ui::Button>(Tr("common.back"), [] { Svc().stage->Pop(); });
                back->id = "details.back";
            }
            return;
        }
        const std::string cleaned = library::CleanDisplayName(remote->name);
        const std::string title_text = cleaned.empty() ? remote->name : cleaned;
        std::string cover_path = resolved_cover_id_ == id ? resolved_cover_ : std::string();
        if (cover_path.empty()) {
            StartOnlineCoverLookup(id, remote->system, remote->name);
        }
        backdrop_.Set(cover_path);

        ui::Node* cover = root.Add(ui::MakeBox(ui::Axis::Column, 0));
        cover->justify = ui::Align::Center;
        cover->align = stacked ? ui::Align::Center : ui::Align::Start;
        auto* view = cover->Emplace<CoverView>(title_text, cover_path, cover_w, cover_w * COVER_SIDE_H / COVER_SIDE_W);
        view->overlay_title = cover_path.empty();

        ui::Node* side = root.Add(ui::MakeBox(ui::Axis::Column, 6));
        if (stacked) {
        } else if (compact_ || narrow) {
            side->grow = 1;
        } else {
            side->width = 520;
        }
        side_ = side;
        if (stacked) {
            auto* title = side->Emplace<Paragraph>(title_text, width_ - root.pad_left - root.pad_right);
            title->size = svc.theme->text_heading + 4;
            title->font = gfx::FONT_BOLD;
        } else if (narrow) {
            auto* title = side->Emplace<Paragraph>(title_text, width_ - pad_x * 2 - cover_w - root.gap);
            title->size = svc.theme->text_heading + 4;
            title->font = gfx::FONT_BOLD;
        } else {
            side->Emplace<ui::Label>(title_text, svc.theme->text_title, gfx::FONT_BOLD);
        }
        auto* console = side->Emplace<ui::Label>(SystemName(remote->system), svc.theme->text_heading, gfx::FONT_BOLD);
        console->tone = ui::Tone::Dim;
        console->pad_bottom = 6;

        ui::Node* body = !stacked && compact_ ? side->Add(ui::MakeList(6)) : side;
        if (!stacked && compact_) {
            body->id = "details.body";
        }
        const auto fact = [&](const std::string& text) {
            body->Emplace<ui::Label>(text)->tone = ui::Tone::Dim;
        };
        fact("In online library (not downloaded on this device)");
        if (remote->on_lan) {
            fact(remote->lan_host.empty() ? std::string("Available on local network")
                                          : ("Available on local network (" + remote->lan_host + ")"));
        }
        if (remote->size > 0) {
            fact(TrF("details.size", SizeText(remote->size)));
        }
        if (remote->paths.size() > 1) {
            fact(std::format("{} files", remote->paths.size()));
        }

        body->Emplace<ui::Node>()->height = 12;
        ui::Node* actions = compact_ ? body : side->Add(ui::MakeBox(ui::Axis::Column, 8));

        const std::string dl_key = GameDownloadKey(remote->system, remote->name);
        const std::optional<DownloadRecord> active_dl = FindDownload(dl_key);
        const bool has_other_active = GetDownloadsOverview().active_count > 0;
        if (active_dl) {
            auto* view_btn = actions->Emplace<ui::Button>(OnlineDownloadButtonText(*active_dl), [] {
                Svc().stage->PopToRoot();
                Svc().stage->Replace("downloads");
            });
            view_btn->id = "details.download";
            view_btn->centered = false;
            download_btn_ = view_btn;

            const bool is_queued =
                active_dl->state == DownloadState::Queued || active_dl->state == DownloadState::Paused;
            auto* cancel_btn = actions->Emplace<ui::Button>(
                is_queued ? "Remove from queue" : "Cancel download",
                [dl_key] { CancelDownloadByKey(dl_key); });
            cancel_btn->id = "details.cancel_download";
            cancel_btn->centered = false;
        } else {
            auto* dl_btn = actions->Emplace<ui::Button>(
                has_other_active ? "Add to download queue" : "Download",
                [this, remote = *remote, cover_path] {
                    if (delete_job_ && !delete_job_->Finished()) {
                        return;
                    }
                    const auto res = EnqueueGameDownload(remote, cover_path);
                    if (res.uid == 0) {
                        Svc().stage->Toast("Download could not start.", 3.0f);
                        return;
                    }
                    Rebuild();
                });
            dl_btn->id = "details.download";
            dl_btn->centered = false;
            download_btn_ = dl_btn;

            if (has_other_active) {
                auto* now_btn = actions->Emplace<ui::Button>(
                    "Download now",
                    [this, remote = *remote, cover_path] {
                        if (delete_job_ && !delete_job_->Finished()) {
                            return;
                        }
                        const auto res = EnqueueGameDownload(remote, cover_path, true);
                        if (res.uid == 0) {
                            Svc().stage->Toast("Download could not start.", 3.0f);
                            return;
                        }
                        DownloadNow(res.uid);
                        Rebuild();
                    });
                now_btn->id = "details.download_now";
                now_btn->centered = false;
            }
        }

        const bool deleting = delete_job_ && !delete_job_->Finished();
        auto* del_btn = actions->Emplace<ui::Button>(
            deleting ? "Deleting" : "Delete from online library",
            [this, title_text, remote = *remote, dl_key] {
                if (FindDownload(dl_key).has_value()) {
                    Svc().stage->Toast("Cancel the download before deleting.", 3.0f);
                    return;
                }
                ConfirmDeleteOnline(title_text, remote, true);
            });
        del_btn->id = "details.delete_online";
        del_btn->centered = false;
        delete_online_btn_ = del_btn;

        if (stacked && Svc().input->TouchOnly()) {
            auto* back = actions->Emplace<ui::Button>(Tr("common.back"), [] { Svc().stage->Pop(); });
            back->id = "details.back";
            back->centered = false;
        }
    }

    void ConfirmDeleteOnline(const std::string& title_text, const sync::RemoteGame& remote, bool online_only) {
        if ((delete_job_ && !delete_job_->Finished()) || SyncSvc() == nullptr) {
            return;
        }
        const std::string detail =
            online_only
                ? std::format("Move \"{}\" ({}) to your sync provider's trash?", title_text,
                              SizeText(remote.size))
                : std::format(
                      "Move \"{}\" ({}) to your sync provider's trash? The copy on this device stays.",
                      title_text, SizeText(remote.size));
        const std::weak_ptr<bool> alive = alive_;
        Svc().stage->Confirm("Delete from online library?", detail, "Delete",
                             [this, alive, remote, online_only] {
                                 if (alive.expired() || SyncSvc() == nullptr ||
                                     (delete_job_ && !delete_job_->Finished())) {
                                     return;
                                 }
                                 delete_is_online_only_ = online_only;
                                 delete_job_ = SyncSvc()->StartDeleteRemoteGame(remote);
                                 if (!delete_job_) {
                                     delete_is_online_only_ = false;
                                     Svc().stage->Toast("Could not delete from online library.", 3.5f);
                                     return;
                                 }
                                 Rebuild();
                             });
    }

    void DrainCoverResult() {
        if (!cover_state_) {
            return;
        }
        std::string ready_id;
        std::string ready_path;
        {
            std::lock_guard lock(cover_state_->mutex);
            if (!cover_state_->ready) {
                return;
            }
            ready_id = cover_state_->id;
            ready_path = std::move(cover_state_->path);
            cover_state_->ready = false;
        }
        cover_state_.reset();
        if (!ready_path.empty() && ready_id == Param("id")) {
            resolved_cover_id_ = ready_id;
            resolved_cover_ = ready_path;
            Rebuild();
        }
    }

    void StartOnlineCoverLookup(const std::string& id, const std::string& system, const std::string& raw_name) {
        if (cover_lookup_id_ == id || Svc().library == nullptr || Svc().jobs == nullptr) {
            return;
        }
        if (cover_job_) {
            cover_job_->Cancel();
            cover_job_.reset();
        }
        cover_lookup_id_ = id;
        auto state = std::make_shared<CoverLookupState>();
        state->id = id;
        cover_state_ = state;
        library::Library* library = Svc().library;
        cover_job_ = Svc().jobs->Run("Online cover", [library, state, id, system, raw_name](Job& job) {
            std::string path =
                library->ResolveCoverForName(system, raw_name, [&job] { return job.CancelRequested(); });
            if (!job.CancelRequested()) {
                std::lock_guard lock(state->mutex);
                state->path = std::move(path);
                state->ready = true;
            }
            return Status{};
        });
    }

    static std::string OnlineDownloadButtonText(const DownloadRecord& dl) {
        if (dl.cancelling) {
            return "Stopping download";
        }
        if (dl.state == DownloadState::Paused) {
            return "Paused · View in Downloads";
        }
        if (dl.state == DownloadState::Queued) {
            const int pos = DownloadQueuePosition(dl.key);
            return pos > 0 ? std::format("Queued (#{}) · View in Downloads", pos)
                           : std::string("Queued · View in Downloads");
        }
        if (dl.progress >= 0.0f) {
            const int pct = std::clamp(static_cast<int>(std::lround(dl.progress * 100.0f)), 0, 100);
            return std::format("Downloading {}% · View in Downloads", pct);
        }
        return "Downloading · View in Downloads";
    }

    Backdrop backdrop_;
    static constexpr float PAD = 28, HINTS = 44;
    std::uint64_t revision_ = 0;
    std::uint64_t sync_revision_ = 0;
    std::uint64_t store_revision_ = 0;
    std::uint64_t plugins_revision_ = 0;
    std::uint64_t downloads_revision_ = 0;
    ui::Node* side_ = nullptr;
    ui::Button* download_btn_ = nullptr;
    ui::Button* delete_online_btn_ = nullptr;
    bool compact_ = false;
    bool shown_once_ = false;
    float width_ = 0;
    float height_ = 0;
    JobPtr delete_job_;
    bool delete_is_online_only_ = false;
    std::string cover_lookup_id_;
    std::string resolved_cover_id_;
    std::string resolved_cover_;
    JobPtr cover_job_;
    std::shared_ptr<CoverLookupState> cover_state_;
    std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
};

} // namespace

DEN_REGISTER_SCREEN("details", DetailsScreen);

} // namespace den::app
