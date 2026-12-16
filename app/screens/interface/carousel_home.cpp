// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// The page of every interface plugin layout: consoles as coloured tabs along the top (the
// shoulder buttons step through them), the games ("carousel": one gliding row of covers with
// the selected game's name and records under it; "shelf3d" the same in 3D; "grid", "list",
// "wheel" and "hero" in game_views.h), and the other screens' buttons, over a backdrop in the
// console's colour. The plugin's spec sets
// the colours, art and motion; the page is drawn with a copy of the app's theme in them.

#include <algorithm>
#include <filesystem>
#include <map>
#include <optional>

#include "den/app/launch.h"
#include "den/app/continue_row.h"
#include "den/app/game_widgets.h"
#include "den/app/games.h"
#include "den/app/strings.h"
#include "cover_carousel.h"
#include "game_views.h"
#include "object_shelf.h"
#include "den/app/app.h"
#include "den/app/frame.h"
#include "den/app/registry.h"
#include "den/base/files.h"
#include "den/platform/pal.h"
#include "den/streaming/types.h"
#include "den/app/interfaces.h"
#include "page_widths.h"

namespace den::app {

namespace artemis {
std::vector<streaming::HostProfile> LoadSavedHosts();
std::optional<streaming::HostProfile> FindPairedHost(const std::string& host_id);
std::string HostStatusSummary(const streaming::HostProfile& host);
void LaunchPairedHostApp(const streaming::HostProfile& host, int app_id, const std::string& app_title);
std::filesystem::path HostCoverFile(const streaming::HostProfile& host, int app_id);
bool HasValidImageMagicFile(const std::filesystem::path& path);
void StartCoverFetchJob(const streaming::HostProfile& host, std::vector<streaming::RemoteApp> missing_apps);
} // namespace artemis

std::string EnsurePcStreamCover(const std::string& host_name, const std::string& app_title, bool hdr_supported,
                                bool apollo_vd, gfx::Text& text, const std::filesystem::path& data_dir);

namespace {

constexpr int RECENT_LIMIT = 15;
constexpr int GRADIENT_BANDS = 16;
constexpr double CONTINUE_POLL = 2.0; // seconds between looks at what Continue shows

struct TabData {
    std::string key, label;
    gfx::Color color;
    std::string wallpaper;
    float aspect = 0.75f;
    std::vector<library::Entry> games;
    std::vector<ContinueCard> cards; // the Continue tab: one per game
    std::string paired_host_id;
    std::string paired_host_name;
    std::string paired_address;
    bool paired_apollo_vd = false;
    std::vector<streaming::RemoteApp> remote_apps;
};

std::string PairedAppLine(const TabData& tab, std::size_t index) {
    const std::string dot = "  \xC2\xB7  ";
    std::string line = tab.paired_host_name;
    if (!tab.paired_address.empty()) {
        line += dot + tab.paired_address;
    }
    if (tab.paired_apollo_vd) {
        line += dot + "Apollo Virtual Display";
    }
    if (index < tab.remote_apps.size() && tab.remote_apps[index].hdr_supported) {
        line += dot + "HDR10 \xC2\xB7 Stream";
    }
    return line;
}

// Where the user was, so a game started and left, or a trip to Settings, comes back to it.
struct Place {
    std::string tab, game;
};
Place& Remembered() {
    static Place place;
    return place;
}

gfx::Color Mix(gfx::Color a, gfx::Color b, float t) {
    const auto mix = [&](std::uint8_t x, std::uint8_t y) {
        return static_cast<std::uint8_t>(x + (static_cast<float>(y) - x) * std::clamp(t, 0.0f, 1.0f));
    };
    return gfx::Color{mix(a.r, b.r), mix(a.g, b.g), mix(a.b, b.b), mix(a.a, b.a)};
}

// A console's tab: a pill in its colour when chosen.
class Tab final : public ui::Node {
public:
    Tab(std::string text, gfx::Color color, bool compact = false)
        : text_(std::move(text)), color_(color), compact_(compact) {
        focusable = true;
        height = compact_ ? 38.0f : 44.0f;
    }
    bool chosen = false;

    float FocusRadius(const ui::Theme&) const override {
        return rect.h * 0.5f;
    }

protected:
    ui::Size MeasureContent(ui::Context& ctx) override {
        const float sz = compact_ ? std::max(14.0f, ctx.theme->text_body - 2.0f) : ctx.theme->text_body;
        return {ctx.Text().Measure(text_, sz, gfx::FONT_BOLD) + (compact_ ? 28.0f : 36.0f), height};
    }
    void DrawContent(ui::Context& ctx) override {
        const ui::Theme& theme = *ctx.theme;
        fill_ = ui::Approach(fill_, chosen ? 1.0f : 0.0f, ctx.dt, 12.0f);
        ctx.canvas->FillRect(rect, Mix(theme.panel, color_, fill_), rect.h * 0.5f);
        const float size = compact_ ? std::max(14.0f, theme.text_body - 2.0f) : theme.text_body;
        const float w = ctx.Text().Measure(text_, size, gfx::FONT_BOLD);
        ctx.canvas->DrawText(text_, rect.CenterX() - w * 0.5f, rect.CenterY() - size * 0.62f, size,
                             Mix(theme.text_dim, theme.fg, std::max(fill_, focused ? 1.0f : 0.0f)), gfx::FONT_BOLD);
    }

private:
    std::string text_;
    gfx::Color color_;
    bool compact_ = false;
    float fill_ = 0;
};

// Sleek touch pill button used in the portrait vertical-phone action bar (Play, Details, Manual, Fav).
class ActionPill final : public ui::Node {
public:
    ActionPill(std::string text, bool primary, gfx::Color* accent)
        : text_(std::move(text)), primary_(primary), accent_(accent) {
        focusable = true;
        chrome = true;
        label = text_;
        height = 40.0f;
        grow = primary_ ? 1.35f : 1.0f;
    }
    void SetText(std::string text) {
        text_ = std::move(text);
        label = text_;
    }

    float FocusRadius(const ui::Theme&) const override {
        return rect.h * 0.5f;
    }

protected:
    void DrawContent(ui::Context& ctx) override {
        const ui::Theme& theme = *ctx.theme;
        const gfx::Color fill = primary_ && accent_
                                    ? accent_->WithAlpha(focused ? 0.96f : 0.84f)
                                    : (focused ? theme.panel_strong : theme.panel);
        ctx.canvas->FillRect(rect, fill, rect.h * 0.5f);
        if (!primary_) {
            ctx.canvas->StrokeRect(rect, theme.fg.WithAlpha(0.18f), 1.0f, rect.h * 0.5f);
        }
        const float sz = std::max(13.0f, theme.text_small + 1.0f);
        const std::string shown = ctx.Text().Elide(text_, sz, std::max(12.0f, rect.w - 14.0f), gfx::FONT_BOLD);
        const float tw = ctx.Text().Measure(shown, sz, gfx::FONT_BOLD);
        ctx.canvas->DrawText(shown, rect.CenterX() - tw * 0.5f, rect.CenterY() - sz * 0.62f, sz, theme.fg,
                             gfx::FONT_BOLD);
    }

private:
    std::string text_;
    bool primary_ = false;
    gfx::Color* accent_ = nullptr;
};

class CarouselHome final : public ui::Page {
public:
    explicit CarouselHome(std::shared_ptr<const InterfaceSpec> spec) : spec_(std::move(spec)) {
        theme_ = *Svc().theme;
        theme_.page = spec_->background;
        theme_.fg = spec_->text;
        theme_.text_dim = spec_->dim;
        theme_.panel = spec_->panel;
        theme_.panel_strong = spec_->panel.WithAlpha(std::min(1.0f, spec_->panel.a / 255.0f * 2.2f));
    }

    void Build() override {
        revision_ = GamesRevision();
        carousel_ = nullptr;
        view_ = nullptr;
        below_ = nullptr;
        play_pill_ = nullptr;
        details_pill_ = nullptr;
        manual_pill_ = nullptr;
        fav_pill_ = nullptr;
        action_bar_ = nullptr;

        const float pw = PageWidth();
        const float ph = PageHeight();
        portrait_ = ph > pw * 1.02f;
        bottom_rail_ = BottomRail(pw, ph) || portrait_;

        BuildTabs();
        ui::Node& root = Root();
        root.axis = ui::Axis::Column;
        const Services::SafePadding safe = SafeMargins();
        if (bottom_rail_) {
            root.pad_left = 0;
            root.pad_right = 0;
            root.pad_top = std::max(10.0f, safe.top + 6.0f);
            root.pad_bottom = 0;
            root.gap = 4;
        } else {
            root.pad_left = theme_.margin + safe.left;
            root.pad_right = theme_.margin + safe.right;
            root.pad_top = std::max(18.0f, safe.top + 8.0f);
            root.pad_bottom = std::max(18.0f, safe.bottom + 8.0f);
            root.gap = 6;
        }

        const float h_pad = bottom_rail_ ? (12.0f + safe.left) : 0.0f;
        const float r_pad = bottom_rail_ ? (12.0f + safe.right) : 0.0f;

        ui::Node* bar = root.Add(ui::MakeBox(ui::Axis::Row, bottom_rail_ ? 6.0f : 10.0f));
        bar->align = ui::Align::Center;
        bar->chrome = true;
        bar->pad_left = h_pad;
        bar->pad_right = r_pad;
        ui::Node* strip = bar->Add(ui::MakeBox(ui::Axis::Row, bottom_rail_ ? 8.0f : 10.0f));
        strip->id = "iface.tabs";
        strip->scrollable = true;
        strip->grow = 1;
        strip->width = 0; // the room the clock leaves, however many tabs there are
        strip->SetPadding(bottom_rail_ ? 2.0f : 6.0f, 4.0f);
        tab_nodes_.clear();
        for (std::size_t i = 0; i < tabs_.size(); ++i) {
            auto* tab = strip->Emplace<Tab>(tabs_[i].label, tabs_[i].color, bottom_rail_);
            tab->id = "iface.tab." + tabs_[i].key;
            tab->on_focus = [this, i] { ChooseTab(i, false); };
            tab->on_activate = [this, i] {
                ChooseTab(i, false);
                FocusCarousel();
            };
            tab_nodes_.push_back(tab);
        }
        const float clock_sz = bottom_rail_ ? theme_.text_body : theme_.text_heading;
        clock_ = bar->Emplace<ui::Label>(ClockText(), clock_sz);
        clock_->tone = ui::Tone::Dim;
        clock_->pad_left = bottom_rail_ ? 6.0f : 12.0f;
        clock_->pad_right = bottom_rail_ ? 2.0f : 8.0f;
        clock_->width = Svc().canvas->GetText().Measure("00:00", clock_sz) + (bottom_rail_ ? 14.0f : 28.0f);

        if (tabs_.empty()) {
            BuildEmpty(root);
            if (bottom_rail_) {
                AddBottomRailBar(root, "home", theme_, safe);
            } else {
                AddScreens(root);
            }
            return;
        }
        // The games' showcase: full-width column in portrait, or row with Continue moment in landscape.
        ui::Node* stage = root.Add(ui::MakeBox(portrait_ ? ui::Axis::Column : ui::Axis::Row, portrait_ ? 6.0f : 16.0f));
        stage->grow = 1;
        stage->pad_left = bottom_rail_ ? (6.0f + safe.left) : 0.0f;
        stage->pad_right = bottom_rail_ ? (6.0f + safe.right) : 0.0f;
        if (std::unique_ptr<GameView> view = MakeGameView(spec_)) {
            view_ = view.get();
            carousel_ = view_;
            stage->Add(std::move(view));
        } else if (spec_->layout == "shelf3d") {
            carousel_ = stage->Emplace<ObjectShelf>(spec_);
        } else {
            carousel_ = stage->Emplace<CoverCarousel>(spec_);
        }
        if (!portrait_) {
            carousel_->width = 0; // the room the moment leaves
        }
        moment_ = stage->Emplace<MomentPicture>(0, ui::AUTO);
        moment_->grow = 0.6f; // a little over a third of the row
        moment_->visible = false;
        carousel_->on_select = [this](const library::Entry& game) { ShowGame(game); };
        carousel_->on_activate = [this] { ActivateSelected(); };

        below_ = root.Add(ui::MakeBox(ui::Axis::Column, portrait_ ? 6.0f : 6.0f));
        ui::Node* info = below_->Add(ui::MakeBox(ui::Axis::Column, portrait_ ? 2.0f : 4.0f));
        info->align = ui::Align::Center;
        info->pad_left = h_pad;
        info->pad_right = r_pad;
        info->pad_bottom = portrait_ ? 4.0f : 8.0f;
        info->visible = view_ == nullptr; // those layouts show the game themselves
        name_ = info->Emplace<ui::Label>(" ", portrait_ ? std::max(18.0f, theme_.text_title - 6.0f) : theme_.text_title,
                                         gfx::FONT_BOLD);
        name_->text_align = ui::Align::Center;
        records_ = info->Emplace<ui::Label>(" ", portrait_ ? theme_.text_small : theme_.text_body);
        records_->tone = ui::Tone::Dim;
        records_->text_align = ui::Align::Center;
        position_ = info->Emplace<ui::Label>(" ", theme_.text_small);
        position_->tone = ui::Tone::Dim;
        position_->text_align = ui::Align::Center;

        if (portrait_) {
            // Touch-first action strip so vertical phones can Play, view Details, open 3D Manual,
            // or toggle Favourite in every theme (Shelf, Hero, Carousel, Grid, List, Wheel).
            action_bar_ = below_->Add(ui::MakeBox(ui::Axis::Row, 8));
            action_bar_->id = "iface.actions";
            action_bar_->chrome = true;
            action_bar_->pad_left = h_pad;
            action_bar_->pad_right = r_pad;
            action_bar_->pad_bottom = 4.0f;

            play_pill_ = action_bar_->Emplace<ActionPill>("Play", true, &color_);
            play_pill_->id = "iface.action.play";
            play_pill_->on_activate = [this] { ActivateSelected(); };

            details_pill_ = action_bar_->Emplace<ActionPill>("Details", false, &color_);
            details_pill_->id = "iface.action.details";
            details_pill_->on_activate = [this] { OpenSelectedDetails(); };

            manual_pill_ = action_bar_->Emplace<ActionPill>("Manual", false, &color_);
            manual_pill_->id = "iface.action.manual";
            manual_pill_->on_activate = [this] { OpenSelectedManual(); };

            fav_pill_ = action_bar_->Emplace<ActionPill>("Fav", false, &color_);
            fav_pill_->id = "iface.action.fav";
            fav_pill_->on_activate = [this] { ToggleSelectedFavourite(); };
        }

        if (bottom_rail_) {
            AddBottomRailBar(*below_, "home", theme_, safe);
        } else {
            AddScreens(*below_);
        }

        // A session that just came in (or the game just left) is where the page opens.
        if (ContinueNews(cards_) && !tabs_.empty() && tabs_.front().key == "continue") {
            Remembered() = {"continue", tabs_.front().games.front().id};
        }
        std::size_t chosen = 0;
        for (std::size_t i = 0; i < tabs_.size(); ++i) {
            chosen = tabs_[i].key == Remembered().tab ? i : chosen;
        }
        ChooseTab(chosen, true);
        SetFocus(carousel_, false);
        color_ = tabs_[tab_].color;
    }

    void Update(ui::Context&) override {
        if (carousel_ && carousel_->Launching()) {
            return; // a rebuild now would drop the game the launch is about to start
        }
        const float pw = PageWidth();
        const float ph = PageHeight();
        const bool now_portrait = ph > pw * 1.02f;
        const bool now_bottom = BottomRail(pw, ph) || now_portrait;
        if (now_portrait != portrait_ || now_bottom != bottom_rail_) {
            Rebuild();
            return;
        }
        if (GamesRevision() != revision_) {
            Rebuild();
            return;
        }
        if (const double now = pal::NowSeconds(); now - polled_ >= CONTINUE_POLL) {
            polled_ = now;
            if (ContinueSignature(ContinueCards()) != signature_) {
                Rebuild();
                return;
            }
            if (const ContinueCard* card = SelectedCard()) {
                records_->text = ContinueLine(*card); // "5 min ago" moves on
                GiveNotes();
            }
        }
        if (clock_) {
            clock_->text = ClockText();
        }
    }

    void Draw(ui::Context& ctx, const gfx::Rect& area) override {
        ui::Context themed = ctx;
        themed.theme = &theme_;
        const TabData* tab = tab_ < tabs_.size() ? &tabs_[tab_] : nullptr;
        color_ = Mix(color_, tab ? tab->color : spec_->accent, std::min(1.0f, ctx.dt * 6));
        DrawBackdrop(themed, area, tab);
        // A launch into a console slides the title and buttons down out of sight, its stage
        // taking their room.
        const float away = carousel_ ? carousel_->LaunchStage() : 0;
        if (below_ != nullptr) {
            // Its room shrinks while what it holds moves down past the bottom.
            below_->height = away > 0 ? below_height_ * (1 - away) : ui::AUTO;
            below_->pad_top = below_height_ * away * 1.5f;
        }
        ui::Page::Draw(themed, area);
        if (below_ != nullptr && away <= 0) {
            below_height_ = below_->rect.h;
        }
        if (carousel_ && carousel_->LaunchCover() > 0) {
            ctx.canvas->FillRect(area, color_.WithAlpha(carousel_->LaunchCover() * 0.92f));
        }
    }

    void OnShow() override {
        if (GamesRevision() != revision_) {
            Rebuild();
            return;
        }
        RefreshContinue();
    }

    bool OnNav(input::Nav nav) override {
        ui::Stage& stage = *Svc().stage;
        const library::Entry* game = OnCarousel() ? carousel_->Selected() : nullptr;
        switch (nav) {
        case input::Nav::ShoulderL:
        case input::Nav::ShoulderR:
            if (!tabs_.empty()) {
                const std::size_t count = tabs_.size();
                ChooseTab((tab_ + (nav == input::Nav::ShoulderR ? 1 : count - 1)) % count, false);
                FocusCarousel();
            }
            return true;
        case input::Nav::Up:
            // Out of the games, up to the chosen console's tab (not the one nearest above).
            if (view_ != nullptr && OnCarousel() && tab_ < tab_nodes_.size()) {
                SetFocus(tab_nodes_[tab_], false);
                return true;
            }
            return false;
        case input::Nav::Option:
            if (tab_ < tabs_.size() && !tabs_[tab_].paired_host_id.empty()) {
                stage.Push("paired_pc", {{"host", tabs_[tab_].paired_host_id}});
                return true;
            }
            if (game && Svc().library->Find(game->id)) {
                stage.Push("details", {{"id", game->id}});
            }
            return true;
        case input::Nav::Extra:
            if (tab_ < tabs_.size() && !tabs_[tab_].paired_host_id.empty()) {
                return true;
            }
            if (game && Svc().library->Find(game->id)) {
                Svc().library->SetFavourite(game->id, !game->favourite);
                stage.Toast(TrF(game->favourite ? "home.unfavourited" : "home.favourited", game->name), 2.0f);
            }
            return true;
        case input::Nav::View:
            stage.Replace("search");
            return true;
        case input::Nav::Menu:
            stage.Replace("settings");
            return true;
        case input::Nav::Back:
            if (!OnCarousel() && carousel_) {
                FocusCarousel();
            }
            return true; // the first page: nowhere to go back to
        default:
            return false;
        }
    }

    std::vector<ui::Hint> Hints() const override {
        std::vector<ui::Hint> hints;
        if (carousel_ && carousel_->Launching()) {
            return hints; // the launch has the whole screen
        }
        const bool on_paired_pc = tab_ < tabs_.size() && !tabs_[tab_].paired_host_id.empty();
        if (OnCarousel() && carousel_->Selected()) {
            if (on_paired_pc) {
                hints = {{input::Nav::Confirm, "Stream"}, {input::Nav::Option, "PC Options"}};
            } else {
                hints = {{input::Nav::Confirm, Tr("hint.start")},
                         {input::Nav::Option, Tr("hint.details")},
                         {input::Nav::Extra, Tr("hint.favourite")}};
            }
        } else {
            hints = {{input::Nav::Confirm, Tr("hint.select")}};
            if (on_paired_pc) {
                hints.push_back({input::Nav::Option, "PC Options"});
            }
        }
        if (tabs_.size() > 1) {
            hints.push_back({input::Nav::ShoulderR, on_paired_pc ? std::string("Next tab") : Tr("hint.next_console")});
        }
        hints.push_back({input::Nav::Menu, Tr("rail.settings")});
        return hints;
    }

private:
    bool OnCarousel() const {
        return carousel_ != nullptr && Focus() == carousel_;
    }

    // The Continue card of the selected game, when the Continue tab is chosen.
    const ContinueCard* SelectedCard() const {
        if (carousel_ == nullptr || tab_ >= tabs_.size() || tabs_[tab_].cards.empty()) {
            return nullptr;
        }
        const std::vector<ContinueCard>& cards = tabs_[tab_].cards;
        return carousel_->Index() < cards.size() ? &cards[carousel_->Index()] : nullptr;
    }

    void FocusCarousel() {
        if (carousel_) {
            SetFocus(carousel_, false);
        }
    }

    void BuildTabs() {
        Services& svc = Svc();
        tabs_.clear();
        const std::vector<streaming::HostProfile> saved_hosts = artemis::LoadSavedHosts();
        const std::vector<streaming::PairedPcTab> paired_tabs = streaming::BuildPairedPcTabs(saved_hosts);
        std::vector<library::Entry> games = WithoutHidden(svc.library->Entries());
        if (games.empty() && paired_tabs.empty()) {
            return;
        }
        cards_ = ContinueCards();
        signature_ = ContinueSignature(cards_);
        polled_ = pal::NowSeconds();
        const auto add = [&](std::string key, std::string label, const ConsoleLook& look, float aspect,
                             std::vector<library::Entry> list) {
            if (!list.empty()) {
                tabs_.push_back({std::move(key), look.label.empty() ? std::move(label) : look.label, look.color,
                                 look.wallpaper.empty() ? spec_->wallpaper : look.wallpaper, aspect, std::move(list)});
            }
        };
        if (!games.empty()) {
            std::sort(games.begin(), games.end(), [](const library::Entry& a, const library::Entry& b) {
                return ToLower(a.name) < ToLower(b.name);
            });
            if (spec_->tab_continue && !cards_.empty()) {
                std::vector<library::Entry> list;
                for (const ContinueCard& card : cards_) {
                    library::Entry entry = card.game;
                    entry.id = ContinueId(card);
                    list.push_back(std::move(entry));
                }
                // A plugin without a "continue" look gives it its Recent tab's.
                const ConsoleLook look = spec_->consoles.contains("continue") ? spec_->LookFor("continue", "")
                                                                              : spec_->LookFor("recent", "recent");
                add("continue", Tr("home.tab_continue"), look, 0.75f, std::move(list));
                tabs_.back().cards = cards_;
            }
            if (spec_->tab_recent) {
                add("recent", Tr("home.tab_recent"), spec_->LookFor("recent", "recent"), 0.75f,
                    WithoutHidden(svc.library->RecentlyPlayed(RECENT_LIMIT)));
            }
            if (spec_->tab_all) {
                add("all", Tr("home.tab_all"), spec_->LookFor("all", "all"), 0.75f, games);
            }
            std::map<std::string, std::vector<library::Entry>> by_system;
            for (const library::Entry& game : games) {
                by_system[game.system].push_back(game);
            }
            for (const plugins::Console& console : svc.plugins->Consoles()) {
                if (const auto it = by_system.find(console.id); it != by_system.end()) {
                    const std::string label = console.short_name.empty() ? console.name : console.short_name;
                    add(console.id, label, spec_->LookFor(console.id, console.group), console.cover_aspect,
                        std::move(it->second));
                    by_system.erase(it);
                }
            }
            for (auto& [system, list] : by_system) {
                add(system, SystemShortName(system), spec_->LookFor(system, ""), 0.75f, std::move(list));
            }
        }

        const bool has_pc_theme = spec_->consoles.contains("pcstream") || spec_->consoles.contains("group:pc");
        const ConsoleLook pc_look = spec_->LookFor("pcstream", "pc");
        const bool pc_color_visible = pc_look.color.a >= 180 &&
                                      (static_cast<int>(pc_look.color.r) + pc_look.color.g + pc_look.color.b) >= 60;
        const gfx::Color pc_color =
            (has_pc_theme && pc_color_visible) ? pc_look.color : gfx::Color{38, 174, 214, 255};
        const std::string pc_wallpaper = pc_look.wallpaper.empty() ? spec_->wallpaper : pc_look.wallpaper;

        for (const streaming::PairedPcTab& pc : paired_tabs) {
            const streaming::HostProfile* matched_host = nullptr;
            for (const streaming::HostProfile& h : saved_hosts) {
                if (h.paired && h.id == pc.host_id) {
                    matched_host = &h;
                    break;
                }
            }
            std::vector<streaming::RemoteApp> apps = pc.apps;
            if (apps.empty()) {
                streaming::RemoteApp desktop;
                desktop.id = matched_host ? matched_host->default_app_id : 0;
                desktop.title = (matched_host && !matched_host->default_app_name.empty())
                                    ? matched_host->default_app_name
                                    : "Desktop";
                apps.push_back(std::move(desktop));
            }
            std::vector<library::Entry> pc_entries;
            pc_entries.reserve(apps.size());
            std::vector<streaming::RemoteApp> missing_covers;
            for (const streaming::RemoteApp& app : apps) {
                library::Entry entry;
                entry.id = "pcstream:" + pc.host_id + ":" + std::to_string(app.id);
                entry.name = app.title;
                entry.system = "pcstream";
                if (matched_host != nullptr) {
                    const std::filesystem::path cf = artemis::HostCoverFile(*matched_host, app.id);
                    if (artemis::HasValidImageMagicFile(cf)) {
                        entry.cover = PathToUtf8(cf);
                    } else if (app.has_cover || (app.is_steam && !app.steam_appid.empty())) {
                        missing_covers.push_back(app);
                    }
                }
                if (entry.cover.empty() && svc.canvas) {
                    entry.cover = EnsurePcStreamCover(pc.label, app.title, app.hdr_supported,
                                                      pc.supports_apollo_virtual_display, svc.canvas->GetText(),
                                                      svc.data_dir);
                }
                pc_entries.push_back(std::move(entry));
            }
            if (matched_host != nullptr && !missing_covers.empty()) {
                artemis::StartCoverFetchJob(*matched_host, std::move(missing_covers));
            }
            TabData pc_tab;
            pc_tab.key = "pc:" + pc.host_id;
            pc_tab.label = pc.label;
            pc_tab.color = pc_color;
            pc_tab.wallpaper = pc_wallpaper;
            pc_tab.aspect = 0.75f;
            pc_tab.games = std::move(pc_entries);
            pc_tab.paired_host_id = pc.host_id;
            pc_tab.paired_host_name = pc.label;
            pc_tab.paired_address = pc.address;
            pc_tab.paired_apollo_vd = pc.supports_apollo_virtual_display;
            pc_tab.remote_apps = std::move(apps);
            tabs_.push_back(std::move(pc_tab));
        }
    }

    void ChooseTab(std::size_t index, bool first) {
        if (index >= tabs_.size() || !carousel_ || (index == tab_ && !first)) {
            return;
        }
        tab_ = index;
        const TabData& tab = tabs_[index];
        std::size_t at = 0;
        for (std::size_t i = 0; i < tab.games.size(); ++i) {
            at = tab.games[i].id == Remembered().game ? i : at;
        }
        carousel_->SetGames(tab.games, at, tab.aspect, tab.color);
        GiveNotes();
        for (std::size_t i = 0; i < tab_nodes_.size(); ++i) {
            tab_nodes_[i]->chosen = i == index;
        }
        // L1/R1 choose a tab without focusing it: its strip still scrolls to show it.
        if (!first && index < tab_nodes_.size()) {
            ScrollIntoView(tab_nodes_[index]);
        }
        Remembered().tab = tab.key;
        if (const library::Entry* game = carousel_->Selected()) {
            ShowGame(*game);
        }
    }

    // The Continue cards' lines and pictures, or paired PC metadata, for the layouts that show them in place.
    void GiveNotes() {
        if (view_ == nullptr || tab_ >= tabs_.size()) {
            return;
        }
        const TabData& tab = tabs_[tab_];
        if (!tab.cards.empty()) {
            std::vector<std::string> lines, moments;
            for (const ContinueCard& card : tab.cards) {
                lines.push_back(ContinueLine(card));
                moments.push_back(PathToUtf8(card.item.screenshot));
            }
            view_->SetNotes(std::move(lines), std::move(moments));
            return;
        }
        if (!tab.paired_host_id.empty()) {
            std::vector<std::string> lines;
            lines.reserve(tab.games.size());
            for (std::size_t i = 0; i < tab.games.size(); ++i) {
                lines.push_back(PairedAppLine(tab, i));
            }
            view_->SetNotes(std::move(lines), {});
        }
    }

    void ActivateSelected() {
        const library::Entry* game = carousel_ ? carousel_->Selected() : nullptr;
        if (game == nullptr || carousel_->Launching()) {
            return;
        }
        if (const ContinueCard* card = SelectedCard()) {
            if (card->item.game_id.empty()) {
                ChooseContinue(*card); // only another device has it: its download
            } else {
                carousel_->Launch([card = *card] { ChooseContinue(card); });
            }
            return;
        }
        if (tab_ < tabs_.size() && !tabs_[tab_].paired_host_id.empty()) {
            const TabData& active_tab = tabs_[tab_];
            const std::size_t idx = carousel_->Index();
            if (idx < active_tab.remote_apps.size()) {
                const streaming::RemoteApp app = active_tab.remote_apps[idx];
                if (const auto host = artemis::FindPairedHost(active_tab.paired_host_id)) {
                    carousel_->Launch([host = *host, app] {
                        artemis::LaunchPairedHostApp(host, app.id, app.title);
                    });
                    return;
                }
            }
            Svc().stage->Toast("This PC is no longer paired.", 2.5f);
            return;
        }
        carousel_->Launch([id = game->id] { StartGame(id); });
    }

    std::string SelectedLibraryId() const {
        if (const ContinueCard* card = SelectedCard()) {
            return card->item.game_id;
        }
        const library::Entry* game = carousel_ ? carousel_->Selected() : nullptr;
        if (game && Svc().library->Find(game->id)) {
            return game->id;
        }
        return {};
    }

    void OpenSelectedDetails() {
        if (tab_ < tabs_.size() && !tabs_[tab_].paired_host_id.empty()) {
            Svc().stage->Push("paired_pc", {{"host", tabs_[tab_].paired_host_id}});
            return;
        }
        if (const std::string id = SelectedLibraryId(); !id.empty()) {
            Svc().stage->Push("details", {{"id", id}});
        }
    }

    void OpenSelectedManual() {
        if (const std::string id = SelectedLibraryId(); !id.empty() && Svc().stage->HasRoute("manual")) {
            Svc().stage->Push("manual", {{"id", id}});
        }
    }

    void ToggleSelectedFavourite() {
        if (const std::string id = SelectedLibraryId(); !id.empty()) {
            if (const auto found = Svc().library->Find(id)) {
                const bool next = !found->favourite;
                Svc().library->SetFavourite(id, next);
                Svc().stage->Toast(TrF(next ? "home.favourited" : "home.unfavourited", found->name), 2.0f);
                if (fav_pill_) {
                    fav_pill_->SetText(next ? "Unfav" : "Fav");
                }
            }
        }
    }

    void ShowGame(const library::Entry& game) {
        Remembered().game = game.id;
        name_->text = game.name;
        position_->text = TrF("home.position", carousel_->Index() + 1, tabs_[tab_].games.size());
        const ContinueCard* card = SelectedCard();
        const std::string moment = card != nullptr ? PathToUtf8(card->item.screenshot) : std::string();
        const bool paired_pc = tab_ < tabs_.size() && !tabs_[tab_].paired_host_id.empty();
        if (card != nullptr) {
            records_->text = ContinueLine(*card);
        } else if (paired_pc) {
            records_->text = PairedAppLine(tabs_[tab_], carousel_->Index());
        } else {
            records_->text = RecordsLine(game);
        }
        moment_->path = moment;
        moment_->visible = !portrait_ && view_ == nullptr && !moment.empty(); // portrait uses full-bleed backdrop
        backdrop_.Set(moment.empty() ? game.cover : moment);

        if (action_bar_) {
            const std::string lib_id = SelectedLibraryId();
            const bool is_lib = !paired_pc && !lib_id.empty();
            if (play_pill_) {
                play_pill_->SetText(paired_pc ? "Stream" : (card != nullptr ? "Resume" : "Play"));
            }
            if (details_pill_) {
                details_pill_->SetText(paired_pc ? "PC Options" : "Details");
                details_pill_->visible = paired_pc || is_lib;
            }
            if (manual_pill_) {
                manual_pill_->visible = is_lib;
            }
            if (fav_pill_) {
                fav_pill_->visible = is_lib;
                if (is_lib) {
                    const auto found = Svc().library->Find(lib_id);
                    fav_pill_->SetText(found && found->favourite ? "Unfav" : "Fav");
                }
            }
        }
    }

    void DrawBackdrop(ui::Context& ctx, const gfx::Rect& area, const TabData* tab) {
        gfx::Canvas& canvas = *ctx.canvas;
        canvas.FillRect(area, spec_->background);
        if (spec_->backdrop == "cover") {
            backdrop_.Draw(ctx, area);
        } else if (spec_->backdrop == "console" && tab != nullptr && !tab->wallpaper.empty()) {
            if (const gfx::Texture wall = ctx.textures->Get(tab->wallpaper, 1920)) {
                canvas.DrawImage(area, wall, gfx::Color{255, 255, 255, 255}, 0,
                                 gfx::CoverUv(wall.width, wall.height, area));
            }
        }
        canvas.FillRect(area, color_.WithAlpha(spec_->tint));
        // Darker towards the bottom, where the name is: layers that each reach the bottom.
        const float band = area.h * 0.5f / GRADIENT_BANDS;
        for (int i = 0; i < GRADIENT_BANDS; ++i) {
            const float top = area.y + area.h * 0.5f + band * i;
            canvas.FillRect(gfx::Rect{area.x, top, area.w, area.Bottom() - top}, spec_->background.WithAlpha(0.045f));
        }
    }

    // The app's other screens (the rail's entries), in a row under the game: Down reaches it.
    static void AddScreens(ui::Node& root) {
        ui::Node* row = root.Add(ui::MakeBox(ui::Axis::Row, 10));
        row->justify = ui::Align::Center;
        row->chrome = true;
        for (const RailEntry& entry : Registry::Get().Rail()) {
            if (entry.route == "home") {
                continue;
            }
            auto* button = row->Emplace<ui::Button>(entry.label, [route = entry.route] {
                Svc().stage->PopToRoot();
                Svc().stage->Replace(route);
            });
            button->id = "iface.go." + entry.route;
            button->height = 40;
        }
    }

    void BuildEmpty(ui::Node& root) {
        ui::Node* box = root.Add(ui::MakeBox(ui::Axis::Column, 12));
        box->grow = 1;
        box->justify = ui::Align::Center;
        box->align = ui::Align::Center;
        box->Emplace<ui::Label>(Tr("home.empty_title"), theme_.text_title, gfx::FONT_BOLD);
        box->Emplace<ui::Label>(Tr("home.empty_message"))->tone = ui::Tone::Dim;
        if (Svc().stage->HasRoute("folders")) {
            auto* button = box->Emplace<ui::Button>(Tr("home.add_folders"), [] { Svc().stage->Push("folders"); });
            button->id = "home.add_folders";
            button->width = 260;
        }
    }

    std::shared_ptr<const InterfaceSpec> spec_;
    ui::Theme theme_;
    std::vector<TabData> tabs_;
    std::vector<Tab*> tab_nodes_;
    std::size_t tab_ = 0;
    CoverCarousel* carousel_ = nullptr;
    GameView* view_ = nullptr; // carousel_ when the layout is one of game_views.h
    ui::Node* below_ = nullptr; // the game's name and the buttons under the carousel
    ui::Node* action_bar_ = nullptr;
    ActionPill* play_pill_ = nullptr;
    ActionPill* details_pill_ = nullptr;
    ActionPill* manual_pill_ = nullptr;
    ActionPill* fav_pill_ = nullptr;
    float below_height_ = 0;
    bool portrait_ = false;
    bool bottom_rail_ = false;
    ui::Label* name_ = nullptr;
    ui::Label* records_ = nullptr;
    ui::Label* position_ = nullptr;
    ui::Label* clock_ = nullptr;
    MomentPicture* moment_ = nullptr;
    Backdrop backdrop_;
    std::vector<ContinueCard> cards_;
    std::string signature_;
    double polled_ = 0;
    gfx::Color color_;
    std::uint64_t revision_ = 0;
};

} // namespace

std::unique_ptr<ui::Page> MakeCarouselHome(std::shared_ptr<const InterfaceSpec> spec) {
    return std::make_unique<CarouselHome>(std::move(spec));
}

} // namespace den::app
