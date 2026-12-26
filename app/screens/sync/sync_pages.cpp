// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// The pages under Settings, Sync: the conflicts kept (route "sync.conflicts") and the games
// the provider has, per console, to download (route "sync.games").

#include <algorithm>
#include <cmath>
#include <format>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "den/app/app.h"
#include "den/app/downloads.h"
#include "den/app/frame.h"
#include "den/app/game_widgets.h"
#include "den/app/games.h"
#include "den/app/pages.h"
#include "den/app/registry.h"
#include "den/app/strings.h"
#include "den/app/sync_glue.h"
#include "den/base/files.h"
#include "den/library/artwork.h"
#include "den/library/names.h"
#include "den/platform/pal.h"
#include "den/sync/names.h"
#include "engine_loading.h"

namespace den::app {

namespace {

constexpr float PI = 3.14159265f;

ui::Node* AddList(ui::Page& page, const std::string& title, const std::string& id) {
    ui::Node* content = BuildPlainFrame(page, title);
    ui::Node* list = content->Add(ui::MakeList(8));
    list->id = id;
    list->pad_bottom = 24;
    return list;
}

class ConflictsScreen final : public ui::Page {
public:
    void Build() override {
        ui::Node* list = AddList(*this, "Conflicts", "sync.conflicts.list");
        revision_ = SyncSvc() ? SyncSvc()->Revision() : 0;
        const std::vector<sync::Conflict> conflicts = SyncSvc() ? SyncSvc()->Conflicts() : std::vector<sync::Conflict>();
        if (conflicts.empty()) {
            list->Emplace<ui::Label>("No conflicts. When a file changed on two devices, the newer one is kept "
                                     "and the other one is listed here.")
                ->tone = ui::Tone::Dim;
            return;
        }
        std::vector<ui::RowSpec> rows;
        conflict_files_.clear();
        for (std::size_t i = 0; i < conflicts.size(); ++i) {
            const sync::Conflict& conflict = conflicts[i];
            conflict_files_.push_back(conflict.file);
            std::string name = conflict.path;
            if (const auto game = conflict.game_id.empty() ? std::nullopt : Svc().library->Find(conflict.game_id)) {
                name = game->name + ": " + conflict.path.substr(conflict.path.rfind('/') + 1);
            }
            const std::filesystem::path file = conflict.file;
            ui::RowSpec row = ActionRow(std::format("sync.conflict.{}", i), name, [file, name] {
                Svc().stage->Confirm("Use this one instead?",
                                     TrF("The kept copy of {} replaces the current one, which is kept here in its place.", name),
                                     "Use this one", [file] {
                                         // It waits for a sync in progress, so not on the main thread.
                                         if (SyncSvc()->State().running) {
                                             Svc().stage->Toast("It is swapped once the sync in progress ends.",
                                                                4.0f);
                                         }
                                         Svc().jobs->Run(
                                             "Use the kept copy",
                                             [file](Job&) { return SyncSvc()->UseConflictFile(file); },
                                             [](Job& job) {
                                                 const bool ok = job.State() == JobState::Done;
                                                 Svc().stage->Toast(ok ? "Done. It syncs next." : job.Error(), 4.0f);
                                                 if (ok) {
                                                     SyncSvc()->SyncNow();
                                                 }
                                                 RebuildTop();
                                             });
                                     });
            });
            row.description = TrF("From {}, {}. Use this one instead", conflict.from,
                                          SyncTimeText(conflict.time));
            rows.push_back(std::move(row));
        }
        AddRows(list, std::move(rows));
    }

    void Update(ui::Context&) override {
        if (SyncSvc() && SyncSvc()->Revision() != revision_ && !SyncSvc()->State().running) {
            Rebuild();
        }
    }

    bool OnNav(input::Nav nav) override {
        // Option drops the kept copy of the focused conflict.
        if (nav != input::Nav::Option || Focus() == nullptr || !Focus()->id.starts_with("sync.conflict.")) {
            return false;
        }
        const std::size_t index = std::stoul(Focus()->id.substr(14));
        if (index >= conflict_files_.size()) {
            return false;
        }
        const std::filesystem::path file = conflict_files_[index];
        Svc().stage->Confirm("Delete the kept copy?", "The current file stays as it is.", "Delete",
                             [file] {
                                 SyncSvc()->DismissConflictFile(file);
                                 RebuildTop();
                             });
        return true;
    }

    std::vector<ui::Hint> Hints() const override {
        return {{input::Nav::Confirm, "Use this one"}, {input::Nav::Option, "Delete copy"},
                {input::Nav::Back, Tr("common.back")}};
    }

private:
    std::uint64_t revision_ = 0;
    std::vector<std::filesystem::path> conflict_files_;
};

std::string GameKey(const sync::RemoteGame& game) {
    return game.system + "\n" + game.name;
}

std::string CleanTitle(const std::string& raw) {
    const std::string display = library::CleanDisplayName(raw);
    return display.empty() ? raw : display;
}

float CanvasWidth() {
    const float w = Svc().canvas ? Svc().canvas->Width() : 0.0f;
    return w > 0.0f ? w : 1280.0f;
}

void DrawAnimatedBar(gfx::Canvas& canvas, const gfx::Rect& track, const LoadingProgressAnim& anim,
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

struct BannerState {
    std::string key;
    std::string title;
    std::string system;
    std::uint64_t total_bytes = 0;
    float progress = -1.0f;
    bool uploading = false;
    bool queued = false;
    bool cancelling = false;
    std::size_t queue_pos = 1;
    std::size_t queue_total = 1;
};

class WrappedCaption final : public ui::Node {
public:
    explicit WrappedCaption(std::string text) : text_(std::move(text)) {
        id = "sync.games.caption";
    }

    float HeightForWidth(ui::Context& ctx, float max_width) override {
        const float font_size = ctx.theme->text_small;
        const float inner_w = std::max(80.0f, max_width - pad_left - pad_right);
        const auto lines = ui::WrapText(ctx.Text(), text_, font_size, inner_w);
        const float line_h = ctx.Text().Metrics(font_size, gfx::FONT_REGULAR).line_height;
        return pad_top + pad_bottom + static_cast<float>(std::max<std::size_t>(1, lines.size())) * line_h;
    }

protected:
    ui::Size MeasureContent(ui::Context& ctx) override {
        const float font_size = ctx.theme->text_small;
        const float line_h = ctx.Text().Metrics(font_size, gfx::FONT_REGULAR).line_height;
        return {std::min(ctx.Text().Measure(text_, font_size, gfx::FONT_REGULAR), 760.0f), line_h};
    }

    void DrawContent(ui::Context& ctx) override {
        const float font_size = ctx.theme->text_small;
        const float inner_w = std::max(80.0f, rect.w - pad_left - pad_right);
        const auto lines = ui::WrapText(ctx.Text(), text_, font_size, inner_w);
        const float line_h = ctx.Text().Metrics(font_size, gfx::FONT_REGULAR).line_height;
        float y = rect.y + pad_top;
        for (const std::string& line : lines) {
            ui::DrawTextIn(ctx, gfx::Rect{rect.x + pad_left, y, inner_w, line_h}, line, font_size,
                           gfx::FONT_REGULAR, ctx.theme->text_dim, ui::Align::Start);
            y += line_h;
        }
    }

private:
    std::string text_;
};

class DownloadBanner final : public ui::Node {
public:
    explicit DownloadBanner(std::function<void()> on_cancel) {
        id = "sync.games.banner";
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
        cancel_btn->id = "sync.games.cancel";
        cancel_btn->height = 40;
        cancel_btn->SetPadding(18, 0);
    }

    void SetState(BannerState next) {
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
        input.stage = (state_.uploading ? "ul:" : "dl:") + state_.key;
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

        // Top row: EmuDEN mark + compact wordmark + queue status + right-aligned percentage/bytes.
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
                            palette.bar_shimmer.WithAlpha(0.55f * std::sin(PI * glint)), band * 0.5f);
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
            } else if (state_.uploading) {
                if (state_.queue_total > 1) {
                    queue_text = std::format("\xC2\xB7  Uploading {} of {}", state_.queue_pos, state_.queue_total);
                } else {
                    queue_text = "\xC2\xB7  Uploading";
                }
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

        // Middle row: game title + console short name.
        const std::string display_title = state_.uploading ? ("Uploading " + state_.title) : state_.title;
        const std::string title_line =
            state_.system.empty() ? display_title : (display_title + "  \xC2\xB7  " + SystemShortName(state_.system));
        ui::DrawTextIn(ctx, gfx::Rect{left_x, rect.y + 44.0f, content_w, 22.0f}, title_line, theme.text_body,
                       gfx::FONT_BOLD, palette.title, ui::Align::Start);

        // Bottom row: EmuDEN-branded animated progress bar.
        DrawAnimatedBar(canvas, gfx::Rect{left_x, rect.y + 74.0f, content_w, 12.0f}, anim_, palette.bar_track,
                        palette.bar_border, palette.bar_fill, palette.bar_shimmer, palette.bar_tip);
    }

private:
    BannerState state_;
    LoadingProgressAnim anim_;
};

class RemoteGameTile final : public ui::Tile {
public:
    RemoteGameTile(std::string display_title, std::string sys, std::uint64_t bytes, bool is_present)
        : ui::Tile(std::move(display_title), {}, GRID_COVER_W, GRID_COVER_H),
          system(std::move(sys)),
          size(bytes),
          present(is_present) {
        height = GRID_COVER_H + 52.0f;
        UpdateAccessibleLabel();
    }

    std::string cover_path;
    std::string system;
    std::uint64_t size = 0;
    bool present = false;
    bool show_badge = true;

    void SetCoverPath(std::string path) {
        cover_path = path;
        image_path = std::move(path);
    }

    void SetPresent(bool value) {
        if (present != value) {
            present = value;
            UpdateAccessibleLabel();
        }
    }

    void SetDownloadState(bool dl, bool q, bool canc, float frac) {
        downloading_ = dl;
        queued_ = q;
        cancelling_ = canc;
        progress_ = frac;
        UpdateAccessibleLabel();
    }

    bool IsDownloading() const {
        return downloading_;
    }

protected:
    void OnTick(ui::Context& ctx) override {
        ui::Tile::OnTick(ctx);
        if (downloading_) {
            LoadingProgressInput input;
            input.active = true;
            input.stage = "tile";
            input.progress = queued_ ? -1.0 : static_cast<double>(progress_);
            input.indeterminate = queued_ || progress_ < 0.0f;
            input.cancelling = cancelling_;
            tile_anim_.Update(input, ctx.dt);
        }
    }

    void DrawContent(ui::Context& ctx) override {
        gfx::Canvas& canvas = *ctx.canvas;
        const ui::Theme& theme = *ctx.theme;
        const gfx::Rect image = FocusRect();

        const gfx::Texture texture =
            ctx.textures && !cover_path.empty() ? ctx.textures->Get(cover_path) : gfx::Texture{};
        const bool is_placeholder = cover_path.find("placeholders") != std::string::npos;
        if (texture) {
            DrawCover(ctx, image, texture, is_placeholder);
            if (library::IsHackBox(cover_path)) {
                DrawHackSticker(ctx, image, texture, is_placeholder);
            }
        } else {
            canvas.FillRect(image, theme.panel, theme.radius);
            const gfx::Rect inner = image.Inset(12.0f);
            const auto lines = ui::WrapText(ctx.Text(), title, theme.text_body, inner.w);
            const float line_h = ctx.Text().Metrics(theme.text_body, gfx::FONT_BOLD).line_height;
            const std::size_t count = std::min<std::size_t>(lines.size(), 3);
            float ty = inner.y + std::max(0.0f, (inner.h - static_cast<float>(count) * line_h) * 0.5f);
            for (std::size_t i = 0; i < count; ++i) {
                std::string line = lines[i];
                if (i + 1 == count && lines.size() > count) {
                    line = ctx.Text().Elide(line + "\xE2\x80\xA6", theme.text_body, inner.w, gfx::FONT_BOLD);
                }
                ui::DrawTextIn(ctx, gfx::Rect{inner.x, ty, inner.w, line_h}, line, theme.text_body, gfx::FONT_BOLD,
                               theme.fg, ui::Align::Center);
                ty += line_h;
            }
        }

        // Top-left console badge when showing All consoles.
        if (show_badge && !system.empty()) {
            const std::string short_name = SystemShortName(system);
            const float max_w = image.w - 16.0f;
            const float wanted = std::ceil(ctx.Text().Measure(short_name, theme.text_small, gfx::FONT_BOLD)) + 14.0f;
            const float w = std::min(max_w, wanted);
            if (w >= 28.0f) {
                const gfx::Rect chip{image.x + 8.0f, image.y + 8.0f, w, 22.0f};
                canvas.FillRect(chip, theme.dialog, theme.radius_small);
                ui::DrawTextIn(ctx, gfx::Rect{chip.x + 4.0f, chip.y, std::max(0.0f, chip.w - 8.0f), chip.h},
                               short_name, theme.text_small, gfx::FONT_BOLD, theme.fg, ui::Align::Center);
            }
        }

        // Status badge on the cover when already on this device (and not actively downloading).
        if (present && !downloading_) {
            const std::string tag = "On device";
            const float w = std::min(image.w - 16.0f,
                                     std::ceil(ctx.Text().Measure(tag, theme.text_small - 1.0f, gfx::FONT_BOLD)) + 14.0f);
            const gfx::Rect chip{image.Right() - 8.0f - w, image.Bottom() - 8.0f - 22.0f, w, 22.0f};
            canvas.FillRect(chip, theme.dialog.WithAlpha(0.92f), theme.radius_small);
            ui::DrawTextIn(ctx, gfx::Rect{chip.x + 4.0f, chip.y, std::max(0.0f, chip.w - 8.0f), chip.h}, tag,
                           theme.text_small - 1.0f, gfx::FONT_BOLD, theme.fg, ui::Align::Center);
        }

        // Sleek inline animated progress bar along the bottom of every downloading tile's cover.
        if (downloading_) {
            const float strip_h = 34.0f;
            const gfx::Rect strip{image.x, image.Bottom() - strip_h, image.w, strip_h};
            canvas.PushClip(image);
            canvas.FillRect(strip, gfx::Color{12, 14, 18, 212});
            std::string status;
            if (cancelling_) {
                status = "Cancelling\xE2\x80\xA6";
            } else if (queued_) {
                status = "Queued";
            } else if (progress_ >= 0.0f) {
                const int pct = std::clamp(static_cast<int>(std::lround(progress_ * 100.0f)), 0, 100);
                status = std::format("{}%", pct);
            } else {
                status = "Starting\xE2\x80\xA6";
            }
            const gfx::Color white{255, 255, 255, 255};
            ui::DrawTextIn(ctx, gfx::Rect{strip.x + 8.0f, strip.y + 3.0f, strip.w - 16.0f, 15.0f}, status,
                           std::max(11.0f, theme.text_small - 2.0f), gfx::FONT_BOLD, white, ui::Align::Start);
            DrawAnimatedBar(canvas, gfx::Rect{strip.x + 8.0f, strip.Bottom() - 12.0f, strip.w - 16.0f, 6.0f},
                            tile_anim_, white.WithAlpha(0.22f), gfx::Color{0, 0, 0, 0}, white,
                            white.WithAlpha(0.55f), white.WithAlpha(0.85f));
            canvas.PopClip();
        }

        const gfx::Rect caption{rect.x, image.Bottom() + 6.0f, image_width, 22.0f};
        ui::DrawTextIn(ctx, caption, title, theme.text_small + 1.0f, focused ? gfx::FONT_BOLD : gfx::FONT_REGULAR,
                       focused ? theme.fg : theme.text_dim, ui::Align::Start);

        std::string sub;
        if (downloading_) {
            if (cancelling_) {
                sub = "Cancelling\xE2\x80\xA6";
            } else if (queued_) {
                sub = "Queued";
            } else if (progress_ >= 0.0f) {
                const int pct = std::clamp(static_cast<int>(std::lround(progress_ * 100.0f)), 0, 100);
                sub = std::format("Downloading {}%", pct);
            } else {
                sub = "Downloading\xE2\x80\xA6";
            }
        } else if (present) {
            sub = "On this device";
        } else {
            sub = SizeText(size);
        }
        const gfx::Rect sub_rect{rect.x, caption.Bottom() + 1.0f, image_width, 18.0f};
        ui::DrawTextIn(ctx, sub_rect, sub, std::max(11.0f, theme.text_small - 1.0f), gfx::FONT_REGULAR, theme.text_dim,
                       ui::Align::Start);
    }

private:
    void UpdateAccessibleLabel() {
        if (downloading_) {
            if (queued_) {
                label = title + ", Queued";
            } else if (progress_ >= 0.0f) {
                label = title + ", " +
                        std::format("Downloading {}%", std::clamp(static_cast<int>(std::lround(progress_ * 100.0f)), 0, 100));
            } else {
                label = title + ", Downloading";
            }
        } else if (present) {
            label = title + ", On this device";
        } else {
            label = title + ", " + SizeText(size);
        }
    }

    bool downloading_ = false;
    bool queued_ = false;
    bool cancelling_ = false;
    float progress_ = -1.0f;
    LoadingProgressAnim tile_anim_;
};

struct CoverTask {
    std::string key;
    std::string system;
    std::string name;
};

struct CoverResult {
    std::string key;
    std::string path;
};

struct CoverQueueState {
    std::mutex mutex;
    std::vector<CoverResult> ready;
};

struct DownloadEntry {
    std::string key;
    sync::RemoteGame game;
    JobPtr job;
    bool uploading = false;
};

struct UploadSystemRequest {
    std::string file_path;
    std::vector<std::string> preferred_systems;
    std::function<void(const std::string&)> on_choose;
};
UploadSystemRequest g_upload_system_request;

std::string FileExtLower(const std::string& path) {
    std::string ext = ToLower(PathToUtf8(PathFromUtf8(path).extension()));
    if (!ext.empty() && ext[0] == '.') {
        ext.erase(0, 1);
    }
    return ext;
}

std::vector<std::string> MatchingSyncConsoles(const std::string& ext) {
    std::vector<std::string> matches;
    if (ext.empty() || Svc().plugins == nullptr) {
        return matches;
    }
    for (const plugins::Console& console : Svc().plugins->Consoles()) {
        if (!console.sync) {
            continue;
        }
        if (std::find(console.extensions.begin(), console.extensions.end(), ext) != console.extensions.end()) {
            matches.push_back(console.id);
        }
    }
    return matches;
}

std::string UnambiguousSystemForExt(const std::string& ext) {
    static const std::pair<const char*, const char*> kMap[] = {
        {"nup", "switch2"}, {"nsp", "switch2"}, {"xci", "switch2"}, {"nsz", "switch2"}, {"xcz", "switch2"},
        {"gba", "gba"},     {"gbc", "gbc"},     {"gb", "gb"},       {"nds", "nds"},     {"3ds", "3ds"},
        {"n64", "n64"},     {"z64", "n64"},     {"sfc", "snes"},    {"smc", "snes"},    {"nes", "nes"},
        {"pbp", "psp"},     {"cso", "psp"},     {"md", "genesis"},
    };
    for (const auto& [e, sys] : kMap) {
        if (ext == e) {
            return sys;
        }
    }
    return {};
}

class UploadSystemScreen final : public ui::Page {
public:
    UploadSystemScreen() : request_(g_upload_system_request) {}

    void Build() override {
        ui::Node* content = BuildPlainFrame(*this, "Choose console for upload");
        const std::string name = PathToUtf8(PathFromUtf8(request_.file_path).filename());
        content->Emplace<ui::Label>(name)->tone = ui::Tone::Dim;

        ui::Node* list = content->Add(ui::MakeList(8));
        list->id = "sync.upload_system.list";
        list->pad_bottom = 24;

        std::vector<std::string> systems = request_.preferred_systems;
        if (Svc().plugins != nullptr) {
            for (const plugins::Console& console : Svc().plugins->Consoles()) {
                if (!console.sync) {
                    continue;
                }
                if (std::find(systems.begin(), systems.end(), console.id) == systems.end()) {
                    systems.push_back(console.id);
                }
            }
        }
        std::vector<ui::RowSpec> rows;
        rows.reserve(systems.size());
        for (const std::string& sys : systems) {
            rows.push_back(ActionRow("sync.upload_system." + sys, SystemName(sys), [this, sys] {
                const auto on_choose = request_.on_choose;
                GetStage().Pop();
                if (on_choose) {
                    on_choose(sys);
                }
            }));
        }
        AddRows(list, std::move(rows));
    }

    std::vector<ui::Hint> Hints() const override {
        return {{input::Nav::Confirm, Tr("hint.select")}, {input::Nav::Back, Tr("common.back")}};
    }

private:
    UploadSystemRequest request_;
};

// Matches an indexed library Entry to a remote game quickly on the main thread.
std::string FindLocalCover(const std::vector<library::Entry>& entries, const sync::RemoteGame& game) {
    const library::ParsedName parsed = library::ParseGameName(game.name);
    const std::string display = parsed.display.empty() ? game.name : parsed.display;
    const std::string match_key = library::MatchKey(game.name);
    std::string fallback;
    for (const library::Entry& entry : entries) {
        if (entry.system != game.system || entry.cover.empty() || !IsRegularFile(PathFromUtf8(entry.cover))) {
            continue;
        }
        const std::string& src = entry.original_name.empty() ? entry.name : entry.original_name;
        const bool exact = EqualsNoCase(entry.original_name, game.name) || EqualsNoCase(entry.name, display) ||
                           EqualsNoCase(entry.name, game.name);
        const bool key_hit = !match_key.empty() && library::MatchKey(src) == match_key &&
                             (entry.disc == parsed.disc || entry.disc == 0 || parsed.disc == 0);
        if (exact || key_hit) {
            if (!entry.placeholder_cover) {
                return entry.cover;
            }
            if (fallback.empty()) {
                fallback = entry.cover;
            }
        }
    }
    return fallback;
}

class RemoteGamesScreen final : public ui::Page {
public:
    ~RemoteGamesScreen() override {
        if (cover_job_) {
            cover_job_->Cancel();
        }
    }

    void Build() override {
        tiles_by_key_.clear();
        banner_ = nullptr;
        cancel_btn_ = nullptr;
        upload_btn_ = nullptr;
        delete_btn_ = nullptr;
        refresh_btn_ = nullptr;
        grid_ = nullptr;

        width_ = CanvasWidth();
        ui::Node* content = BuildPlainFrame(*this, "");
        content->gap = 12;

        sync::Engine* engine = SyncSvc();
        sync_revision_ = engine != nullptr ? engine->RemoteGamesRevision() : 0;
        if (engine == nullptr) {
            content->Emplace<ui::Label>("Your game library", Svc().theme->text_title, gfx::FONT_BOLD);
            return;
        }
        if (!engine->State().games_pass) {
            last_bg_games_done_ = 0;
        } else if (last_bg_games_done_ == 0) {
            last_bg_games_done_ = engine->State().games_done;
        }
        if (!job_) {
            job_ = engine->RefreshRemoteGames();
        }
        shown_ = job_->Finished();

        const bool narrow = PageWidth() < 760.0f;
        ui::Node* header = content->Add(ui::MakeBox(ui::Axis::Row, 12));
        header->align = ui::Align::Center;
        header->Emplace<ui::Label>("Your game library", narrow ? Svc().theme->text_title - 4 : Svc().theme->text_title,
                                   gfx::FONT_BOLD);

        if (!job_->Finished()) {
            auto* spacer = header->Emplace<ui::Node>();
            spacer->grow = 1;
            spacer->width = 0;
            spacer->height = 1;
            AddHeaderActions(header, true);
            AddDriveCaption(content, engine);
            AttachBanner(content);
            content->Emplace<ui::Label>(JobText(job_, "Looking"))->tone = ui::Tone::Dim;
            return;
        }
        if (job_->State() == JobState::Failed) {
            auto* spacer = header->Emplace<ui::Node>();
            spacer->grow = 1;
            spacer->width = 0;
            spacer->height = 1;
            AddHeaderActions(header, false);
            AddDriveCaption(content, engine);
            AttachBanner(content);
            content->Emplace<ui::Label>(job_->Error())->tone = ui::Tone::Dim;
            return;
        }

        games_ = engine->RemoteGames();
        if (games_.empty()) {
            auto* spacer = header->Emplace<ui::Node>();
            spacer->grow = 1;
            spacer->width = 0;
            spacer->height = 1;
            AddHeaderActions(header, false);
            AddDriveCaption(content, engine);
            AttachBanner(content);
            content->Emplace<ui::Label>(
                       "No games yet. Use Upload game above or turn on \"Upload my games\" on a device that has them.")
                ->tone = ui::Tone::Dim;
            return;
        }

        // Collect consoles present in remote_games_, in plugin order first.
        std::vector<std::string> systems;
        for (const plugins::Console& console : Svc().plugins->Consoles()) {
            if (std::any_of(games_.begin(), games_.end(),
                            [&](const sync::RemoteGame& g) { return g.system == console.id; })) {
                systems.push_back(console.id);
            }
        }
        for (const sync::RemoteGame& game : games_) {
            if (std::find(systems.begin(), systems.end(), game.system) == systems.end()) {
                systems.push_back(game.system);
            }
        }

        filters_.clear();
        filters_.push_back({"", Tr("library.all")});
        for (const std::string& sys : systems) {
            filters_.push_back({sys, SystemName(sys)});
        }
        if (std::none_of(filters_.begin(), filters_.end(),
                         [&](const auto& f) { return f.first == filter_; })) {
            filter_.clear();
        }

        std::vector<const sync::RemoteGame*> filtered;
        filtered.reserve(games_.size());
        for (const sync::RemoteGame& game : games_) {
            if (filter_.empty() || game.system == filter_) {
                filtered.push_back(&game);
            }
        }

        auto* count = header->Emplace<ui::Label>(GameCount(filtered.size()));
        count->tone = ui::Tone::Dim;
        auto* spacer = header->Emplace<ui::Node>();
        spacer->grow = 1;
        spacer->width = 0;
        spacer->height = 1;
        AddHeaderActions(header, false);
        AddDriveCaption(content, engine);

        // Filter bar: All + one chip per console present in remote_games_.
        ui::Node* chips = content->Add(ui::MakeShelf(8));
        chips->id = "sync.games.chips";
        chips->SetPadding(4, 4);
        for (const auto& [key, label_text] : filters_) {
            auto* chip = chips->Emplace<ui::Button>(label_text, [this, key] { SetFilter(key); });
            chip->id = key.empty() ? "sync.games.chip.all" : ("sync.games.chip." + key);
            chip->height = 40;
            chip->selected = key == filter_;
        }

        // Docked EmuDEN-branded transfer card (stays in tree with visibility toggled to keep scroll & focus intact).
        AttachBanner(content);

        // Responsive cover art grid.
        const Services::SafePadding safe = SafeMargins();
        const float room = std::max(GRID_COVER_W, PageWidth() - (Svc().theme->margin * 2.0f + safe.left + safe.right) - 20.0f);
        const int columns = GridColumns(room, GRID_COVER_W, 18.0f);

        grid_ = content->Add(ui::MakeList(14));
        grid_->id = "sync.games.grid";
        grid_->pad_top = 8;
        grid_->pad_left = 10;
        grid_->pad_bottom = 24;
        grid_->scroll_margin = 30;

        const std::vector<library::Entry> local_entries =
            Svc().library ? Svc().library->Entries() : std::vector<library::Entry>{};

        std::vector<CoverTask> unresolved_visible;
        std::set<std::string> visible_keys;
        ui::Node* row = nullptr;
        int in_row = 0;
        for (const sync::RemoteGame* gp : filtered) {
            if (!row || in_row == columns) {
                row = grid_->Add(ui::MakeBox(ui::Axis::Row, 18));
                row->align = ui::Align::Start;
                in_row = 0;
            }
            const sync::RemoteGame& game = *gp;
            const std::string key = GameKey(game);
            visible_keys.insert(key);

            auto* tile = row->Emplace<RemoteGameTile>(CleanTitle(game.name), game.system, game.size, game.present);
            tile->id = "sync.game." + game.system + "." + game.name;
            tile->show_badge = filter_.empty();
            tile->on_activate = [this, game, key] { ActivateGame(game, key); };
            tile->on_focus = [this, id = tile->id, key] {
                last_tile_id_ = id;
                last_tile_key_ = key;
            };
            tiles_by_key_[key] = tile;

            if (auto found = resolved_covers_.find(key); found != resolved_covers_.end() && !found->second.empty()) {
                tile->SetCoverPath(found->second);
            } else {
                const std::string local = FindLocalCover(local_entries, game);
                if (!local.empty()) {
                    resolved_covers_[key] = local;
                    tile->SetCoverPath(local);
                } else {
                    unresolved_visible.push_back({key, game.system, game.name});
                }
            }

            if (const auto dl = den::app::FindDownload(GameDownloadKey(game.system, game.name))) {
                const bool queued = dl->state == DownloadState::Queued || dl->state == DownloadState::Paused;
                tile->SetDownloadState(true, queued, dl->cancelling, dl->progress);
            } else if (const DownloadEntry* ul = FindDownload(key)) {
                const bool queued = ul->job->State() == JobState::Queued || ul->job->Message() == "Queued";
                tile->SetDownloadState(true, queued, ul->job->CancelRequested(), ul->job->Progress());
            }
            ++in_row;
        }

        // Queue remaining non-visible games after the currently visible ones.
        for (const sync::RemoteGame& game : games_) {
            const std::string key = GameKey(game);
            if (visible_keys.contains(key)) {
                continue;
            }
            if (auto found = resolved_covers_.find(key); found != resolved_covers_.end() && !found->second.empty()) {
                continue;
            }
            const std::string local = FindLocalCover(local_entries, game);
            if (!local.empty()) {
                resolved_covers_[key] = local;
            } else {
                unresolved_visible.push_back({key, game.system, game.name});
            }
        }

        if (!unresolved_visible.empty()) {
            StartCoverJob(std::move(unresolved_visible));
        }
        SyncBannerState();
    }

    void Update(ui::Context&) override {
        if (CanvasWidth() != width_) {
            Rebuild();
            return;
        }
        if (job_ && job_->Finished() && !shown_) {
            shown_ = true;
            Rebuild();
            return;
        }

        DrainCoverResults();

        if (sync::Engine* engine = SyncSvc()) {
            const sync::SyncState bg_state = engine->State();
            if (bg_state.games_done > last_bg_games_done_) {
                last_bg_games_done_ = bg_state.games_done;
                if (!job_ || job_->Finished()) {
                    job_ = engine->RefreshRemoteGames();
                    shown_ = false;
                }
            } else if (!bg_state.running && !bg_state.games_pass) {
                last_bg_games_done_ = 0;
            }
        }

        bool deleted_any = false;
        for (auto it = deletes_.begin(); it != deletes_.end();) {
            if (it->job->Finished()) {
                const JobState st = it->job->State();
                if (st == JobState::Done) {
                    deleted_any = true;
                    TouchGames();
                    Svc().stage->Toast("Deleted \"" + it->title + "\" from online library.", 3.5f);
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
        bool uploaded_any = false;
        for (auto it = downloads_.begin(); it != downloads_.end();) {
            if (it->job->Finished()) {
                const JobState st = it->job->State();
                if (it->uploading) {
                    if (st == JobState::Done) {
                        uploaded_any = true;
                        Svc().stage->Toast("Uploaded to your game library.", 4.0f);
                    } else if (st == JobState::Cancelled) {
                        Svc().stage->Toast("Upload cancelled.", 2.5f);
                    } else {
                        Svc().stage->Toast(it->job->Error(), 4.0f);
                    }
                } else {
                    if (st == JobState::Done) {
                        MarkGamePresent(it->key);
                        Svc().stage->Toast("Downloaded. It is in your library.", 4.0f);
                    } else if (st == JobState::Cancelled) {
                        Svc().stage->Toast("Download cancelled.", 2.5f);
                    } else {
                        Svc().stage->Toast(it->job->Error(), 4.0f);
                    }
                    if (auto tile_it = tiles_by_key_.find(it->key); tile_it != tiles_by_key_.end()) {
                        tile_it->second->SetDownloadState(false, false, false, -1.0f);
                        if (st == JobState::Done) {
                            tile_it->second->SetPresent(true);
                        }
                    }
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
        const std::uint64_t now_sync_rev = SyncSvc() ? SyncSvc()->RemoteGamesRevision() : 0;
        if (uploaded_any || deleted_any || (job_ && job_->Finished() && now_sync_rev != sync_revision_)) {
            if (sync::Engine* engine = SyncSvc()) {
                games_ = engine->RemoteGames();
            }
            Rebuild(false);
            return;
        }

        for (const auto& [key, tile] : tiles_by_key_) {
            if (const sync::RemoteGame* gp = FindGameByKey(key)) {
                if (const auto dl = den::app::FindDownload(GameDownloadKey(gp->system, gp->name))) {
                    const bool queued = dl->state == DownloadState::Queued || dl->state == DownloadState::Paused;
                    tile->SetDownloadState(true, queued, dl->cancelling, dl->progress);
                    continue;
                }
            }
            tile->SetDownloadState(false, false, false, -1.0f);
        }
        for (const DownloadEntry& dl : downloads_) {
            if (dl.uploading) {
                continue;
            }
            if (auto tile_it = tiles_by_key_.find(dl.key); tile_it != tiles_by_key_.end()) {
                const bool queued = dl.job->State() == JobState::Queued || dl.job->Message() == "Queued";
                tile_it->second->SetDownloadState(true, queued, dl.job->CancelRequested(), dl.job->Progress());
            }
        }

        if (banner_) {
            const DownloadsOverview ov = GetDownloadsOverview();
            const bool has_global_dl = ov.active_count + ov.queued_count + ov.paused_count > 0;
            const bool has_bg = BackgroundUploadState().has_value();
            const bool show = !downloads_.empty() || has_global_dl || has_bg;
            banner_->visible = show;
            if (cancel_btn_) {
                cancel_btn_->visible = !downloads_.empty() || has_global_dl;
            }
            if (show) {
                SyncBannerState();
            } else if (completed_any && cancel_btn_ != nullptr && Focus() == cancel_btn_) {
                RestoreTileFocus();
            }
        }

        if (focus_grid_) {
            focus_grid_ = false;
            RestoreTileFocus();
        }
    }

    bool OnNav(input::Nav nav) override {
        if (nav == input::Nav::Option) {
            if (dynamic_cast<const RemoteGameTile*>(Focus()) != nullptr) {
                ConfirmDeleteSelected();
                return true;
            }
            return false;
        }
        if ((nav == input::Nav::ShoulderL || nav == input::Nav::ShoulderR) && filters_.size() > 1) {
            StepFilter(nav == input::Nav::ShoulderR ? 1 : -1);
            return true;
        }
        return false;
    }

    std::vector<ui::Hint> Hints() const override {
        std::vector<ui::Hint> hints;
        if (const auto* tile = dynamic_cast<const RemoteGameTile*>(Focus())) {
            if (tile->IsDownloading()) {
                hints.push_back({input::Nav::Confirm, "Cancel"});
            } else {
                hints.push_back({input::Nav::Confirm, tile->present ? "On device" : "Download"});
                hints.push_back({input::Nav::Option, "Delete"});
            }
        } else {
            hints.push_back({input::Nav::Confirm, Tr("hint.select")});
        }
        if (filters_.size() > 1) {
            hints.push_back({input::Nav::ShoulderR, Tr("hint.next_filter")});
        }
        hints.push_back({input::Nav::Back, Tr("common.back")});
        return hints;
    }

private:
    void AttachBanner(ui::Node* content) {
        banner_ = content->Emplace<DownloadBanner>([this] { CancelActiveDownload(); });
        cancel_btn_ = banner_->cancel_btn;
        const DownloadsOverview ov = GetDownloadsOverview();
        const bool has_global_dl = ov.active_count + ov.queued_count + ov.paused_count > 0;
        const bool has_bg = BackgroundUploadState().has_value();
        banner_->visible = !downloads_.empty() || has_global_dl || has_bg;
        if (cancel_btn_) {
            cancel_btn_->visible = !downloads_.empty() || has_global_dl;
        }
        SyncBannerState();
    }

    void AddDriveCaption(ui::Node* content, sync::Engine* engine) {
        const bool is_gdrive = engine->Active() == "emuden.sync.gdrive";
        const std::string text =
            is_gdrive
                ? "Google Drive's sign-in only lets EmuDEN see files uploaded by EmuDEN itself. "
                  "Files added in a web browser stay hidden. Use Upload game here, or turn on "
                  "\"Upload my games\" on a device with your ROMs."
                : "Use Upload game to add a ROM from this device, or enable \"Upload my games\" on a device with your "
                  "ROMs.";
        content->Emplace<WrappedCaption>(text);
    }

    void AddHeaderActions(ui::Node* header, bool refreshing) {
        upload_btn_ = header->Emplace<ui::Button>("Upload game", [this] { PickGameToUpload(); });
        upload_btn_->id = "sync.games.upload";
        upload_btn_->height = 40;
        upload_btn_->SetPadding(16, 0);

        delete_btn_ = header->Emplace<ui::Button>("Delete", [this] { ConfirmDeleteSelected(); });
        delete_btn_->id = "sync.games.delete";
        delete_btn_->height = 40;
        delete_btn_->SetPadding(16, 0);
        delete_btn_->visible = !games_.empty();

        refresh_btn_ = header->Emplace<ui::Button>(refreshing ? "Refreshing\xE2\x80\xA6" : "Refresh", [this] {
            if (job_ && !job_->Finished()) {
                return;
            }
            DrainCoverResults();
            if (cover_job_) {
                cover_job_->Cancel();
                cover_job_.reset();
            }
            cover_state_.reset();
            job_ = SyncSvc() ? SyncSvc()->RefreshRemoteGames() : nullptr;
            shown_ = false;
            Rebuild(false);
        });
        refresh_btn_->id = "sync.games.refresh";
        refresh_btn_->height = 40;
        refresh_btn_->SetPadding(16, 0);
    }

    void PickGameToUpload() {
        sync::Engine* engine = SyncSvc();
        if (engine == nullptr) {
            return;
        }
        PickOptions options;
        options.title = "Choose a game to upload";
        options.files = true;
        options.extensions = {"nup", "nsp", "xci", "nsz", "xcz", "zip", "7z",  "iso", "chd", "rvz",
                              "gba", "gbc", "gb",  "nds", "3ds", "n64", "z64", "sfc", "smc", "nes",
                              "bin", "cue", "pbp", "cso", "md"};
        if (Svc().plugins != nullptr) {
            for (const plugins::Console& console : Svc().plugins->Consoles()) {
                if (!console.sync) {
                    continue;
                }
                for (const std::string& ext : console.extensions) {
                    const std::string lower = ToLower(ext);
                    if (!lower.empty() &&
                        std::find(options.extensions.begin(), options.extensions.end(), lower) ==
                            options.extensions.end()) {
                        options.extensions.push_back(lower);
                    }
                }
            }
        }
        const std::string chosen_filter = filter_;
        const std::weak_ptr<bool> alive = alive_;
        Pick(std::move(options), [this, alive, chosen_filter](const std::string& path) {
            if (alive.expired()) {
                return;
            }
            HandlePickedUpload(path, chosen_filter);
        });
    }

    void HandlePickedUpload(const std::string& path, const std::string& chosen_filter) {
        if (!chosen_filter.empty()) {
            StartUpload(chosen_filter, path);
            return;
        }
        const std::string ext = FileExtLower(path);
        const std::string direct = UnambiguousSystemForExt(ext);
        if (!direct.empty()) {
            StartUpload(direct, path);
            return;
        }
        std::vector<std::string> matches = MatchingSyncConsoles(ext);
        if (matches.size() == 1) {
            StartUpload(matches.front(), path);
            return;
        }
        g_upload_system_request = UploadSystemRequest{
            path, std::move(matches),
            [this, alive = std::weak_ptr<bool>(alive_), path](const std::string& system) {
                if (!alive.expired()) {
                    StartUpload(system, path);
                }
            }};
        Svc().stage->Push("sync.upload_system");
    }

    void StartUpload(const std::string& system, const std::string& path) {
        sync::Engine* engine = SyncSvc();
        if (engine == nullptr) {
            return;
        }
        const std::filesystem::path fs_path = PathFromUtf8(path);
        const std::string filename = PathToUtf8(fs_path.filename());
        const std::string stem = PathToUtf8(fs_path.stem());
        std::error_code ec;
        const std::uint64_t size = std::filesystem::file_size(fs_path, ec);

        sync::RemoteGame game;
        game.system = ToLower(system);
        game.name = stem.empty() ? filename : stem;
        game.paths = {std::string(sync::GAMES) + "/" + game.system + "/" + filename};
        game.size = ec ? 0 : size;
        game.present = true;

        const std::string key = "upload:" + GameKey(game);
        if (FindDownloadMut(key) != nullptr) {
            Svc().stage->Toast("Already uploading.", 2.5f);
            return;
        }
        JobPtr job = engine->StartUploadGame(game.system, fs_path);
        if (!job) {
            Svc().stage->Toast("Upload could not start.", 3.0f);
            return;
        }
        downloads_.push_back({key, std::move(game), std::move(job), true});
        if (banner_) {
            banner_->visible = true;
            if (cancel_btn_) {
                cancel_btn_->visible = true;
            }
            SyncBannerState();
        } else {
            Rebuild(false);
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
                resolved_covers_[item.key] = item.path;
                if (auto tile_it = tiles_by_key_.find(item.key); tile_it != tiles_by_key_.end()) {
                    tile_it->second->SetCoverPath(item.path);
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
        cover_job_ = Svc().jobs->Run("Remote game covers", [library, state, tasks = std::move(tasks)](Job& job) {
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
                    state->ready.push_back({task.key, std::move(path)});
                }
            }
            return Status{};
        });
    }

    const DownloadEntry* FindDownload(const std::string& key) const {
        for (const DownloadEntry& dl : downloads_) {
            if (dl.key == key) {
                return &dl;
            }
        }
        return nullptr;
    }

    DownloadEntry* FindDownloadMut(const std::string& key) {
        for (DownloadEntry& dl : downloads_) {
            if (dl.key == key) {
                return &dl;
            }
        }
        return nullptr;
    }

    bool IsGamePresent(const std::string& key) const {
        for (const sync::RemoteGame& g : games_) {
            if (GameKey(g) == key) {
                return g.present;
            }
        }
        return false;
    }

    void MarkGamePresent(const std::string& key) {
        for (sync::RemoteGame& g : games_) {
            if (GameKey(g) == key) {
                g.present = true;
            }
        }
    }

    const sync::RemoteGame* FindGameByKey(const std::string& key) const {
        for (const sync::RemoteGame& g : games_) {
            if (GameKey(g) == key) {
                return &g;
            }
        }
        return nullptr;
    }

    void ConfirmDeleteSelected() {
        const sync::RemoteGame* target = FindGameByKey(last_tile_key_);
        if (target == nullptr) {
            Svc().stage->Toast("Highlight a game first, then press Delete.", 3.0f);
            return;
        }
        ConfirmDeleteGame(*target, last_tile_key_);
    }

    void ConfirmDeleteGame(const sync::RemoteGame& game, const std::string& key) {
        if (FindDownload(key) != nullptr ||
            den::app::FindDownload(GameDownloadKey(game.system, game.name)).has_value()) {
            Svc().stage->Toast("Cancel the transfer before deleting.", 3.0f);
            return;
        }
        for (const DeleteEntry& del : deletes_) {
            if (del.key == key && !del.job->Finished()) {
                return;
            }
        }
        if (SyncSvc() == nullptr) {
            return;
        }
        const std::string title = CleanTitle(game.name);
        const std::weak_ptr<bool> alive = alive_;
        Svc().stage->Confirm(
            "Delete from online library?",
            std::format("Move \"{}\" ({}) to your sync provider's trash? Any copy on this device stays.", title,
                        SizeText(game.size)),
            "Delete", [this, alive, game, key, title] {
                if (alive.expired() || SyncSvc() == nullptr) {
                    return;
                }
                JobPtr job = SyncSvc()->StartDeleteRemoteGame(game);
                if (!job) {
                    Svc().stage->Toast("Could not delete from online library.", 3.5f);
                    return;
                }
                deletes_.push_back({key, title, job});
            });
    }

    void ActivateGame(const sync::RemoteGame& game, const std::string& key) {
        const std::string dl_key = GameDownloadKey(game.system, game.name);
        if (den::app::FindDownload(dl_key).has_value()) {
            CancelDownloadByKey(dl_key);
            if (auto tile_it = tiles_by_key_.find(key); tile_it != tiles_by_key_.end()) {
                tile_it->second->SetDownloadState(false, false, false, -1.0f);
            }
            SyncBannerState();
            return;
        }
        if (IsGamePresent(key)) {
            Svc().stage->Toast("Already on this device.", 2.0f);
            return;
        }
        std::string cover;
        if (const auto cit = resolved_covers_.find(key); cit != resolved_covers_.end()) {
            cover = cit->second;
        }
        const auto res = EnqueueGameDownload(game, cover);
        if (res.uid == 0) {
            Svc().stage->Toast("Download could not start.", 3.0f);
            return;
        }
        if (const auto dl = den::app::FindDownload(dl_key)) {
            if (auto tile_it = tiles_by_key_.find(key); tile_it != tiles_by_key_.end()) {
                const bool queued = dl->state == DownloadState::Queued || dl->state == DownloadState::Paused;
                tile_it->second->SetDownloadState(true, queued, dl->cancelling, dl->progress);
            }
        }
        if (banner_) {
            banner_->visible = true;
            if (cancel_btn_) {
                cancel_btn_->visible = true;
            }
            SyncBannerState();
        }
    }

    void CancelActiveDownload() {
        if (!downloads_.empty()) {
            DownloadEntry* active = ActiveDownload();
            if (active != nullptr && !active->job->Finished() && !active->job->CancelRequested()) {
                active->job->Cancel();
                if (auto tile_it = tiles_by_key_.find(active->key); tile_it != tiles_by_key_.end()) {
                    tile_it->second->SetDownloadState(true, false, true, active->job->Progress());
                }
                SyncBannerState();
            }
            return;
        }
        const DownloadsSnapshot snap = GetDownloadsSnapshot();
        if (snap.active) {
            CancelDownload(snap.active->uid);
        } else if (!snap.pending.empty()) {
            CancelDownload(snap.pending.front().uid);
        }
        SyncBannerState();
    }

    DownloadEntry* ActiveDownload() {
        for (DownloadEntry& dl : downloads_) {
            if (!dl.job->Finished() && dl.job->State() == JobState::Running && dl.job->Message() != "Queued") {
                return &dl;
            }
        }
        return downloads_.empty() ? nullptr : &downloads_.front();
    }

    std::optional<sync::SyncState> BackgroundUploadState() const {
        if (!downloads_.empty()) {
            return std::nullopt;
        }
        sync::Engine* engine = SyncSvc();
        if (engine == nullptr) {
            return std::nullopt;
        }
        sync::SyncState state = engine->State();
        if (state.running && state.games_pass && !state.current.empty() &&
            sync::CategoryOf(state.current) == sync::GAMES) {
            return state;
        }
        return std::nullopt;
    }

    void SyncBannerState() {
        if (!banner_) {
            return;
        }
        if (downloads_.empty()) {
            const DownloadsSnapshot snap = GetDownloadsSnapshot();
            const DownloadRecord* target =
                snap.active ? &*snap.active : (snap.pending.empty() ? nullptr : &snap.pending.front());
            if (target != nullptr) {
                BannerState state;
                state.key = target->key;
                state.title = target->title;
                state.system = target->system;
                state.total_bytes = target->bytes_total;
                state.progress = target->progress;
                state.uploading = false;
                state.queued = target->state == DownloadState::Queued || target->state == DownloadState::Paused;
                state.cancelling = target->cancelling;
                state.queue_total = (snap.active ? 1 : 0) + snap.pending.size();
                state.queue_pos = 1;
                banner_->SetState(std::move(state));
                return;
            }
            const std::optional<sync::SyncState> bg = BackgroundUploadState();
            if (!bg) {
                return;
            }
            const std::size_t slash = bg->current.rfind('/');
            const std::string filename = slash == std::string::npos ? bg->current : bg->current.substr(slash + 1);
            const std::string stem = PathToUtf8(PathFromUtf8(filename).stem());
            const int total = std::max(1, bg->games_total);
            BannerState state;
            state.key = "bg:" + bg->current;
            state.title = CleanTitle(stem.empty() ? filename : stem);
            state.system = sync::SystemOf(bg->current);
            state.total_bytes = bg->size;
            state.progress = bg->fraction;
            state.uploading = true;
            state.queued = false;
            state.cancelling = false;
            state.queue_total = static_cast<std::size_t>(total);
            state.queue_pos = static_cast<std::size_t>(std::clamp(bg->games_done + 1, 1, total));
            banner_->SetState(std::move(state));
            return;
        }
        const DownloadEntry* active = ActiveDownload();
        if (active == nullptr) {
            return;
        }
        const std::size_t total = completed_in_batch_ + downloads_.size();
        const std::size_t pos = std::min(completed_in_batch_ + 1, total);
        const bool queued = active->job->State() == JobState::Queued || active->job->Message() == "Queued";
        BannerState state;
        state.key = active->key;
        state.title = CleanTitle(active->game.name);
        state.system = active->game.system;
        state.total_bytes = active->game.size;
        state.progress = active->job->Progress();
        state.uploading = active->uploading;
        state.queued = queued;
        state.cancelling = active->job->CancelRequested();
        state.queue_pos = pos;
        state.queue_total = total;
        banner_->SetState(std::move(state));
    }

    void SetFilter(const std::string& sys) {
        if (sys != filter_) {
            filter_ = sys;
            last_tile_id_.clear();
            Rebuild(false);
        }
    }

    void StepFilter(int direction) {
        if (filters_.size() <= 1) {
            return;
        }
        const int count = static_cast<int>(filters_.size());
        int index = 0;
        for (int i = 0; i < count; ++i) {
            if (filters_[static_cast<std::size_t>(i)].first == filter_) {
                index = i;
                break;
            }
        }
        const int next = ((index + direction) % count + count) % count;
        SetFilter(filters_[static_cast<std::size_t>(next)].first);
        focus_grid_ = true;
    }

    void RestoreTileFocus() {
        if (!last_tile_id_.empty()) {
            if (ui::Node* node = Root().FindById(last_tile_id_); node && node->visible && node->focusable) {
                SetFocus(node);
                return;
            }
        }
        if (grid_ != nullptr) {
            std::vector<ui::Node*> tiles;
            grid_->CollectFocusable(tiles);
            if (!tiles.empty()) {
                SetFocus(tiles.front());
                return;
            }
        }
        if (refresh_btn_ != nullptr && refresh_btn_->visible) {
            SetFocus(refresh_btn_);
        }
    }

    struct DeleteEntry {
        std::string key;
        std::string title;
        JobPtr job;
    };

    JobPtr job_;
    bool shown_ = false;
    float width_ = 0.0f;
    bool focus_grid_ = false;
    std::uint64_t sync_revision_ = 0;
    std::string filter_;
    std::string last_tile_id_;
    std::string last_tile_key_;
    std::vector<sync::RemoteGame> games_;
    std::vector<std::pair<std::string, std::string>> filters_;
    std::vector<DownloadEntry> downloads_;
    std::vector<DeleteEntry> deletes_;
    std::size_t completed_in_batch_ = 0;
    int last_bg_games_done_ = 0;
    std::map<std::string, RemoteGameTile*> tiles_by_key_;
    std::map<std::string, std::string> resolved_covers_;
    JobPtr cover_job_;
    std::shared_ptr<CoverQueueState> cover_state_;
    DownloadBanner* banner_ = nullptr;
    ui::Button* cancel_btn_ = nullptr;
    ui::Button* upload_btn_ = nullptr;
    ui::Button* delete_btn_ = nullptr;
    ui::Button* refresh_btn_ = nullptr;
    ui::Node* grid_ = nullptr;
    std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
};

} // namespace

DEN_REGISTER_SCREEN("sync.conflicts", ConflictsScreen);
DEN_REGISTER_SCREEN("sync.games", RemoteGamesScreen);
DEN_REGISTER_SCREEN("sync.upload_system", UploadSystemScreen);

} // namespace den::app
