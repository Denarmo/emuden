// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// The frame of the top-level screens: the rail at the left and a titled content column. A
// narrow page gets a slim rail of icons with short captions, so the content keeps the width.
// A page's second level gives the rail up, so no more than two levels show at once.

#include <algorithm>
#include <cmath>
#include <numbers>

#include "den/app/app.h"
#include "den/app/downloads.h"
#include "den/app/frame.h"
#include "den/app/registry.h"
#include "den/base/files.h"
#include "den/platform/pal.h"
#include "den/ui/translate.h"
#include "den/ui/glyphs.h"
#include "den/ui/widgets.h"
#include "engine_loading.h"
#include "page_widths.h"

namespace den::app {

namespace {

// EmuDEN's mark ("D.", assets/branding), drawn in the theme's ink so it follows the theme.
class BrandMark final : public ui::Node {
public:
    explicit BrandMark(float side) {
        width = height = side;
    }

protected:
    void DrawContent(ui::Context& ctx) override {
        static const std::string path = PathToUtf8(pal::AssetsDir() / "branding" / "mark-white.png");
        if (const gfx::Texture texture = ctx.textures ? ctx.textures->Get(path, 128) : gfx::Texture{}) {
            ctx.canvas->DrawImage(rect, texture, ctx.theme->fg);
        }
    }
};

// The picture of a rail entry, drawn in a 24-unit square with its top left at x, y; false for
// an entry without one.
bool DrawRailIcon(gfx::Canvas& canvas, const std::string& route, float x, float y, gfx::Color ink) {
    const float c = x + 12; // the centre line
    constexpr float LINE = 2.5f;
    if (route == "home") {
        ui::DrawLine(canvas, x + 1, y + 11, c, y + 2, LINE, ink);
        ui::DrawLine(canvas, c, y + 2, x + 23, y + 11, LINE, ink);
        canvas.StrokeRect(gfx::Rect{x + 5, y + 9, 14, 13}, ink, LINE, 2);
        canvas.FillRect(gfx::Rect{c - 2.5f, y + 15, 5, 7}, ink, 1);
    } else if (route == "library") {
        canvas.FillRect(gfx::Rect{x + 2, y + 3, 5, 19}, ink, 1.5f);
        canvas.FillRect(gfx::Rect{x + 9, y + 3, 5, 19}, ink, 1.5f);
        ui::DrawLine(canvas, x + 17, y + 21, x + 21, y + 4, 4.5f, ink);
    } else if (route == "search") {
        canvas.StrokeRect(gfx::Rect{x + 2, y + 2, 15, 15}, ink, LINE, 7.5f);
        ui::DrawLine(canvas, x + 14.5f, y + 14.5f, x + 21.5f, y + 21.5f, 3.2f, ink);
    } else if (route == "consoles") {
        canvas.StrokeRect(gfx::Rect{x, y + 5, 24, 15}, ink, LINE, 7);
        canvas.FillRect(gfx::Rect{x + 4.5f, y + 11.25f, 7, 2.5f}, ink, 1);
        canvas.FillRect(gfx::Rect{x + 6.75f, y + 9, 2.5f, 7}, ink, 1);
        canvas.FillRect(gfx::Rect{x + 15, y + 9, 3.2f, 3.2f}, ink, 1.6f);
        canvas.FillRect(gfx::Rect{x + 18, y + 12.5f, 3.2f, 3.2f}, ink, 1.6f);
    } else if (route == "plugins") {
        canvas.FillRect(gfx::Rect{x + 2, y + 2, 9, 9}, ink, 2);
        canvas.FillRect(gfx::Rect{x + 2, y + 13, 9, 9}, ink, 2);
        canvas.FillRect(gfx::Rect{x + 13, y + 13, 9, 9}, ink, 2);
        canvas.StrokeRect(gfx::Rect{x + 13, y + 2, 9, 9}, ink, 2, 2);
    } else if (route == "downloads") {
        ui::DrawLine(canvas, c, y + 3, c, y + 14.5f, LINE, ink);
        ui::DrawLine(canvas, c - 5.5f, y + 10, c, y + 15.5f, LINE, ink);
        ui::DrawLine(canvas, c + 5.5f, y + 10, c, y + 15.5f, LINE, ink);
        ui::DrawLine(canvas, x + 3, y + 16, x + 3, y + 20.5f, LINE, ink);
        ui::DrawLine(canvas, x + 21, y + 16, x + 21, y + 20.5f, LINE, ink);
        ui::DrawLine(canvas, x + 3, y + 20.5f, x + 21, y + 20.5f, LINE, ink);
    } else if (route == "settings") {
        for (int k = 0; k < 8; ++k) {
            const float a = static_cast<float>(k) * std::numbers::pi_v<float> / 4;
            ui::DrawLine(canvas, c + std::cos(a) * 7, y + 12 + std::sin(a) * 7, c + std::cos(a) * 10.5f,
                         y + 12 + std::sin(a) * 10.5f, 3.5f, ink);
        }
        canvas.StrokeRect(gfx::Rect{c - 8, y + 4, 16, 16}, ink, 3, 8);
    } else {
        return false;
    }
    return true;
}

// A rail entry of the slim or bottom rail: the picture over a short caption.
class RailIcon final : public ui::Node {
public:
    RailIcon(std::string route, std::string text, bool bottom = false)
        : route_(std::move(route)), text_(std::move(text)), bottom_(bottom) {
        focusable = true;
        label = text_;
        height = bottom_ ? 42.0f : 56.0f;
        if (bottom_) {
            grow = 1.0f;
        }
    }
    bool selected = false;

protected:
    void DrawContent(ui::Context& ctx) override {
        const ui::Theme& theme = *ctx.theme;
        const bool lit = selected || focused;
        if (lit || !bottom_) {
            ctx.canvas->FillRect(rect, lit ? theme.panel_strong : theme.panel, theme.radius);
        }
        const gfx::Rect box{rect.CenterX() - 10, rect.y + (bottom_ ? 4.0f : 8.0f), bottom_ ? 20.0f : 24.0f,
                            bottom_ ? 20.0f : 24.0f};
        if (!DrawRailIcon(*ctx.canvas, route_, box.x, box.y, theme.fg) && !text_.empty()) {
            // An entry a feature added without a picture: its initial in a ring.
            ctx.canvas->StrokeRect(box.Inset(1), theme.fg, 2, 11);
            ui::DrawTextIn(ctx, box, text_.substr(0, 1), theme.text_small, gfx::FONT_BOLD, theme.fg, ui::Align::Center);
        }
        ui::DrawTextIn(ctx, gfx::Rect{rect.x + 2, rect.y + (bottom_ ? 25.0f : 35.0f), rect.w - 4, 15},
                       ui::Translate(text_), bottom_ ? 10 : 12, lit ? gfx::FONT_BOLD : gfx::FONT_REGULAR,
                       theme.fg, ui::Align::Center);
        if (route_ == "downloads") {
            const DownloadsOverview info = GetDownloadsOverview();
            const std::size_t pending_total = info.active_count + info.queued_count + info.paused_count;
            const std::size_t badge_count = pending_total > 0 ? pending_total : info.updates_available;
            const LoadingPalette palette = ComputeLoadingPalette(theme);
            if (info.has_active && info.active_progress >= 0.0f) {
                const float frac = std::clamp(info.active_progress, 0.0f, 1.0f);
                const gfx::Rect strip{rect.x + 4, rect.Bottom() - 4, rect.w - 8, 3};
                ctx.canvas->FillRect(strip, palette.bar_track, 1.5f);
                ctx.canvas->FillRect(gfx::Rect{strip.x, strip.y, strip.w * frac, strip.h}, palette.bar_fill, 1.5f);
            }
            if (badge_count > 0) {
                const std::string text = badge_count > 99 ? std::string("99+") : std::to_string(badge_count);
                const float bw = std::max(16.0f, ctx.Text().Measure(text, 10.0f, gfx::FONT_BOLD) + 8.0f);
                const gfx::Rect pill{rect.Right() - bw - 3.0f, rect.y + 3.0f, bw, 15.0f};
                ctx.canvas->FillRect(pill, palette.bar_fill, 7.5f);
                ui::DrawTextIn(ctx, pill, text, 10.0f, gfx::FONT_BOLD, palette.page, ui::Align::Center);
            }
        }
    }

private:
    std::string route_, text_;
    bool bottom_ = false;
};

class DownloadsRailButton final : public ui::Button {
public:
    using ui::Button::Button;

protected:
    void DrawContent(ui::Context& ctx) override {
        ui::Button::DrawContent(ctx);
        const DownloadsOverview info = GetDownloadsOverview();
        const LoadingPalette palette = ComputeLoadingPalette(*ctx.theme);
        if (info.has_active && info.active_progress >= 0.0f) {
            const float frac = std::clamp(info.active_progress, 0.0f, 1.0f);
            const gfx::Rect strip{rect.x + 6, rect.Bottom() - 4, rect.w - 12, 3};
            ctx.canvas->FillRect(strip, palette.bar_track, 1.5f);
            ctx.canvas->FillRect(gfx::Rect{strip.x, strip.y, strip.w * frac, strip.h}, palette.bar_fill, 1.5f);
        }
        std::string pill_text;
        const std::size_t queue_total = info.active_count + info.queued_count + info.paused_count;
        if (info.has_active && info.active_progress >= 0.0f) {
            pill_text = std::to_string(std::clamp(static_cast<int>(std::lround(info.active_progress * 100.0f)), 0, 100)) + "%";
        } else if (queue_total > 0) {
            pill_text = std::to_string(queue_total);
        } else if (info.updates_available > 0) {
            pill_text = std::to_string(info.updates_available);
        }
        if (!pill_text.empty()) {
            const float tw = ctx.Text().Measure(pill_text, 11.0f, gfx::FONT_BOLD);
            const float pw = std::max(22.0f, tw + 12.0f);
            const gfx::Rect pill{rect.Right() - pw - 10.0f, rect.CenterY() - 9.0f, pw, 18.0f};
            ctx.canvas->FillRect(pill, palette.bar_fill, 9.0f);
            ui::DrawTextIn(ctx, pill, pill_text, 11.0f, gfx::FONT_BOLD, palette.page, ui::Align::Center);
        }
    }
};

// A square with a chevron pointing back, for a finger.
class BackButton final : public ui::Node {
public:
    BackButton() {
        id = "page.back";
        label = "Back";
        focusable = true;
        chrome = true; // the content gets the first focus
        width = height = 34;
    }

protected:
    void DrawContent(ui::Context& ctx) override {
        const ui::Theme& theme = *ctx.theme;
        ctx.canvas->FillRect(rect, focused ? theme.panel_strong : theme.panel, theme.radius);
        const float cx = rect.CenterX() - 1, cy = rect.CenterY();
        ui::DrawLine(*ctx.canvas, cx + 4, cy - 7, cx - 3, cy, 2.5f, theme.fg);
        ui::DrawLine(*ctx.canvas, cx - 3, cy, cx + 4, cy + 7, 2.5f, theme.fg);
    }
};

std::function<void()> GoTo(const std::string& route, const std::string& current) {
    return [route, current] {
        if (route != current) {
            Svc().stage->PopToRoot();
            Svc().stage->Replace(route);
        }
    };
}

// A page built with the other rail (full, slim or bottom) than its size asks for is built again.
void FollowWidth() {
    ui::Page* page = Svc().stage ? Svc().stage->Top() : nullptr;
    ui::Node* rail = page ? page->Root().FindById("rail") : nullptr;
    if (!rail || rail->Parent() != &page->Root()) {
        return;
    }
    const float w = PageWidth();
    const float h = PageHeight();
    const bool bottom = BottomRail(w, h);
    const bool was_bottom = rail->axis == ui::Axis::Row;
    if (bottom != was_bottom || (!bottom && rail->width != RailWidth(w, h)) ||
        (bottom && rail->height != BOTTOM_RAIL_HEIGHT + SafeMargins().bottom)) {
        page->Rebuild();
    }
}

} // namespace

float PageWidth() {
    const Services& svc = Svc();
    return svc.canvas && svc.canvas->Width() > 0 ? svc.canvas->Width() : 1280.0f;
}

float PageHeight() {
    const Services& svc = Svc();
    return svc.canvas && svc.canvas->Height() > 0 ? svc.canvas->Height() : 720.0f;
}

Services::SafePadding SafeMargins() {
    return Svc().safe;
}

ui::Node* AddBottomRailBar(ui::Node& parent, const std::string& current_route,
                           const ui::Theme& theme, const Services::SafePadding& safe) {
    const auto& entries = Registry::Get().Rail();
    ui::Node* rail = parent.Add(ui::MakeBox(ui::Axis::Row, 4));
    rail->id = "rail";
    rail->chrome = true;
    rail->height = BOTTOM_RAIL_HEIGHT + safe.bottom;
    rail->background = theme.panel;
    rail->align = ui::Align::Center;
    rail->pad_left = 8.0f + safe.left;
    rail->pad_right = 8.0f + safe.right;
    rail->pad_top = 4.0f;
    rail->pad_bottom = 4.0f + safe.bottom;
    if (entries.size() > 6) {
        rail->scrollable = true;
    }
    for (const RailEntry& entry : entries) {
        auto* icon = rail->Emplace<RailIcon>(entry.route, entry.label, true);
        icon->selected = entry.route == current_route;
        if (entries.size() > 6) {
            icon->grow = 0;
            icon->width = 66;
        }
        icon->id = "rail." + entry.route;
        icon->on_activate = GoTo(entry.route, current_route);
    }
    return rail;
}

ui::Node* BuildRailFrame(ui::Page& page, const std::string& title) {
    const ui::Theme& theme = *Svc().theme;
    const float width = PageWidth();
    const float height = PageHeight();
    const Services::SafePadding safe = SafeMargins();
    const bool bottom = BottomRail(width, height);
    const bool slim = !bottom && SlimRail(width);

    ui::Node& root = page.Root();
    root.axis = bottom ? ui::Axis::Column : ui::Axis::Row;

    ui::Node* content = nullptr;
    auto add_content = [&] {
        content = root.Add(ui::MakeBox(ui::Axis::Column, 10));
        content->id = "content";
        content->grow = 1;
        content->pad_left = theme.margin + (bottom ? safe.left : 0.0f);
        content->pad_right = bottom ? (theme.margin + safe.right) : 0.0f;
        content->pad_top = std::max(10.0f, safe.top + 4.0f);
        if (!title.empty()) {
            content->Emplace<ui::Label>(title, theme.text_heading, gfx::FONT_BOLD);
        }
    };

    auto add_rail_entries = [&](ui::Node* rail) {
        const auto& entries = Registry::Get().Rail();
        for (const RailEntry& entry : entries) {
            ui::Node* item = nullptr;
            if (slim) {
                auto* icon = rail->Emplace<RailIcon>(entry.route, entry.label, false);
                icon->selected = entry.route == page.Route();
                item = icon;
            } else if (entry.route == "downloads") {
                auto* button = rail->Emplace<DownloadsRailButton>(entry.label);
                button->centered = false;
                button->selected = entry.route == page.Route();
                item = button;
            } else {
                auto* button = rail->Emplace<ui::Button>(entry.label);
                button->centered = false;
                button->selected = entry.route == page.Route();
                item = button;
            }
            item->id = "rail." + entry.route;
            item->on_activate = GoTo(entry.route, page.Route());
        }
    };

    if (bottom) {
        add_content();
        AddBottomRailBar(root, page.Route(), theme, safe);
        return content;
    }

    ui::Node* rail = root.Add(ui::MakeBox(ui::Axis::Column, slim ? 6 : 8));
    rail->id = "rail";
    rail->chrome = true;
    rail->width = slim ? SLIM_RAIL_WIDTH : FULL_RAIL_WIDTH;
    rail->background = theme.panel;
    if (slim) {
        // No room for the brand; the entries scroll when the page is short.
        rail->SetPadding(8 + safe.left * 0.4f, 14 + safe.top * 0.5f);
        rail->pad_bottom = 14 + safe.bottom;
        rail->scrollable = true;
        rail->scroll_margin = 14;
    } else {
        rail->pad_left = 16 + safe.left;
        rail->pad_right = 16;
        rail->pad_top = std::max(24.0f, safe.top + 8.0f);
        rail->pad_bottom = std::max(24.0f, safe.bottom + 8.0f);
        ui::Node* brand = rail->Add(ui::MakeBox(ui::Axis::Row, 8));
        brand->align = ui::Align::Center;
        brand->pad_left = 6;
        brand->pad_bottom = 18;
        brand->Emplace<BrandMark>(40.0f);
        ui::Node* word = brand->Add(ui::MakeBox(ui::Axis::Row, 0));
        word->Emplace<ui::Label>("Emu", 26.0f, gfx::FONT_REGULAR);
        word->Emplace<ui::Label>("DEN", 26.0f, gfx::FONT_BOLD);
    }
    add_rail_entries(rail);
    add_content();
    return content;
}

ui::Node* BuildPlainFrame(ui::Page& page, const std::string& title) {
    const ui::Theme& theme = *Svc().theme;
    const Services::SafePadding safe = SafeMargins();
    ui::Node& root = page.Root();
    root.axis = ui::Axis::Column;
    root.gap = 10;
    root.pad_left = theme.margin + safe.left;
    root.pad_right = theme.margin + safe.right;
    root.pad_top = std::max(10.0f, safe.top + 4.0f);
    root.pad_bottom = std::max(8.0f, safe.bottom + 2.0f);
    if (!title.empty()) {
        root.Emplace<ui::Label>(title, theme.text_heading, gfx::FONT_BOLD);
    }
    return &root;
}

ui::Node* BuildLevelFrame(ui::Page& page, const std::string& title) {
    const ui::Theme& theme = *Svc().theme;
    const Services::SafePadding safe = SafeMargins();
    ui::Node& root = page.Root();
    root.axis = ui::Axis::Column;
    root.gap = 8;
    root.pad_left = theme.margin + safe.left;
    root.pad_right = theme.margin + safe.right;
    root.pad_top = std::max(10.0f, safe.top + 4.0f);
    root.pad_bottom = std::max(8.0f, safe.bottom + 2.0f);
    ui::Node* header = root.Add(ui::MakeBox(ui::Axis::Row, 10));
    header->align = ui::Align::Center;
    auto* back = header->Emplace<BackButton>();
    back->on_activate = [&page] {
        if (!page.OnNav(input::Nav::Back)) {
            page.GetStage().Pop();
        }
    };
    header->Emplace<ui::Label>(title, theme.text_heading, gfx::FONT_BOLD);
    return &root;
}

DEN_REGISTER_FRAME(FollowWidth);

} // namespace den::app
