// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// The Library entry of the rail: every game as a grid of covers or a list, filtered with the
// chips above it (or the shoulder buttons): all, favourites, the user's collections, one per
// console (including always-available streaming consoles such as PC Streaming / Artemis).
// Route "library", optional params system or collection.

#include <algorithm>
#include <cmath>
#include <format>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>

#include "den/app/launch.h"
#include "den/app/collections.h"
#include "den/app/app.h"
#include "den/app/frame.h"
#include "den/app/registry.h"
#include "den/app/game_widgets.h"
#include "den/app/games.h"
#include "den/app/strings.h"
#include "den/app/sync_glue.h"
#include "den/base/files.h"
#include "den/library/artwork.h"
#include "den/library/names.h"
#include "den/platform/pal.h"
#include "den/streaming/types.h"
#include "den/sync/names.h"
#include "engine_loading.h"
#include "library_online.h"
#include "page_widths.h"

namespace den::app {

namespace artemis {
std::vector<streaming::HostProfile> LoadSavedHosts();
std::optional<streaming::HostProfile> FindPairedHost(const std::string& host_id);
std::string HostStatusSummary(const streaming::HostProfile& host);
void BuildPairedPcTabContent(
    ui::Node* parent,
    const streaming::HostProfile& host,
    float room_width,
    bool list_view,
    std::function<void(const std::string& title, const std::string& subtitle)> on_focus_info,
    std::function<void()> on_unpaired);
} // namespace artemis

namespace {

constexpr float LIBRARY_PI = 3.14159265f;

void DrawAnimatedLibraryBar(gfx::Canvas& canvas, const gfx::Rect& track, const LoadingProgressAnim& anim,
                            gfx::Color track_color, gfx::Color border_color, gfx::Color fill_color,
                            gfx::Color shimmer_color, gfx::Color tip_color) {
    const float radius = track.h * 0.5f;
    canvas.FillRect(track, track_color, radius);
    if (border_color.a > 0) {
        canvas.StrokeRect(track, border_color, 1.0f, radius);
    }
    canvas.PushClip(track);
    if (anim.Indeterminate()) {
        const BarSpan span = ComputeIndeterminateSweep(anim.SweepPhase());
        const float x = track.x + span.start * track.w;
        const float w = std::max(track.h, (span.end - span.start) * track.w);
        if (span.alpha > 0.01f) {
            const gfx::Rect pill{x, track.y, w, track.h};
            canvas.FillRect(pill, fill_color.WithAlpha(0.88f * span.alpha), radius);
            const float highlight_w = std::min(w * 0.45f, 48.0f);
            canvas.FillRect(gfx::Rect{pill.Right() - highlight_w, pill.y, highlight_w, pill.h},
                            shimmer_color.WithAlpha(0.75f * span.alpha), radius);
        }
    } else {
        const float frac = std::clamp(anim.DisplayProgress(), 0.0f, 1.0f);
        const float fill_w = frac > 0.001f ? std::max(track.h, track.w * frac) : 0.0f;
        if (fill_w > 0.0f) {
            const gfx::Rect fill{track.x, track.y, std::min(fill_w, track.w), track.h};
            canvas.FillRect(fill, fill_color, radius);
            const BarSpan shimmer = ComputeShimmerBand(anim.ShimmerPhase());
            if (shimmer.alpha > 0.01f && fill.w > track.h * 1.2f) {
                canvas.PushClip(fill);
                const float sx = fill.x + shimmer.start * fill.w;
                const float sw = std::max(14.0f, (shimmer.end - shimmer.start) * fill.w);
                canvas.FillRect(gfx::Rect{sx, fill.y, sw, fill.h}, shimmer_color.WithAlpha(shimmer.alpha), radius);
                if (frac < 0.995f) {
                    const float tip_w = std::min(14.0f, fill.w * 0.35f);
                    canvas.FillRect(gfx::Rect{fill.Right() - tip_w, fill.y, tip_w, fill.h}, tip_color, radius);
                }
                canvas.PopClip();
            }
        }
    }
    canvas.PopClip();
}

struct LibraryBannerState {
    std::string id;
    std::string title;
    std::string system;
    std::uint64_t total_bytes = 0;
    float progress = -1.0f;
    bool queued = false;
    bool cancelling = false;
    std::size_t queue_pos = 1;
    std::size_t queue_total = 1;
};

class LibraryDownloadBanner final : public ui::Node {
public:
    explicit LibraryDownloadBanner(std::function<void()> on_cancel) {
        id = "library.download_banner";
        axis = ui::Axis::Row;
        align = ui::Align::Center;
        gap = 16;
        SetPadding(18, 14);
        height = 104;

        auto* spacer = Emplace<ui::Node>();
        spacer->grow = 1;
        spacer->width = 0;
        spacer->height = 1;

        cancel_btn = Emplace<ui::Button>("Cancel", std::move(on_cancel));
        cancel_btn->id = "library.download_cancel";
        cancel_btn->height = 40;
        cancel_btn->SetPadding(18, 0);
    }

    void SetState(LibraryBannerState next) {
        state_ = std::move(next);
    }

    ui::Button* cancel_btn = nullptr;

protected:
    void OnTick(ui::Context& ctx) override {
        if (!visible) {
            return;
        }
        LoadingProgressInput input;
        input.active = true;
        input.stage = "dl:" + state_.id;
        input.progress = state_.queued ? -1.0 : static_cast<double>(state_.progress);
        input.indeterminate = state_.queued || state_.progress < 0.0f;
        input.cancelling = state_.cancelling;
        anim_.Update(input, ctx.dt);
        if (cancel_btn) {
            cancel_btn->text = state_.cancelling ? "Cancelling\xE2\x80\xA6" : "Cancel";
        }
    }

    void DrawContent(ui::Context& ctx) override {
        gfx::Canvas& canvas = *ctx.canvas;
        const ui::Theme& theme = *ctx.theme;
        const LoadingPalette palette = ComputeLoadingPalette(theme);
        const float card_radius = std::max(theme.radius, 14.0f);

        canvas.FillRect(rect, palette.card_fill, card_radius);
        canvas.StrokeRect(rect, palette.card_border, 1.5f, card_radius);

        const float left_x = rect.x + pad_left;
        const float right_limit =
            (cancel_btn && cancel_btn->visible && cancel_btn->rect.w > 0.0f) ? (cancel_btn->rect.x - 18.0f)
                                                                              : (rect.Right() - pad_right);
        const float content_w = std::max(120.0f, right_limit - left_x);

        const float top_y = rect.y + 13.0f;
        const float mark_size = 24.0f;
        const gfx::Rect mark_rect{left_x, top_y, mark_size, mark_size};
        static const std::string mark_path = PathToUtf8(pal::AssetsDir() / "branding" / "mark-white.png");
        if (const gfx::Texture mark_tex = ctx.textures ? ctx.textures->Get(mark_path, 128) : gfx::Texture{}) {
            canvas.DrawImage(mark_rect, mark_tex, palette.title);
        } else {
            canvas.FillRect(mark_rect, palette.title, mark_size * 0.22f);
        }
        const float glint = anim_.MarkGlintPhase();
        if (glint >= 0.0f && glint < 1.0f) {
            canvas.PushClip(mark_rect);
            const float band = mark_size * 0.28f;
            const float gx = mark_rect.x - band + glint * (mark_rect.w + band * 2.0f);
            canvas.FillRect(gfx::Rect{gx, mark_rect.y, band, mark_rect.h},
                            palette.bar_shimmer.WithAlpha(0.55f * std::sin(LIBRARY_PI * glint)), band * 0.5f);
            canvas.PopClip();
        }

        const float word_size = std::max(14.0f, theme.text_small + 1.0f);
        const float emu_w = ctx.Text().Measure("Emu", word_size, gfx::FONT_REGULAR);
        const float den_w = ctx.Text().Measure("DEN", word_size, gfx::FONT_BOLD);
        const float word_x = mark_rect.Right() + 8.0f;
        const float word_h = ctx.Text().Metrics(word_size, gfx::FONT_BOLD).line_height;
        const float word_y = top_y + (mark_size - word_h) * 0.5f;
        canvas.DrawText("Emu", word_x, word_y, word_size, palette.title.WithAlpha(0.84f), gfx::FONT_REGULAR);
        canvas.DrawText("DEN", word_x + emu_w, word_y, word_size, palette.title, gfx::FONT_BOLD);

        std::string stats;
        if (!anim_.Indeterminate() && state_.progress >= 0.0f) {
            const float clamped = std::clamp(state_.progress, 0.0f, 1.0f);
            const int pct = std::clamp(static_cast<int>(std::lround(clamped * 100.0f)), 0, 100);
            if (state_.total_bytes > 0) {
                const std::uint64_t done_bytes =
                    static_cast<std::uint64_t>(std::llround(clamped * static_cast<double>(state_.total_bytes)));
                stats = std::format("{}%  \xC2\xB7  {} / {}", pct, SizeText(done_bytes), SizeText(state_.total_bytes));
            } else {
                stats = std::format("{}%", pct);
            }
        } else if (state_.cancelling) {
            stats = "Cancelling\xE2\x80\xA6";
        } else if (state_.total_bytes > 0) {
            stats = std::format("{}  \xC2\xB7  {}", state_.queued ? "Queued" : "Starting\xE2\x80\xA6",
                                SizeText(state_.total_bytes));
        } else {
            stats = state_.queued ? "Queued" : "Starting\xE2\x80\xA6";
        }

        const float meta_size = theme.text_small;
        const float stats_w = ctx.Text().Measure(stats, meta_size, gfx::FONT_BOLD);
        const float queue_x = word_x + emu_w + den_w + 10.0f;
        const float queue_max_w = std::max(0.0f, left_x + content_w - stats_w - 12.0f - queue_x);
        if (queue_max_w >= 40.0f) {
            std::string queue_text;
            if (state_.cancelling) {
                queue_text = "\xC2\xB7  Stopping\xE2\x80\xA6";
            } else if (state_.queue_total > 1) {
                queue_text = std::format("\xC2\xB7  Downloading {} of {}", state_.queue_pos, state_.queue_total);
            } else {
                queue_text = "\xC2\xB7  Downloading";
            }
            ui::DrawTextIn(ctx, gfx::Rect{queue_x, top_y, queue_max_w, mark_size}, queue_text, meta_size,
                           gfx::FONT_REGULAR, palette.subtitle, ui::Align::Start);
        }
        ui::DrawTextIn(ctx, gfx::Rect{left_x + content_w - stats_w, top_y, stats_w, mark_size}, stats, meta_size,
                       gfx::FONT_BOLD, palette.count_text, ui::Align::End);

        const std::string title_line =
            state_.system.empty() ? state_.title : (state_.title + "  \xC2\xB7  " + SystemShortName(state_.system));
        ui::DrawTextIn(ctx, gfx::Rect{left_x, rect.y + 44.0f, content_w, 22.0f}, title_line, theme.text_body,
                       gfx::FONT_BOLD, palette.title, ui::Align::Start);

        DrawAnimatedLibraryBar(canvas, gfx::Rect{left_x, rect.y + 74.0f, content_w, 12.0f}, anim_, palette.bar_track,
                               palette.bar_border, palette.bar_fill, palette.bar_shimmer, palette.bar_tip);
    }

private:
    LibraryBannerState state_;
    LoadingProgressAnim anim_;
};

struct CoverTask {
    std::string id;
    std::string system;
    std::string name;
};

struct CoverResult {
    std::string id;
    std::string path;
};

struct CoverQueueState {
    std::mutex mutex;
    std::vector<CoverResult> ready;
};

struct DownloadEntry {
    std::string id;
    sync::RemoteGame game;
    JobPtr job;
};

class LibraryScreen final : public ui::Page {
public:
    ~LibraryScreen() override {
        if (cover_job_) {
            cover_job_->Cancel();
        }
    }

    void Build() override {
        Services& svc = Svc();
        revision_ = GamesRevision();
        width_ = CanvasWidth();
        sync::Engine* engine = SyncSvc();
        sync_revision_ = engine != nullptr ? engine->RemoteGamesRevision() : 0;
        tiles_by_id_.clear();
        online_by_id_.clear();
        banner_ = nullptr;
        cancel_btn_ = nullptr;

        if (!filter_set_) {
            filter_ = !Param("pc").empty()           ? "pc:" + Param("pc")
                      : !Param("collection").empty() ? "c:" + Param("collection")
                      : !Param("system").empty()     ? "s:" + Param("system")
                                                     : std::string();
            filter_set_ = true;
        }

        EnsureRemoteGamesLoading();

        const std::vector<library::Entry> local_games = WithoutHidden(svc.library->Entries());
        std::vector<library::Entry> online_entries;
        std::vector<CoverTask> unresolved_covers;

        const bool sync_enabled = SyncGamesEnabled(engine);
        std::vector<sync::RemoteGame> remotes;
        if (sync_enabled) {
            remotes = engine->RemoteGames();
            remote_count_ = remotes.size();
        } else {
            remote_count_ = 0;
        }

        if (!remotes.empty()) {
            std::vector<LocalGameIdentity> local_ids;
            local_ids.reserve(local_games.size());
            for (const library::Entry& entry : local_games) {
                local_ids.push_back({entry.system, entry.name, entry.original_name,
                                     PathToUtf8(PathFromUtf8(entry.path).stem())});
            }
            std::vector<OnlineGameSummary> summaries;
            summaries.reserve(remotes.size());
            std::map<std::string, const sync::RemoteGame*> remote_lookup;
            for (const sync::RemoteGame& remote : remotes) {
                summaries.push_back({remote.system, remote.name, remote.size, remote.present});
                const std::string key = ToLower(remote.system) + "\n" + ToLower(remote.name);
                remote_lookup.try_emplace(key, &remote);
            }
            for (const OnlineGameSummary& missing : FilterMissingOnlineGames(local_ids, summaries)) {
                const std::string key = ToLower(missing.system) + "\n" + ToLower(missing.name);
                const auto found_remote = remote_lookup.find(key);
                if (found_remote == remote_lookup.end() || found_remote->second == nullptr) {
                    continue;
                }
                const sync::RemoteGame& remote = *found_remote->second;
                const std::string id = OnlineEntryId(remote.system, remote.name);
                const std::string cleaned = library::CleanDisplayName(remote.name);

                library::Entry entry;
                entry.id = id;
                entry.system = remote.system;
                entry.name = cleaned.empty() ? remote.name : cleaned;
                entry.original_name = remote.name;
                entry.size_bytes = remote.size;
                if (const auto cover_it = resolved_covers_.find(id);
                    cover_it != resolved_covers_.end() && !cover_it->second.empty()) {
                    entry.cover = cover_it->second;
                } else {
                    unresolved_covers.push_back({id, remote.system, remote.name});
                }
                online_by_id_.emplace(id, remote);
                online_entries.push_back(std::move(entry));
            }
        }

        std::vector<library::Entry> all_games = local_games;
        all_games.insert(all_games.end(), online_entries.begin(), online_entries.end());
        std::sort(all_games.begin(), all_games.end(), [](const library::Entry& a, const library::Entry& b) {
            return ToLower(a.name) < ToLower(b.name);
        });
        std::sort(online_entries.begin(), online_entries.end(), [](const library::Entry& a, const library::Entry& b) {
            return ToLower(a.name) < ToLower(b.name);
        });

        const std::vector<streaming::PairedPcTab> paired_pcs =
            streaming::BuildPairedPcTabs(artemis::LoadSavedHosts());

        // The consoles that have local or online games (plus always-discoverable streaming consoles), in plugin order.
        systems_.clear();
        for (const plugins::Console& console : svc.plugins->Consoles()) {
            if (HasSystem(all_games, console.id) || console.id == "pcstream") {
                systems_.push_back(console.id);
            }
        }
        for (const library::Entry& game : all_games) {
            if (std::find(systems_.begin(), systems_.end(), game.system) == systems_.end()) {
                systems_.push_back(game.system);
            }
        }
        // The chips: all, favourites, online, collections, consoles, paired PCs.
        filters_.clear();
        filters_.push_back({"", Tr("library.all")});
        if (std::any_of(local_games.begin(), local_games.end(),
                        [](const library::Entry& game) { return game.favourite; })) {
            filters_.push_back({"fav", Tr("home.favourites")});
        }
        if (!online_entries.empty()) {
            filters_.push_back({"online", "Online"});
        }
        for (const std::string& name : Collections()) {
            filters_.push_back({"c:" + name, name});
        }
        for (const std::string& system : systems_) {
            filters_.push_back({"s:" + system, SystemName(system)});
        }
        // Dedicated tab for each paired PC right alongside the game & console tabs!
        for (const streaming::PairedPcTab& pc : paired_pcs) {
            filters_.push_back({"pc:" + pc.host_id, pc.label});
        }
        if (std::none_of(filters_.begin(), filters_.end(),
                         [&](const auto& filter) { return filter.first == filter_; })) {
            filter_.clear();
        }
        const bool is_paired_pc = filter_.starts_with("pc:");
        std::optional<streaming::HostProfile> active_pc =
            is_paired_pc ? artemis::FindPairedHost(filter_.substr(3)) : std::nullopt;
        if (is_paired_pc && !active_pc) {
            filter_.clear();
        }

        std::vector<library::Entry> games;
        if (filter_ == "fav") {
            games = local_games;
            std::erase_if(games, [](const library::Entry& game) { return !game.favourite; });
        } else if (filter_ == "online") {
            games = std::move(online_entries);
        } else if (filter_.starts_with("c:")) {
            games = CollectionGames(filter_.substr(2));
            std::sort(games.begin(), games.end(),
                      [](const library::Entry& a, const library::Entry& b) { return a.name < b.name; });
        } else if (filter_.starts_with("s:")) {
            games = std::move(all_games);
            std::erase_if(games, [&](const library::Entry& game) { return game.system != filter_.substr(2); });
        } else {
            games = std::move(all_games);
        }
        SortGames(games, LibrarySort());

        ui::Node* content = BuildRailFrame(*this, "");
        content->gap = 10;
        ui::Node* header = content->Add(ui::MakeBox(ui::Axis::Row, 16));
        header->align = ui::Align::End;
        header->Emplace<ui::Label>(active_pc ? active_pc->name : Tr("library.title"), svc.theme->text_title,
                                   gfx::FONT_BOLD);
        auto* count = header->Emplace<ui::Label>(
            active_pc ? std::format("{} app{}", active_pc->apps.size(), active_pc->apps.size() == 1 ? "" : "s")
                      : GameCount(games.size()));
        count->tone = ui::Tone::Dim;
        count->pad_bottom = 6;
        if (active_pc) {
            auto* status = header->Emplace<ui::Label>(artemis::HostStatusSummary(*active_pc));
            status->tone = ui::Tone::Dim;
            status->pad_bottom = 6;
        } else {
            auto* order =
                header->Emplace<ui::Label>(TrF("library.sorted_by", SortNames()[static_cast<int>(LibrarySort())]));
            order->tone = ui::Tone::Dim;
            order->pad_bottom = 6;
            if (remote_job_ && !remote_job_->Finished()) {
                auto* loading = header->Emplace<ui::Label>("Loading online games\xE2\x80\xA6");
                loading->tone = ui::Tone::Dim;
                loading->pad_bottom = 6;
            }
        }

        ui::Node* chips = content->Add(ui::MakeShelf(8));
        chips->id = "library.chips";
        chips->SetPadding(8, 6);
        for (const auto& [key, text] : filters_) {
            AddChip(chips, key, text);
        }

        if (active_pc) {
            const float room = RailContentWidth(width_, PageHeight(), svc.theme->margin) - 10;
            artemis::BuildPairedPcTabContent(
                content, *active_pc, room, LibraryListView(), nullptr,
                [this] { filter_.clear(); });
            return;
        }

        banner_ = content->Emplace<LibraryDownloadBanner>([this] { CancelActiveDownload(); });
        cancel_btn_ = banner_->cancel_btn;
        banner_->visible = !downloads_.empty();
        if (cancel_btn_) {
            cancel_btn_->visible = !downloads_.empty();
        }
        SyncBannerState();

        if (!unresolved_covers.empty()) {
            StartCoverJob(std::move(unresolved_covers));
        }

        if (games.empty()) {
            if (filter_ == "s:pcstream") {
                content->Emplace<ui::Label>(Tr("artemis.discover_summary"))->tone = ui::Tone::Dim;
                ui::Node* actions = content->Add(ui::MakeBox(ui::Axis::Row, 12));
                actions->pad_top = 8;
                for (const streaming::PairedPcTab& pc : paired_pcs) {
                    auto* open_pc = actions->Emplace<ui::Button>(
                        pc.label, [this, id = pc.host_id] { SetFilter("pc:" + id); });
                    open_pc->id = "library.artemis.pc." + pc.host_id;
                    open_pc->width = 220;
                }
                auto* setup = actions->Emplace<ui::Button>(
                    Tr("artemis.add_discover"), [] { Svc().stage->Push("artemis"); });
                setup->id = "library.artemis.discover";
                setup->width = 240;
                auto* cfg = actions->Emplace<ui::Button>(
                    Tr("artemis.stream_settings"),
                    [] { Svc().stage->Push("console", {{"system", "pcstream"}}); });
                cfg->id = "library.artemis.settings";
                cfg->width = 220;
                return;
            }
            content->Emplace<ui::Label>(filter_.starts_with("c:") ? Tr("collections.empty") : Tr("home.empty_message"))
                ->tone = ui::Tone::Dim;
            return;
        }
        if (LibraryListView()) {
            BuildList(content, games);
            return;
        }
        GameTileOptions options;
        options.id_prefix = "library";
        options.show_badge = !filter_.starts_with("s:");
        options.on_activate = [this](const library::Entry& game) {
            if (IsOnlineEntryId(game.id)) {
                if (const DownloadEntry* dl = FindDownload(game.id); dl != nullptr && !dl->job->Finished()) {
                    ActivateOnlineGame(game.id);
                } else {
                    Svc().stage->Push("details", {{"id", game.id}});
                }
            } else {
                Svc().stage->Push("details", {{"id", game.id}});
            }
        };
        options.on_focus = [this](const library::Entry& game) { selected_ = game.id; };
        options.on_created = [this](GameTile* tile, const library::Entry& game) {
            if (!IsOnlineEntryId(game.id)) {
                return;
            }
            tile->online = true;
            tile->online_size = game.size_bytes;
            tiles_by_id_[game.id] = tile;
            if (const DownloadEntry* dl = FindDownload(game.id)) {
                const bool queued = dl->job->State() == JobState::Queued || dl->job->Message() == "Queued";
                tile->SetDownloadState(true, queued, dl->job->CancelRequested(), dl->job->Progress());
            }
        };
        const float room = RailContentWidth(width_, PageHeight(), svc.theme->margin) - 10;
        ui::Node* grid = AddGameGrid(content, games, GridColumns(room), std::move(options));
        grid->id = "library.grid";
    }

    void OnShow() override {
        sync::Engine* engine = SyncSvc();
        const std::string now_active = engine ? engine->Active() : std::string();
        const std::uint64_t now_sync_rev = engine ? engine->RemoteGamesRevision() : 0;
        const bool sync_enabled = SyncGamesEnabled(engine);
        const std::size_t now_count = sync_enabled ? engine->RemoteGames().size() : 0;
        if (GamesRevision() != revision_ || now_active != active_provider_ || now_sync_rev != sync_revision_ ||
            (sync_enabled && !remote_requested_) || now_count != remote_count_) {
            Rebuild();
        }
    }

    void Update(ui::Context&) override {
        if (GamesRevision() != revision_ || CanvasWidth() != width_) {
            Rebuild();
            return;
        }
        if (remote_job_ && remote_job_->Finished() && !remote_shown_) {
            remote_shown_ = true;
            Rebuild();
            return;
        }
        sync::Engine* engine = SyncSvc();
        const std::string now_active = engine ? engine->Active() : std::string();
        const std::uint64_t now_sync_rev = engine ? engine->RemoteGamesRevision() : 0;
        const bool sync_enabled = SyncGamesEnabled(engine);
        const std::size_t now_count = sync_enabled ? engine->RemoteGames().size() : 0;
        if (now_active != active_provider_ || now_sync_rev != sync_revision_ ||
            (!sync_enabled && remote_requested_) ||
            (sync_enabled && (!remote_requested_ ||
                              ((!remote_job_ || remote_job_->Finished()) && now_count != remote_count_)))) {
            Rebuild();
            return;
        }

        DrainCoverResults();

        for (auto it = deletes_.begin(); it != deletes_.end();) {
            if (it->job->Finished()) {
                const JobState st = it->job->State();
                if (st == JobState::Done) {
                    Svc().stage->Toast("Deleted \"" + it->title + "\" from online library.", 3.5f);
                    TouchGames();
                } else if (st == JobState::Cancelled) {
                    Svc().stage->Toast("Delete cancelled.", 2.5f);
                } else {
                    Svc().stage->Toast(it->job->Error(), 4.0f);
                }
                it = deletes_.erase(it);
            } else {
                ++it;
            }
        }

        bool completed_any = false;
        for (auto it = downloads_.begin(); it != downloads_.end();) {
            if (it->job->Finished()) {
                const JobState st = it->job->State();
                if (st == JobState::Done) {
                    Svc().stage->Toast("Downloaded. It is in your library.", 4.0f);
                } else if (st == JobState::Cancelled) {
                    Svc().stage->Toast("Download cancelled.", 2.5f);
                } else {
                    Svc().stage->Toast(it->job->Error(), 4.0f);
                }
                if (auto tile_it = tiles_by_id_.find(it->id); tile_it != tiles_by_id_.end()) {
                    tile_it->second->SetDownloadState(false, false, false, -1.0f);
                }
                ++completed_in_batch_;
                it = downloads_.erase(it);
                completed_any = true;
            } else {
                ++it;
            }
        }
        if (downloads_.empty()) {
            completed_in_batch_ = 0;
        }
        for (const DownloadEntry& dl : downloads_) {
            if (auto tile_it = tiles_by_id_.find(dl.id); tile_it != tiles_by_id_.end()) {
                const bool queued = dl.job->State() == JobState::Queued || dl.job->Message() == "Queued";
                tile_it->second->SetDownloadState(true, queued, dl.job->CancelRequested(), dl.job->Progress());
            }
        }
        if (banner_) {
            const bool show = !downloads_.empty();
            banner_->visible = show;
            if (cancel_btn_) {
                cancel_btn_->visible = show;
            }
            if (show) {
                SyncBannerState();
            } else if (completed_any && cancel_btn_ != nullptr && Focus() == cancel_btn_) {
                focus_grid_ = true;
            }
        }

        if (focus_grid_) {
            focus_grid_ = false;
            std::vector<ui::Node*> tiles;
            const std::string target_id =
                filter_.starts_with("pc:") ? ("paired_pc.apps." + filter_.substr(3)) : std::string("library.grid");
            if (ui::Node* grid = Root().FindById(target_id)) {
                grid->CollectFocusable(tiles);
            }
            if (!tiles.empty()) {
                SetFocus(tiles.front());
            }
        }
    }

    bool OnNav(input::Nav nav) override {
        switch (nav) {
        case input::Nav::ShoulderL:
        case input::Nav::ShoulderR:
            StepFilter(nav == input::Nav::ShoulderR ? 1 : -1);
            return true;
        case input::Nav::Option:
            if (filter_.starts_with("pc:")) {
                Svc().stage->Push("paired_pc", {{"host", filter_.substr(3)}});
                return true;
            }
            if (OnGame()) {
                if (IsOnlineEntryId(selected_)) {
                    ActivateOnlineGame(selected_);
                } else {
                    StartGame(selected_);
                }
            }
            return true;
        case input::Nav::Extra:
            if (OnGame()) {
                if (IsOnlineEntryId(selected_)) {
                    ConfirmDeleteOnlineGame(selected_);
                } else if (const auto game = Svc().library->Find(selected_)) {
                    Svc().library->SetFavourite(game->id, !game->favourite);
                    Svc().stage->Toast(TrF(game->favourite ? "home.unfavourited" : "home.favourited", game->name),
                                       2.0f);
                }
            }
            return true;
        case input::Nav::Menu:
            Svc().stage->Push("library_options");
            return true;
        case input::Nav::View:
            SetLibrarySort(static_cast<Sort>((static_cast<int>(LibrarySort()) + 1) %
                                             static_cast<int>(SortNames().size())));
            return true;
        case input::Nav::Back:
            if (Svc().stage->Depth() > 1) {
                Svc().stage->Pop();
            } else {
                Svc().stage->Replace("home");
            }
            return true;
        default:
            return false;
        }
    }

    std::vector<ui::Hint> Hints() const override {
        if (filter_.starts_with("pc:")) {
            return {{input::Nav::Confirm, "Stream"},
                    {input::Nav::Option, "PC Options"},
                    {input::Nav::ShoulderR, Tr("hint.next_filter")},
                    {input::Nav::Back, Tr("common.back")}};
        }
        const bool on_game = OnGame();
        const bool on_online = on_game && IsOnlineEntryId(selected_);
        bool online_downloading = false;
        std::string confirm = Tr("hint.select");
        if (on_online) {
            const DownloadEntry* dl = FindDownload(selected_);
            online_downloading = dl != nullptr && !dl->job->Finished();
            confirm = online_downloading ? "Cancel" : Tr("hint.details");
        } else if (on_game) {
            confirm = Tr("hint.details");
        }
        std::vector<ui::Hint> hints{{input::Nav::Confirm, std::move(confirm)}};
        if (on_game && !on_online) {
            hints.push_back({input::Nav::Option, Tr("hint.start")});
            hints.push_back({input::Nav::Extra, Tr("hint.favourite")});
        } else if (on_game && on_online) {
            hints.push_back({input::Nav::Option, online_downloading ? "Cancel" : "Download"});
            if (!online_downloading) {
                hints.push_back({input::Nav::Extra, "Delete"});
            }
        }
        hints.push_back({input::Nav::View, Tr("hint.sort")});
        hints.push_back({input::Nav::Menu, Tr("hint.options")});
        hints.push_back({input::Nav::ShoulderR, Tr("hint.next_filter")});
        hints.push_back({input::Nav::Back, Tr("common.back")});
        return hints;
    }

private:
    static bool SyncGamesEnabled(sync::Engine* engine) {
        if (engine == nullptr) {
            return false;
        }
        const std::string active = engine->Active();
        return OnlineGamesSyncEnabled(active, engine->Categories(active)) || engine->HasLanSource();
    }

    void EnsureRemoteGamesLoading() {
        sync::Engine* engine = SyncSvc();
        if (!SyncGamesEnabled(engine)) {
            remote_job_.reset();
            remote_requested_ = false;
            remote_shown_ = false;
            active_provider_.clear();
            return;
        }
        const std::string active = engine->Active();
        if (!remote_requested_ || active != active_provider_) {
            active_provider_ = active;
            remote_requested_ = true;
            remote_job_ = engine->RefreshRemoteGames();
            remote_shown_ = remote_job_ && remote_job_->Finished();
        }
    }

    void DrainCoverResults() {
        if (!cover_state_) {
            return;
        }
        std::vector<CoverResult> ready;
        {
            std::lock_guard lock(cover_state_->mutex);
            ready.swap(cover_state_->ready);
        }
        for (CoverResult& item : ready) {
            if (!item.path.empty()) {
                resolved_covers_[item.id] = item.path;
                if (auto tile_it = tiles_by_id_.find(item.id); tile_it != tiles_by_id_.end()) {
                    tile_it->second->image_path = item.path;
                }
            }
        }
    }

    void StartCoverJob(std::vector<CoverTask> tasks) {
        DrainCoverResults();
        if (cover_job_) {
            cover_job_->Cancel();
            cover_job_.reset();
        }
        if (tasks.empty() || Svc().library == nullptr || Svc().jobs == nullptr) {
            return;
        }
        auto state = std::make_shared<CoverQueueState>();
        cover_state_ = state;
        library::Library* library = Svc().library;
        cover_job_ = Svc().jobs->Run("Library online covers", [library, state, tasks = std::move(tasks)](Job& job) {
            for (const CoverTask& task : tasks) {
                if (job.CancelRequested()) {
                    break;
                }
                std::string path =
                    library->ResolveCoverForName(task.system, task.name, [&job] { return job.CancelRequested(); });
                if (job.CancelRequested()) {
                    break;
                }
                if (!path.empty()) {
                    std::lock_guard lock(state->mutex);
                    state->ready.push_back({task.id, std::move(path)});
                }
            }
            return Status{};
        });
    }

    const DownloadEntry* FindDownload(const std::string& id) const {
        for (const DownloadEntry& dl : downloads_) {
            if (dl.id == id) {
                return &dl;
            }
        }
        return nullptr;
    }

    DownloadEntry* FindDownloadMut(const std::string& id) {
        for (DownloadEntry& dl : downloads_) {
            if (dl.id == id) {
                return &dl;
            }
        }
        return nullptr;
    }

    DownloadEntry* ActiveDownload() {
        for (DownloadEntry& dl : downloads_) {
            if (!dl.job->Finished() && dl.job->State() == JobState::Running && dl.job->Message() != "Queued") {
                return &dl;
            }
        }
        return downloads_.empty() ? nullptr : &downloads_.front();
    }

    void SyncBannerState() {
        if (!banner_ || downloads_.empty()) {
            return;
        }
        const DownloadEntry* active = ActiveDownload();
        if (active == nullptr) {
            return;
        }
        const std::size_t total = completed_in_batch_ + downloads_.size();
        const std::size_t pos = std::min(completed_in_batch_ + 1, total);
        const bool queued = active->job->State() == JobState::Queued || active->job->Message() == "Queued";
        const std::string cleaned = library::CleanDisplayName(active->game.name);
        LibraryBannerState state;
        state.id = active->id;
        state.title = cleaned.empty() ? active->game.name : cleaned;
        state.system = active->game.system;
        state.total_bytes = active->game.size;
        state.progress = active->job->Progress();
        state.queued = queued;
        state.cancelling = active->job->CancelRequested();
        state.queue_pos = pos;
        state.queue_total = total;
        banner_->SetState(std::move(state));
    }

    void ActivateOnlineGame(const std::string& id) {
        if (DownloadEntry* dl = FindDownloadMut(id)) {
            if (!dl->job->Finished() && !dl->job->CancelRequested()) {
                dl->job->Cancel();
                if (auto tile_it = tiles_by_id_.find(id); tile_it != tiles_by_id_.end()) {
                    tile_it->second->SetDownloadState(true, false, true, dl->job->Progress());
                }
                SyncBannerState();
            }
            return;
        }
        const auto found = online_by_id_.find(id);
        if (found == online_by_id_.end() || SyncSvc() == nullptr) {
            return;
        }
        const sync::RemoteGame remote = found->second;
        const std::string cleaned = library::CleanDisplayName(remote.name);
        const std::string title = cleaned.empty() ? remote.name : cleaned;
        const std::weak_ptr<bool> alive = alive_;
        Svc().stage->Confirm(
            TrF("Download {}?", title),
            SizeText(remote.size) + "  \xC2\xB7  Downloads to your sync games folder.",
            "Download", [this, alive, id, remote] {
                if (alive.expired() || SyncSvc() == nullptr || FindDownload(id) != nullptr) {
                    return;
                }
                JobPtr job = SyncSvc()->StartDownload(remote);
                if (!job) {
                    Svc().stage->Toast("Download could not start.", 3.0f);
                    return;
                }
                downloads_.push_back({id, remote, job});
                if (auto tile_it = tiles_by_id_.find(id); tile_it != tiles_by_id_.end()) {
                    const bool queued = job->State() == JobState::Queued || job->Message() == "Queued";
                    tile_it->second->SetDownloadState(true, queued, false, job->Progress());
                }
                if (banner_) {
                    banner_->visible = true;
                    if (cancel_btn_) {
                        cancel_btn_->visible = true;
                    }
                    SyncBannerState();
                }
            });
    }

    void ConfirmDeleteOnlineGame(const std::string& id) {
        if (const DownloadEntry* dl = FindDownload(id); dl != nullptr && !dl->job->Finished()) {
            Svc().stage->Toast("Cancel the download before deleting.", 3.0f);
            return;
        }
        for (const DeleteEntry& del : deletes_) {
            if (del.id == id && !del.job->Finished()) {
                return;
            }
        }
        const auto found = online_by_id_.find(id);
        if (found == online_by_id_.end() || SyncSvc() == nullptr) {
            return;
        }
        const sync::RemoteGame remote = found->second;
        const std::string cleaned = library::CleanDisplayName(remote.name);
        const std::string title = cleaned.empty() ? remote.name : cleaned;
        const std::weak_ptr<bool> alive = alive_;
        Svc().stage->Confirm(
            "Delete from online library?",
            std::format("Move \"{}\" ({}) to your sync provider's trash?", title, SizeText(remote.size)), "Delete",
            [this, alive, id, remote, title] {
                if (alive.expired() || SyncSvc() == nullptr) {
                    return;
                }
                JobPtr job = SyncSvc()->StartDeleteRemoteGame(remote);
                if (!job) {
                    Svc().stage->Toast("Could not delete from online library.", 3.5f);
                    return;
                }
                deletes_.push_back({id, title, job});
            });
    }

    void CancelActiveDownload() {
        DownloadEntry* active = ActiveDownload();
        if (active != nullptr && !active->job->Finished() && !active->job->CancelRequested()) {
            active->job->Cancel();
            if (auto tile_it = tiles_by_id_.find(active->id); tile_it != tiles_by_id_.end()) {
                tile_it->second->SetDownloadState(true, false, true, active->job->Progress());
            }
            SyncBannerState();
        }
    }

    std::string OnlineListValue(const library::Entry& game) const {
        if (const DownloadEntry* dl = FindDownload(game.id)) {
            if (dl->job->CancelRequested()) {
                return "Cancelling\xE2\x80\xA6";
            }
            if (dl->job->State() == JobState::Queued || dl->job->Message() == "Queued") {
                return "Queued";
            }
            const float progress = dl->job->Progress();
            if (progress >= 0.0f) {
                return std::format("Downloading {}%",
                                   std::clamp(static_cast<int>(std::lround(progress * 100.0f)), 0, 100));
            }
            return "Downloading\xE2\x80\xA6";
        }
        return game.size_bytes > 0 ? ("Online  \xC2\xB7  " + SizeText(game.size_bytes)) : std::string("Online");
    }

    static float CanvasWidth() {
        const float width = Svc().canvas->Width();
        return width > 0 ? width : 1280.0f;
    }

    static bool HasSystem(const std::vector<library::Entry>& games, const std::string& system) {
        return std::any_of(games.begin(), games.end(),
                           [&](const library::Entry& game) { return game.system == system; });
    }

    bool OnGame() const {
        return !selected_.empty() && Focus() && Focus()->id == "library." + selected_;
    }

    // The compact layout: one row per game with its console and records.
    void BuildList(ui::Node* content, const std::vector<library::Entry>& games) {
        ui::Node* list = content->Add(ui::MakeList(6));
        list->id = "library.grid";
        list->pad_right = Svc().theme->margin;
        list->pad_bottom = 24;
        for (const library::Entry& game : games) {
            ui::RowSpec spec;
            spec.kind = ui::RowSpec::Kind::Value;
            spec.id = "library." + game.id;
            spec.label = game.name;
            if (IsOnlineEntryId(game.id)) {
                spec.value = [this, game] { return OnlineListValue(game); };
                spec.action = [this, id = game.id] {
                    if (const DownloadEntry* dl = FindDownload(id); dl != nullptr && !dl->job->Finished()) {
                        ActivateOnlineGame(id);
                    } else {
                        Svc().stage->Push("details", {{"id", id}});
                    }
                };
            } else {
                spec.value = [text = RecordsLine(game)] { return text; };
                spec.action = [id = game.id] { Svc().stage->Push("details", {{"id", id}}); };
            }
            auto* row = list->Emplace<ui::Row>(std::move(spec));
            row->id = "library." + game.id;
            row->on_focus = [this, id = game.id] { selected_ = id; };
        }
    }

    void AddChip(ui::Node* chips, const std::string& system, const std::string& text) {
        auto* chip = chips->Emplace<ui::Button>(text, [this, system] { SetFilter(system); });
        chip->id = "library.chip." + system;
        chip->height = 40;
        chip->selected = system == filter_;
    }

    void SetFilter(const std::string& system) {
        if (system != filter_) {
            filter_ = system;
            selected_.clear();
            Rebuild(false);
        }
    }

    void StepFilter(int direction) {
        std::vector<std::string> all;
        for (const auto& filter : filters_) {
            all.push_back(filter.first);
        }
        const auto it = std::find(all.begin(), all.end(), filter_);
        const int count = static_cast<int>(all.size());
        const int index = it == all.end() ? 0 : static_cast<int>(it - all.begin());
        SetFilter(all[static_cast<std::size_t>(((index + direction) % count + count) % count)]);
        focus_grid_ = true;
    }

    struct DeleteEntry {
        std::string id;
        std::string title;
        JobPtr job;
    };

    std::vector<std::string> systems_;
    std::vector<std::pair<std::string, std::string>> filters_; // key, text
    std::string filter_, selected_;
    bool filter_set_ = false, focus_grid_ = false;
    float width_ = 0;
    std::uint64_t revision_ = 0;
    std::uint64_t sync_revision_ = 0;

    std::string active_provider_;
    JobPtr remote_job_;
    bool remote_requested_ = false;
    bool remote_shown_ = false;
    std::size_t remote_count_ = 0;

    std::map<std::string, sync::RemoteGame> online_by_id_;
    std::map<std::string, GameTile*> tiles_by_id_;
    std::map<std::string, std::string> resolved_covers_;
    JobPtr cover_job_;
    std::shared_ptr<CoverQueueState> cover_state_;
    std::vector<DownloadEntry> downloads_;
    std::vector<DeleteEntry> deletes_;
    std::size_t completed_in_batch_ = 0;
    LibraryDownloadBanner* banner_ = nullptr;
    ui::Button* cancel_btn_ = nullptr;
    std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
};

} // namespace

DEN_REGISTER_SCREEN("library", LibraryScreen);
DEN_REGISTER_RAIL(10, "Library", "library");

} // namespace den::app
