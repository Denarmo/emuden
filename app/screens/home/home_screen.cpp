// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// The first screen: the rail, a clock, the selected game's name and records, and shelves of
// covers (Continue from any device, recently played, favourites, one per console, plus always-
// visible streaming consoles like PC Streaming / Artemis) over the selected cover, blurred.

#include <algorithm>
#include <ctime>
#include <format>
#include <functional>
#include <map>
#include <optional>

#include "den/app/launch.h"
#include "den/app/boot.h"
#include "den/app/app.h"
#include "den/app/frame.h"
#include "den/app/collections.h"
#include "den/app/continue_row.h"
#include "den/app/registry.h"
#include "den/base/files.h"
#include "den/platform/pal.h"
#include "den/streaming/types.h"
#include "den/app/game_widgets.h"
#include "den/app/games.h"
#include "den/app/strings.h"
#include "den/app/interfaces.h"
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

constexpr int RECENT_LIMIT = 12;
constexpr double CONTINUE_POLL = 2.0; // seconds between looks at what Continue shows
constexpr std::int64_t ADDED_WINDOW = 30 * 24 * 3600; // "recently" added: the last 30 days

// Consoles that are streaming services (no local ROMs needed to show on the main menu).
bool IsAlwaysVisibleStreamingConsole(const std::string& system_id) {
    return system_id == "pcstream";
}

// The games added lately, newest first; none when that is the whole library (a first scan).
std::vector<library::Entry> RecentlyAdded(std::size_t library_size) {
    const std::int64_t since = static_cast<std::int64_t>(std::time(nullptr)) - ADDED_WINDOW;
    std::vector<library::Entry> games = WithoutHidden(Svc().library->RecentlyAdded(-1));
    std::erase_if(games, [&](const library::Entry& game) { return game.added < since; });
    if (games.size() >= library_size) {
        return {};
    }
    if (games.size() > RECENT_LIMIT) {
        games.resize(RECENT_LIMIT);
    }
    return games;
}

class HomeScreen final : public ui::Page {
public:
    void Build() override {
        Services& svc = Svc();
        revision_ = GamesRevision();
        selected_.clear();
        ui::Node* content = BuildRailFrame(*this, "");
        content->gap = 4;

        ui::Node* header = content->Add(ui::MakeBox(ui::Axis::Row, 16));
        header->pad_right = svc.theme->margin + SafeMargins().right;
        header->align = ui::Align::Center;
        name_ = header->Emplace<ui::Label>(Tr("home.title"), svc.theme->text_title, gfx::FONT_BOLD);
        name_->grow = 1;
        clock_ = header->Emplace<ui::Label>(ClockText(), svc.theme->text_heading);
        clock_->tone = ui::Tone::Dim;
        records_ = content->Emplace<ui::Label>(" ");
        records_->tone = ui::Tone::Dim;
        records_->pad_bottom = 6;

        // Once one or more PCs are paired, show a dedicated tab for each paired PC right next to Games!
        const std::vector<streaming::HostProfile> saved_hosts = artemis::LoadSavedHosts();
        paired_tabs_ = streaming::BuildPairedPcTabs(saved_hosts);
        if (!active_pc_tab_.empty() &&
            std::none_of(paired_tabs_.begin(), paired_tabs_.end(),
                         [&](const streaming::PairedPcTab& t) { return t.host_id == active_pc_tab_; })) {
            active_pc_tab_.clear();
        }
        if (!paired_tabs_.empty()) {
            ui::Node* tabs = content->Add(ui::MakeShelf(8));
            tabs->id = "home.tabs";
            tabs->SetPadding(6, 4);
            auto* games_tab = tabs->Emplace<ui::Button>(Tr("artemis.games_tab"), [this] { SetActivePcTab(""); });
            games_tab->id = "home.tab.games";
            games_tab->height = 38;
            games_tab->selected = active_pc_tab_.empty();
            for (const streaming::PairedPcTab& tab : paired_tabs_) {
                auto* pc_tab = tabs->Emplace<ui::Button>(tab.label, [this, id = tab.host_id] { SetActivePcTab(id); });
                pc_tab->id = "home.tab.pc." + tab.host_id;
                pc_tab->height = 38;
                pc_tab->selected = (active_pc_tab_ == tab.host_id);
            }
        }

        if (!active_pc_tab_.empty()) {
            if (const auto host = artemis::FindPairedHost(active_pc_tab_)) {
                name_->text = host->name;
                records_->text = artemis::HostStatusSummary(*host);
                backdrop_.Set("");
                const float room = RailContentWidth(PageWidth(), PageHeight(), svc.theme->margin) - 10;
                artemis::BuildPairedPcTabContent(
                    content, *host, room, false,
                    [this](const std::string& title, const std::string& subtitle) {
                        selected_.clear();
                        name_->text = title;
                        records_->text = subtitle;
                        backdrop_.Set("");
                    },
                    [this] { active_pc_tab_.clear(); });
                return;
            }
            active_pc_tab_.clear();
        }

        const std::vector<library::Entry> games = WithoutHidden(svc.library->Entries());
        if (games.empty()) {
            BuildEmpty(content);
            return;
        }
        ui::Node* list = content->Add(ui::MakeList(18));
        list->id = "home.shelves";
        list->pad_bottom = 24;

        cards_ = ContinueCards();
        signature_ = ContinueSignature(cards_);
        polled_ = pal::NowSeconds();
        AddContinue(list);
        std::vector<library::Entry> recent = WithoutHidden(svc.library->RecentlyPlayed(RECENT_LIMIT));
        std::erase_if(recent, [&](const library::Entry& game) {
            return std::any_of(cards_.begin(), cards_.end(),
                               [&](const ContinueCard& card) { return card.item.game_id == game.id; });
        });
        AddShelf(list, "recent", Tr("home.recently_played"), recent, Tr("home.continue_badge"));
        AddShelf(list, "added", Tr("home.recently_added"), RecentlyAdded(games.size()), "", false);
        AddShelf(list, "favourites", Tr("home.favourites"), WithoutHidden(svc.library->Favourites()), "");
        int collection = 0;
        for (const std::string& name : Collections()) {
            AddShelf(list, std::format("collection{}", collection++), name, CollectionGames(name), "");
        }

        std::map<std::string, std::vector<library::Entry>> by_system;
        for (const library::Entry& game : games) {
            by_system[game.system].push_back(game);
        }
        // Consoles in the plugins' order first, then whatever else the library holds.
        // Streaming consoles (such as PC Streaming / Artemis) always appear alongside consoles.
        for (const plugins::Console& console : svc.plugins->Consoles()) {
            if (IsAlwaysVisibleStreamingConsole(console.id)) {
                const auto it = by_system.find(console.id);
                const std::vector<library::Entry> entries =
                    it != by_system.end() ? it->second : std::vector<library::Entry>{};
                AddArtemisShelf(list, console, entries);
                if (it != by_system.end()) {
                    by_system.erase(it);
                }
            } else if (const auto it = by_system.find(console.id); it != by_system.end()) {
                AddShelf(list, "system." + console.id, console.name, it->second, "", false);
                by_system.erase(it);
            }
        }
        for (const auto& [system, entries] : by_system) {
            AddShelf(list, "system." + system, SystemName(system), entries, "", false);
        }
    }

    void Update(ui::Context&) override {
        if (BootShowing()) {
            return; // a rebuild mid-boot would disturb the launch transition
        }
        if (GamesRevision() != revision_) {
            Rebuild();
            return;
        }
        if (focus_news_ && !continue_tiles_.empty()) {
            focus_news_ = false;
            SetFocus(continue_tiles_.front().first);
        }
        if (const double now = pal::NowSeconds(); now - polled_ >= CONTINUE_POLL) {
            polled_ = now;
            if (ContinueSignature(ContinueCards()) != signature_) {
                Rebuild();
                return;
            }
            for (auto& [tile, card] : continue_tiles_) {
                tile->line = ContinueLine(card); // "5 min ago" moves on
            }
        }
        if (clock_) {
            clock_->text = ClockText();
        }
    }

    void Draw(ui::Context& ctx, const gfx::Rect& area) override {
        // Behind the content only: the rail keeps its plain tint.
        const float rail = RailWidth(ctx.canvas->Width(), ctx.canvas->Height());
        backdrop_.Draw(ctx, gfx::Rect{rail, 0, ctx.canvas->Width() - rail, ctx.canvas->Height()});
        ui::Page::Draw(ctx, area);
    }

    void OnShow() override {
        if (GamesRevision() != revision_) {
            Rebuild();
            return;
        }
        RefreshContinue();
    }

    bool OnEvent(const input::Event& event) override {
        using Type = input::Event::Type;
        if (event.type == Type::PointerUp) {
            by_pointer_ = true;
        } else if (event.type == Type::Nav) {
            by_pointer_ = false;
        }
        return false;
    }

    bool OnNav(input::Nav nav) override {
        ui::Stage& stage = *Svc().stage;
        switch (nav) {
        case input::Nav::ShoulderL:
        case input::Nav::ShoulderR:
            if (!paired_tabs_.empty()) {
                StepPcTab(nav == input::Nav::ShoulderR ? 1 : -1);
                return true;
            }
            return false;
        case input::Nav::Option:
            if (!active_pc_tab_.empty()) {
                stage.Push("paired_pc", {{"host", active_pc_tab_}});
                return true;
            }
            if (OnGame() && Svc().library->Find(selected_)) {
                stage.Push("details", {{"id", selected_}});
            }
            return true;
        case input::Nav::Extra:
            if (const auto game = OnGame() ? Svc().library->Find(selected_) : std::nullopt) {
                Svc().library->SetFavourite(game->id, !game->favourite);
                stage.Toast(TrF(game->favourite ? "home.unfavourited" : "home.favourited", game->name), 2.0f);
            }
            return true;
        case input::Nav::View:
            stage.Replace("search");
            return true;
        case input::Nav::Back:
            return true; // the first page: nowhere to go back to
        default:
            return false;
        }
    }

    std::vector<ui::Hint> Hints() const override {
        if (!active_pc_tab_.empty()) {
            return {{input::Nav::Confirm, "Stream"},
                    {input::Nav::Option, "PC Options"},
                    {input::Nav::ShoulderR, "Next tab"},
                    {input::Nav::View, Tr("hint.search")}};
        }
        if (!OnGame()) {
            std::vector<ui::Hint> hints{{input::Nav::Confirm, Tr("hint.select")}, {input::Nav::View, Tr("hint.search")}};
            if (!paired_tabs_.empty()) {
                hints.push_back({input::Nav::ShoulderR, Tr("hint.next_filter")});
            }
            return hints;
        }
        return {{input::Nav::Confirm, Tr("hint.start")},
                {input::Nav::Option, Tr("hint.details")},
                {input::Nav::Extra, Tr("hint.favourite")},
                {input::Nav::View, Tr("hint.search")}};
    }

private:
    void SetActivePcTab(const std::string& host_id) {
        if (active_pc_tab_ != host_id) {
            active_pc_tab_ = host_id;
            selected_.clear();
            Rebuild(false);
        }
    }

    void StepPcTab(int direction) {
        std::vector<std::string> ids;
        ids.emplace_back("");
        for (const streaming::PairedPcTab& tab : paired_tabs_) {
            ids.push_back(tab.host_id);
        }
        const auto it = std::find(ids.begin(), ids.end(), active_pc_tab_);
        const int count = static_cast<int>(ids.size());
        const int idx = it == ids.end() ? 0 : static_cast<int>(it - ids.begin());
        SetActivePcTab(ids[static_cast<std::size_t>(((idx + direction) % count + count) % count)]);
    }
    // Whether the focus is on a game (not on the rail or a button).
    bool OnGame() const {
        return !selected_.empty() && Focus() && Focus()->id.ends_with("." + selected_);
    }

    void BuildEmpty(ui::Node* content) {
        name_->text = Tr("home.empty_title");
        records_->text = Tr("home.empty_message");
        ui::Node* row = content->Add(
            ui::MakeBox(BottomRail(PageWidth(), PageHeight()) ? ui::Axis::Column : ui::Axis::Row, 12));
        row->pad_top = 12;
        const auto go = [&](const char* id, const std::string& text, const char* route) {
            if (!Svc().stage->HasRoute(route)) {
                return;
            }
            auto* button = row->Emplace<ui::Button>(text, [route] { Svc().stage->Push(route); });
            button->id = id;
            button->width = 240;
        };
        go("home.add_folders", Tr("home.add_folders"), "folders");
        go("home.open_artemis", Tr("artemis.title"), "artemis");
        go("home.open_settings", Tr("rail.settings"), "settings");

        // Keep PC Streaming (Artemis) visible right on Home even before ROM folders are added.
        if (const auto pcstream = Svc().plugins->FindConsole("pcstream")) {
            ui::Node* list = content->Add(ui::MakeList(14));
            list->id = "home.shelves";
            list->pad_top = 16;
            list->pad_bottom = 24;
            AddArtemisShelf(list, *pcstream, {});
        } else if (!paired_tabs_.empty()) {
            ui::Node* list = content->Add(ui::MakeList(14));
            list->id = "home.shelves";
            list->pad_top = 16;
            list->pad_bottom = 24;
            plugins::Console fallback;
            fallback.id = "pcstream";
            fallback.name = Tr("artemis.title");
            fallback.short_name = "Artemis";
            AddArtemisShelf(list, fallback, {});
        }
    }

    // Continue: wide cards with the moment each game was left, the device and how long ago.
    void AddContinue(ui::Node* list) {
        continue_tiles_.clear();
        if (cards_.empty()) {
            return;
        }
        ui::Node* section = list->Add(ui::MakeBox(ui::Axis::Column, 6));
        auto heading = ui::MakeHeading(Tr("home.continue"));
        heading->size = 20;
        heading->tone = ui::Tone::Dim;
        section->Add(std::move(heading));
        ui::Node* shelf = section->Add(ui::MakeShelf(18));
        shelf->id = "shelf.continue";
        shelf->SetPadding(10, 10);
        shelf->pad_right = 32;
        for (const ContinueCard& card : cards_) {
            auto* tile = shelf->Emplace<ContinueTile>(card);
            tile->id = "continue." + ContinueId(card);
            tile->on_activate = [card] { ChooseContinue(card); };
            tile->on_focus = [this, card] {
                selected_ = ContinueId(card);
                name_->text = card.game.name;
                records_->text = ContinueLine(card);
                backdrop_.Set(card.item.screenshot.empty() ? card.game.cover : PathToUtf8(card.item.screenshot));
            };
            continue_tiles_.emplace_back(tile, card);
        }
        // A session that just came in (or the game just left) takes the selection, once the
        // rebuild has put the old one back.
        focus_news_ = ContinueNews(cards_);
    }

    void AddArtemisShelf(ui::Node* list, const plugins::Console& console,
                         const std::vector<library::Entry>& entries) {
        ui::Node* section = list->Add(ui::MakeBox(ui::Axis::Column, 6));
        auto heading = ui::MakeHeading(console.name);
        heading->size = 20;
        heading->tone = ui::Tone::Dim;
        section->Add(std::move(heading));
        ui::Node* shelf = section->Add(ui::MakeShelf(18));
        shelf->id = "shelf.system." + console.id;
        shelf->SetPadding(10, 10);
        shelf->pad_right = 32;

        GameTileOptions options;
        options.id_prefix = "system." + console.id;
        options.badge = console.short_name.empty() ? "Artemis" : console.short_name;
        options.show_badge = true;
        options.on_activate = [this](const library::Entry& game) {
            if (by_pointer_) {
                Svc().stage->Push("details", {{"id", game.id}});
            } else {
                StartGame(game.id);
            }
        };
        options.on_focus = [this](const library::Entry& game) { Select(game); };
        for (const library::Entry& game : entries) {
            AddGameTile(shelf, game, options);
        }

        // Paired Artemis PCs jump directly to their own tab; unpaired PCs stay in PC Streaming setup.
        const auto saved_hosts = artemis::LoadSavedHosts();
        for (const streaming::HostProfile& host : saved_hosts) {
            if (!host.paired) {
                continue;
            }
            auto* tile = shelf->Emplace<ui::Tile>(host.name, std::string(), COVER_W, COVER_H);
            tile->id = "artemis.host." + host.id;
            tile->badge = host.supports_apollo_virtual_display ? "Apollo" : "Paired PC";
            tile->on_activate = [this, id = host.id] { SetActivePcTab(id); };
            tile->on_focus = [this, host] {
                selected_.clear();
                name_->text = host.name;
                records_->text = artemis::HostStatusSummary(host);
                backdrop_.Set("");
            };
        }

        auto* discover_tile = shelf->Emplace<ui::Tile>(Tr("artemis.add_discover"), std::string(), COVER_W, COVER_H);
        discover_tile->id = "artemis.discover";
        discover_tile->badge = "Artemis";
        discover_tile->on_activate = [] { Svc().stage->Push("artemis"); };
        discover_tile->on_focus = [this] {
            selected_.clear();
            name_->text = Tr("artemis.title");
            records_->text = Tr("artemis.discover_summary");
            backdrop_.Set("");
        };

        auto* settings_tile = shelf->Emplace<ui::Tile>(Tr("artemis.stream_settings"), std::string(), COVER_W, COVER_H);
        settings_tile->id = "artemis.settings";
        settings_tile->badge = "Auto";
        settings_tile->on_activate = [] { Svc().stage->Push("console", {{"system", "pcstream"}}); };
        settings_tile->on_focus = [this] {
            selected_.clear();
            name_->text = Tr("artemis.stream_settings");
            records_->text = Tr("artemis.settings_summary");
            backdrop_.Set("");
        };
    }

    void AddShelf(ui::Node* list, const std::string& id, const std::string& title,
                  const std::vector<library::Entry>& games, const std::string& badge, bool show_badge = true) {
        if (games.empty()) {
            return;
        }
        ui::Node* section = list->Add(ui::MakeBox(ui::Axis::Column, 6));
        auto heading = ui::MakeHeading(title);
        heading->size = 20;
        heading->tone = ui::Tone::Dim;
        section->Add(std::move(heading));
        ui::Node* shelf = section->Add(ui::MakeShelf(18));
        shelf->id = "shelf." + id;
        shelf->SetPadding(10, 10);
        shelf->pad_right = 32;
        GameTileOptions options;
        options.id_prefix = id;
        options.badge = badge;
        options.show_badge = show_badge;
        // A tap opens the game's page; Confirm on a pad or the keyboard starts it.
        options.on_activate = [this](const library::Entry& game) {
            if (by_pointer_) {
                Svc().stage->Push("details", {{"id", game.id}});
            } else {
                StartGame(game.id);
            }
        };
        options.on_focus = [this](const library::Entry& game) { Select(game); };
        for (const library::Entry& game : games) {
            AddGameTile(shelf, game, options);
        }
    }

    void Select(const library::Entry& game) {
        selected_ = game.id;
        name_->text = game.name;
        records_->text = RecordsLine(game);
        backdrop_.Set(game.cover);
    }

    Backdrop backdrop_;
    ui::Label* name_ = nullptr;
    ui::Label* records_ = nullptr;
    ui::Label* clock_ = nullptr;
    std::string selected_;
    std::string active_pc_tab_;
    std::vector<streaming::PairedPcTab> paired_tabs_;
    bool by_pointer_ = false;
    std::uint64_t revision_ = 0;
    std::vector<ContinueCard> cards_;
    std::vector<std::pair<ContinueTile*, ContinueCard>> continue_tiles_;
    std::string signature_;
    double polled_ = 0;
    bool focus_news_ = false;
};

} // namespace

// The chosen interface plugin draws Home when there is one (interface_choice.cpp).
DEN_REGISTRAR([](Registry& r) {
    r.AddScreen("home", []() -> std::unique_ptr<ui::Page> {
        if (std::unique_ptr<ui::Page> chosen = MakeChosenHome()) {
            return chosen;
        }
        return std::make_unique<HomeScreen>();
    });
});
DEN_REGISTER_RAIL(0, "Home", "home");

} // namespace den::app
