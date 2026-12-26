// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Steam-style Downloads screen: live speed graph, active download, ordered queue, available
// console and plugin updates, and recent completed/failed items.

#include <algorithm>
#include <cmath>
#include <format>
#include <optional>
#include <string>
#include <vector>

#include "den/app/app.h"
#include "den/app/downloads.h"
#include "den/app/feature_api.h"
#include "den/app/frame.h"
#include "den/app/games.h"
#include "den/app/registry.h"
#include "den/base/files.h"
#include "den/library/names.h"
#include "den/ui/widgets.h"
#include "engine_loading.h"
#include "page_widths.h"

namespace den::app {

namespace {

void DrawShimmerBar(gfx::Canvas& canvas, const gfx::Rect& track, const LoadingProgressAnim& anim,
                    const LoadingPalette& palette) {
    const float radius = track.h * 0.5f;
    canvas.FillRect(track, palette.bar_track, radius);
    if (palette.bar_border.a > 0) {
        canvas.StrokeRect(track, palette.bar_border, 1.0f, radius);
    }
    canvas.PushClip(track);
    if (anim.Indeterminate()) {
        const BarSpan span = ComputeIndeterminateSweep(anim.SweepPhase());
        const float x = track.x + span.start * track.w;
        const float w = std::max(track.h, (span.end - span.start) * track.w);
        if (span.alpha > 0.01f) {
            const gfx::Rect pill{x, track.y, w, track.h};
            canvas.FillRect(pill, palette.bar_fill.WithAlpha(0.88f * span.alpha), radius);
            const float hl_w = std::min(w * 0.45f, 48.0f);
            canvas.FillRect(gfx::Rect{pill.Right() - hl_w, pill.y, hl_w, pill.h},
                            palette.bar_shimmer.WithAlpha(0.75f * span.alpha), radius);
        }
    } else {
        const float frac = std::clamp(anim.DisplayProgress(), 0.0f, 1.0f);
        const float fill_w = frac > 0.001f ? std::max(track.h, track.w * frac) : 0.0f;
        if (fill_w > 0.0f) {
            const gfx::Rect fill{track.x, track.y, std::min(fill_w, track.w), track.h};
            canvas.FillRect(fill, palette.bar_fill, radius);
            const BarSpan shimmer = ComputeShimmerBand(anim.ShimmerPhase());
            if (shimmer.alpha > 0.01f && fill.w > track.h * 1.2f) {
                canvas.PushClip(fill);
                const float sx = fill.x + shimmer.start * fill.w;
                const float sw = std::max(14.0f, (shimmer.end - shimmer.start) * fill.w);
                canvas.FillRect(gfx::Rect{sx, fill.y, sw, fill.h},
                                palette.bar_shimmer.WithAlpha(shimmer.alpha), radius);
                if (frac < 0.995f) {
                    const float tip_w = std::min(14.0f, fill.w * 0.35f);
                    canvas.FillRect(gfx::Rect{fill.Right() - tip_w, fill.y, tip_w, fill.h},
                                    palette.bar_tip, radius);
                }
                canvas.PopClip();
            }
        }
    }
    canvas.PopClip();
}

void DrawThumbnail(ui::Context& ctx, const gfx::Rect& box, const std::string& path,
                   DownloadKind kind, const ui::Theme& theme) {
    gfx::Canvas& canvas = *ctx.canvas;
    const float radius = std::min(theme.radius, 8.0f);
    if (!path.empty()) {
        if (const gfx::Texture tex = ctx.textures ? ctx.textures->Get(path, 160) : gfx::Texture{}) {
            canvas.FillRect(box, theme.panel_strong, radius);
            const gfx::Rect fit = gfx::FitRect(tex.width, tex.height, box.Inset(2));
            canvas.DrawImage(fit, tex);
            return;
        }
    }
    canvas.FillRect(box, theme.panel_strong, radius);
    const char* glyph = kind == DownloadKind::Game ? "ROM"
                        : (kind == DownloadKind::ConsoleInstall || kind == DownloadKind::ConsoleUpdate) ? "SYS"
                                                                                                        : "PLG";
    ui::DrawTextIn(ctx, box, glyph, 11.0f, gfx::FONT_BOLD, theme.text_dim, ui::Align::Center);
}

std::string FindLocalGameId(const std::string& system, const std::string& title) {
    if (Svc().library == nullptr) {
        return {};
    }
    const std::string want_sys = ToLower(system);
    const std::string want_key = library::MatchKey(title);
    for (const library::Entry& entry : Svc().library->Entries()) {
        if (ToLower(entry.system) != want_sys) {
            continue;
        }
        if (EqualsNoCase(entry.name, title) ||
            (!want_key.empty() && library::MatchKey(entry.name) == want_key)) {
            return entry.id;
        }
    }
    return {};
}

class DownloadActivityCard final : public ui::Node {
public:
    DownloadActivityCard() {
        id = "downloads.activity";
        height = 128;
    }

protected:
    void DrawContent(ui::Context& ctx) override {
        gfx::Canvas& canvas = *ctx.canvas;
        const ui::Theme& theme = *ctx.theme;
        const LoadingPalette palette = ComputeLoadingPalette(theme);
        const DownloadsSnapshot snapshot = GetDownloadsSnapshot();
        const float card_radius = std::max(theme.radius, 12.0f);

        canvas.FillRect(rect, palette.card_fill, card_radius);
        canvas.StrokeRect(rect, palette.card_border, 1.5f, card_radius);

        const bool compact = rect.w < 620.0f;
        const float pad = 18.0f;
        const float stats_w = compact ? rect.w - pad * 2.0f : std::min(280.0f, rect.w * 0.36f);

        std::string headline = "Idle";
        if (snapshot.active) {
            if (snapshot.active->cancelling) {
                headline = "Stopping";
            } else if (snapshot.current_speed_bps > 0.0) {
                headline = FormatSpeed(snapshot.current_speed_bps);
            } else {
                headline = "Connecting";
            }
        } else if (snapshot.queue_paused && !snapshot.pending.empty()) {
            headline = "Paused";
        } else if (!snapshot.pending.empty()) {
            headline = "Queued";
        }

        const float speed_y = rect.y + 16.0f;
        ui::DrawTextIn(ctx, gfx::Rect{rect.x + pad, speed_y, stats_w, 16.0f}, "Current speed",
                       theme.text_small, gfx::FONT_REGULAR, palette.subtitle, ui::Align::Start);
        ui::DrawTextIn(ctx, gfx::Rect{rect.x + pad, speed_y + 18.0f, stats_w, 34.0f}, headline,
                       compact ? 24.0f : 28.0f, gfx::FONT_BOLD, palette.title, ui::Align::Start);

        const std::string peak_text = std::format("Peak {}", FormatSpeed(snapshot.peak_speed_bps));
        const std::string done_text = std::format("Session {}", SizeText(snapshot.total_session_bytes));
        ui::DrawTextIn(ctx, gfx::Rect{rect.x + pad, speed_y + 58.0f, stats_w, 18.0f},
                       peak_text + "  ·  " + done_text, theme.text_small, gfx::FONT_REGULAR,
                       palette.subtitle, ui::Align::Start);

        std::string tail_text;
        if (snapshot.remaining_bytes > 0) {
            tail_text = std::format("Remaining {}", SizeText(snapshot.remaining_bytes));
        }
        const std::string eta = FormatEta(snapshot.active_eta_seconds);
        if (!eta.empty()) {
            tail_text += tail_text.empty() ? ("ETA " + eta) : ("  ·  ETA " + eta);
        }
        if (tail_text.empty()) {
            tail_text = snapshot.pending.empty()
                            ? "No active transfers"
                            : std::format("{} item{} in queue", snapshot.pending.size(),
                                          snapshot.pending.size() == 1 ? "" : "s");
        }
        ui::DrawTextIn(ctx, gfx::Rect{rect.x + pad, speed_y + 78.0f, stats_w, 18.0f}, tail_text,
                       theme.text_small, gfx::FONT_REGULAR, palette.count_text, ui::Align::Start);

        if (compact) {
            return;
        }

        const float chart_x = rect.x + pad + stats_w + 20.0f;
        const float chart_w = rect.Right() - pad - chart_x;
        const float chart_y = rect.y + 20.0f;
        const float chart_h = rect.h - 40.0f;
        if (chart_w < 80.0f) {
            return;
        }
        const gfx::Rect chart{chart_x, chart_y, chart_w, chart_h};
        canvas.FillRect(chart, palette.bar_track, 8.0f);
        canvas.StrokeRect(chart, palette.bar_border.WithAlpha(0.55f), 1.0f, 8.0f);

        // Guide lines at 33% and 66%.
        canvas.FillRect(gfx::Rect{chart.x + 1, chart.y + chart.h * 0.33f, chart.w - 2, 1.0f},
                        palette.bar_border.WithAlpha(0.28f));
        canvas.FillRect(gfx::Rect{chart.x + 1, chart.y + chart.h * 0.66f, chart.w - 2, 1.0f},
                        palette.bar_border.WithAlpha(0.28f));

        const double scale = std::max(snapshot.peak_speed_bps, 1024.0 * 1024.0);
        const std::size_t count = snapshot.speed_history.size();
        const float inner_x = chart.x + 6.0f;
        const float inner_w = chart.w - 12.0f;
        const float inner_bottom = chart.Bottom() - 6.0f;
        const float inner_h = chart.h - 12.0f;
        const float slot = inner_w / static_cast<float>(count);
        const float bar_w = std::max(2.0f, slot - 2.0f);

        for (std::size_t i = 0; i < count; ++i) {
            const double val = snapshot.speed_history[i];
            if (val <= 1.0) {
                continue;
            }
            const float norm = static_cast<float>(std::clamp(val / scale, 0.03, 1.0));
            const float bh = inner_h * norm;
            const float bx = inner_x + static_cast<float>(i) * slot;
            const gfx::Rect bar{bx, inner_bottom - bh, bar_w, bh};
            canvas.FillRect(bar, palette.bar_fill.WithAlpha(0.86f), 2.0f);
            if (bh >= 4.0f) {
                canvas.FillRect(gfx::Rect{bar.x, bar.y, bar.w, 2.0f}, palette.bar_tip, 1.0f);
            }
        }
    }
};

class ActiveDownloadCard final : public ui::Node {
public:
    explicit ActiveDownloadCard(DownloadRecord initial) : item_(std::move(initial)) {
        id = "downloads.active_card";
        axis = ui::Axis::Row;
        align = ui::Align::Center;
        gap = 12;
        SetPadding(16, 14);
        height = 116;

        auto* spacer = Emplace<ui::Node>();
        spacer->grow = 1;
        spacer->width = 0;
        spacer->height = 1;

        pause_btn_ = Emplace<ui::Button>("Pause", [uid = item_.uid] { PauseDownload(uid); });
        pause_btn_->id = "downloads.active.pause";
        pause_btn_->height = 38;
        pause_btn_->SetPadding(16, 0);

        cancel_btn_ = Emplace<ui::Button>("Cancel", [uid = item_.uid] { CancelDownload(uid); });
        cancel_btn_->id = "downloads.active.cancel";
        cancel_btn_->height = 38;
        cancel_btn_->SetPadding(16, 0);
    }

protected:
    void OnTick(ui::Context& ctx) override {
        const DownloadsSnapshot snapshot = GetDownloadsSnapshot();
        if (snapshot.active) {
            item_ = *snapshot.active;
        }
        LoadingProgressInput input;
        input.active = true;
        input.stage = "dl:" + item_.key;
        input.progress = static_cast<double>(item_.progress);
        input.indeterminate = item_.progress < 0.0f;
        input.cancelling = item_.cancelling;
        anim_.Update(input, ctx.dt);
        if (pause_btn_) {
            pause_btn_->visible = !item_.cancelling;
        }
        if (cancel_btn_) {
            cancel_btn_->text = item_.cancelling ? "Stopping" : "Cancel";
        }
    }

    void DrawContent(ui::Context& ctx) override {
        gfx::Canvas& canvas = *ctx.canvas;
        const ui::Theme& theme = *ctx.theme;
        const LoadingPalette palette = ComputeLoadingPalette(theme);
        const float card_radius = std::max(theme.radius, 12.0f);

        canvas.FillRect(rect, palette.card_fill, card_radius);
        canvas.StrokeRect(rect, palette.card_border, 1.5f, card_radius);

        const float thumb_w = 56.0f;
        const float thumb_h = 74.0f;
        const gfx::Rect thumb{rect.x + pad_left, rect.y + (rect.h - thumb_h) * 0.5f, thumb_w, thumb_h};
        DrawThumbnail(ctx, thumb, item_.cover_path, item_.kind, theme);

        const float left_x = thumb.Right() + 14.0f;
        float right_limit = rect.Right() - pad_right;
        if (pause_btn_ && pause_btn_->visible && pause_btn_->rect.w > 0.0f) {
            right_limit = pause_btn_->rect.x - 16.0f;
        } else if (cancel_btn_ && cancel_btn_->visible && cancel_btn_->rect.w > 0.0f) {
            right_limit = cancel_btn_->rect.x - 16.0f;
        }
        const float content_w = std::max(120.0f, right_limit - left_x);

        ui::DrawTextIn(ctx, gfx::Rect{left_x, rect.y + 18.0f, content_w, 22.0f}, item_.title,
                       theme.text_body + 1.0f, gfx::FONT_BOLD, palette.title, ui::Align::Start);

        std::string meta = item_.subtitle;
        if (!item_.source.empty()) {
            meta += meta.empty() ? item_.source : ("  ·  " + item_.source);
        }
        ui::DrawTextIn(ctx, gfx::Rect{left_x, rect.y + 42.0f, content_w * 0.5f, 18.0f}, meta,
                       theme.text_small, gfx::FONT_REGULAR, palette.subtitle, ui::Align::Start);

        std::string stats;
        if (item_.cancelling) {
            stats = "Stopping";
        } else if (item_.progress >= 0.0f) {
            const int pct = std::clamp(static_cast<int>(std::lround(item_.progress * 100.0f)), 0, 100);
            stats = std::format("{}%", pct);
            if (item_.bytes_total > 0) {
                stats += std::format("  ·  {} / {}", SizeText(item_.bytes_done), SizeText(item_.bytes_total));
            }
            if (item_.speed_bps > 0.0) {
                stats += "  ·  " + FormatSpeed(item_.speed_bps);
            }
        } else if (!item_.status_text.empty()) {
            stats = item_.status_text;
        } else {
            stats = "Starting";
        }
        ui::DrawTextIn(ctx, gfx::Rect{left_x + content_w * 0.35f, rect.y + 42.0f, content_w * 0.65f, 18.0f},
                       stats, theme.text_small, gfx::FONT_BOLD, palette.count_text, ui::Align::End);

        DrawShimmerBar(canvas, gfx::Rect{left_x, rect.y + 72.0f, content_w, 12.0f}, anim_, palette);
    }

private:
    DownloadRecord item_;
    LoadingProgressAnim anim_;
    ui::Button* pause_btn_ = nullptr;
    ui::Button* cancel_btn_ = nullptr;
};

class DownloadQueueRow final : public ui::Node {
public:
    DownloadQueueRow(const DownloadRecord& item, std::size_t index, bool is_compact)
        : title_(item.title), cover_path_(item.cover_path), kind_(item.kind) {
        id = std::format("downloads.item.{}", item.uid);
        axis = ui::Axis::Row;
        align = ui::Align::Center;
        gap = 8;
        SetPadding(14, 10);
        height = is_compact ? 86.0f : 74.0f;

        if (item.state == DownloadState::Paused) {
            meta_ = "Paused";
        } else {
            meta_ = std::format("#{}", index + 1);
        }
        if (!item.subtitle.empty()) {
            meta_ += "  ·  " + item.subtitle;
        }
        if (item.bytes_total > 0) {
            meta_ += "  ·  " + SizeText(item.bytes_total);
        }
        if (!item.source.empty()) {
            meta_ += "  ·  " + item.source;
        }

        auto* spacer = Emplace<ui::Node>();
        spacer->grow = 1;
        spacer->width = 0;
        spacer->height = 1;

        auto* now_btn = Emplace<ui::Button>("Download now", [uid = item.uid] { DownloadNow(uid); });
        now_btn->id = std::format("downloads.now.{}", item.uid);
        now_btn->height = 36;
        now_btn->SetPadding(12, 0);
        first_btn_ = now_btn;

        if (item.state == DownloadState::Paused) {
            auto* resume_btn = Emplace<ui::Button>("Resume", [uid = item.uid] { ResumeDownload(uid); });
            resume_btn->id = std::format("downloads.resume.{}", item.uid);
            resume_btn->height = 36;
            resume_btn->SetPadding(12, 0);
        } else {
            auto* pause_btn = Emplace<ui::Button>("Pause", [uid = item.uid] { PauseDownload(uid); });
            pause_btn->id = std::format("downloads.pause.{}", item.uid);
            pause_btn->height = 36;
            pause_btn->SetPadding(12, 0);
        }

        if (index > 0 && !is_compact) {
            auto* up_btn = Emplace<ui::Button>("Up", [uid = item.uid] { MoveDownloadUp(uid); });
            up_btn->id = std::format("downloads.up.{}", item.uid);
            up_btn->height = 36;
            up_btn->SetPadding(10, 0);
        }

        auto* rm_btn = Emplace<ui::Button>("Remove", [uid = item.uid] { CancelDownload(uid); });
        rm_btn->id = std::format("downloads.remove.{}", item.uid);
        rm_btn->height = 36;
        rm_btn->SetPadding(12, 0);
    }

protected:
    void DrawContent(ui::Context& ctx) override {
        const ui::Theme& theme = *ctx.theme;
        ctx.canvas->FillRect(rect, theme.panel, theme.radius);
        const gfx::Rect thumb{rect.x + pad_left, rect.y + (rect.h - 52.0f) * 0.5f, 40.0f, 52.0f};
        DrawThumbnail(ctx, thumb, cover_path_, kind_, theme);
        const float left_x = thumb.Right() + 12.0f;
        const float right_limit = first_btn_ && first_btn_->rect.w > 0.0f ? (first_btn_->rect.x - 14.0f)
                                                                           : (rect.Right() - pad_right);
        const float w = std::max(80.0f, right_limit - left_x);
        ui::DrawTextIn(ctx, gfx::Rect{left_x, rect.y + 14.0f, w, 22.0f}, title_, theme.text_body,
                       gfx::FONT_BOLD, theme.fg, ui::Align::Start);
        ui::DrawTextIn(ctx, gfx::Rect{left_x, rect.y + 38.0f, w, 18.0f}, meta_, theme.text_small,
                       gfx::FONT_REGULAR, theme.text_dim, ui::Align::Start);
    }

private:
    std::string title_;
    std::string meta_;
    std::string cover_path_;
    DownloadKind kind_;
    ui::Node* first_btn_ = nullptr;
};

class UpdateRow final : public ui::Node {
public:
    explicit UpdateRow(const PendingUpdate& update)
        : title_(update.name),
          icon_path_(update.icon_path),
          kind_(update.is_console ? DownloadKind::ConsoleUpdate : DownloadKind::PluginUpdate) {
        id = "downloads.update." + update.id;
        axis = ui::Axis::Row;
        align = ui::Align::Center;
        gap = 8;
        SetPadding(14, 10);
        height = 70.0f;

        meta_ = update.subtitle;
        if (!update.source.empty()) {
            meta_ += meta_.empty() ? update.source : ("  ·  " + update.source);
        }
        if (update.needs_consent) {
            meta_ += "  ·  Needs permission review";
        }

        auto* spacer = Emplace<ui::Node>();
        spacer->grow = 1;
        spacer->width = 0;
        spacer->height = 1;

        const char* btn_label = update.needs_consent ? "Review" : "Update";
        auto* btn = Emplace<ui::Button>(btn_label, [update] {
            if (update.is_console) {
                EnqueueConsoleDownload(update.id, update.name, "updated", true);
            } else if (update.needs_consent) {
                Svc().stage->Push("plugin.consent", {{"id", update.id}});
            } else {
                EnqueuePluginDownload(update.id, false, true);
            }
        });
        btn->id = "downloads.update_btn." + update.id;
        btn->height = 36;
        btn->SetPadding(14, 0);
        action_btn_ = btn;
    }

protected:
    void DrawContent(ui::Context& ctx) override {
        const ui::Theme& theme = *ctx.theme;
        ctx.canvas->FillRect(rect, theme.panel, theme.radius);
        const gfx::Rect thumb{rect.x + pad_left, rect.y + (rect.h - 46.0f) * 0.5f, 40.0f, 46.0f};
        DrawThumbnail(ctx, thumb, icon_path_, kind_, theme);
        const float left_x = thumb.Right() + 12.0f;
        const float right_limit = action_btn_ && action_btn_->rect.w > 0.0f ? (action_btn_->rect.x - 14.0f)
                                                                             : (rect.Right() - pad_right);
        const float w = std::max(80.0f, right_limit - left_x);
        ui::DrawTextIn(ctx, gfx::Rect{left_x, rect.y + 13.0f, w, 22.0f}, title_, theme.text_body,
                       gfx::FONT_BOLD, theme.fg, ui::Align::Start);
        ui::DrawTextIn(ctx, gfx::Rect{left_x, rect.y + 37.0f, w, 18.0f}, meta_, theme.text_small,
                       gfx::FONT_REGULAR, theme.text_dim, ui::Align::Start);
    }

private:
    std::string title_;
    std::string meta_;
    std::string icon_path_;
    DownloadKind kind_;
    ui::Node* action_btn_ = nullptr;
};

class HistoryRow final : public ui::Node {
public:
    explicit HistoryRow(const DownloadRecord& item)
        : title_(item.title), cover_path_(item.cover_path), kind_(item.kind) {
        id = std::format("downloads.history.{}", item.uid);
        axis = ui::Axis::Row;
        align = ui::Align::Center;
        gap = 8;
        SetPadding(14, 10);
        height = 70.0f;

        if (item.state == DownloadState::Failed) {
            meta_ = "Failed";
            if (!item.error.empty()) {
                meta_ += "  ·  " + item.error;
            }
        } else {
            meta_ = item.status_text.empty() ? "Completed" : item.status_text;
            if (item.bytes_total > 0) {
                meta_ += "  ·  " + SizeText(item.bytes_total);
            }
            if (!item.source.empty()) {
                meta_ += "  ·  " + item.source;
            }
        }

        auto* spacer = Emplace<ui::Node>();
        spacer->grow = 1;
        spacer->width = 0;
        spacer->height = 1;

        if (item.state == DownloadState::Failed) {
            auto* retry_btn = Emplace<ui::Button>("Retry", [uid = item.uid] { RetryDownload(uid); });
            retry_btn->id = std::format("downloads.retry.{}", item.uid);
            retry_btn->height = 36;
            retry_btn->SetPadding(12, 0);
            first_btn_ = retry_btn;
        } else if (item.kind == DownloadKind::Game) {
            auto* open_btn = Emplace<ui::Button>("Open", [sys = item.system, title = item.title] {
                const std::string game_id = FindLocalGameId(sys, title);
                if (!game_id.empty()) {
                    Svc().stage->Push("details", {{"id", game_id}});
                } else {
                    Svc().stage->PopToRoot();
                    Svc().stage->Replace("library");
                }
            });
            open_btn->id = std::format("downloads.open.{}", item.uid);
            open_btn->height = 36;
            open_btn->SetPadding(12, 0);
            first_btn_ = open_btn;
        } else if (item.kind == DownloadKind::ConsoleInstall || item.kind == DownloadKind::ConsoleUpdate) {
            auto* open_btn = Emplace<ui::Button>(
                "Open", [sys = item.system] { Svc().stage->Push("console", {{"system", sys}}); });
            open_btn->id = std::format("downloads.open.{}", item.uid);
            open_btn->height = 36;
            open_btn->SetPadding(12, 0);
            first_btn_ = open_btn;
        } else if (!item.plugin_id.empty()) {
            auto* open_btn = Emplace<ui::Button>(
                "Open", [pid = item.plugin_id] { Svc().stage->Push("plugin.manage", {{"id", pid}}); });
            open_btn->id = std::format("downloads.open.{}", item.uid);
            open_btn->height = 36;
            open_btn->SetPadding(12, 0);
            first_btn_ = open_btn;
        }

        auto* rm_btn = Emplace<ui::Button>("Remove", [uid = item.uid] { CancelDownload(uid); });
        rm_btn->id = std::format("downloads.clear.{}", item.uid);
        rm_btn->height = 36;
        rm_btn->SetPadding(12, 0);
        if (!first_btn_) {
            first_btn_ = rm_btn;
        }
    }

protected:
    void DrawContent(ui::Context& ctx) override {
        const ui::Theme& theme = *ctx.theme;
        ctx.canvas->FillRect(rect, theme.panel, theme.radius);
        const gfx::Rect thumb{rect.x + pad_left, rect.y + (rect.h - 46.0f) * 0.5f, 40.0f, 46.0f};
        DrawThumbnail(ctx, thumb, cover_path_, kind_, theme);
        const float left_x = thumb.Right() + 12.0f;
        const float right_limit = first_btn_ && first_btn_->rect.w > 0.0f ? (first_btn_->rect.x - 14.0f)
                                                                           : (rect.Right() - pad_right);
        const float w = std::max(80.0f, right_limit - left_x);
        ui::DrawTextIn(ctx, gfx::Rect{left_x, rect.y + 13.0f, w, 22.0f}, title_, theme.text_body,
                       gfx::FONT_BOLD, theme.fg, ui::Align::Start);
        ui::DrawTextIn(ctx, gfx::Rect{left_x, rect.y + 37.0f, w, 18.0f}, meta_, theme.text_small,
                       gfx::FONT_REGULAR, theme.text_dim, ui::Align::Start);
    }

private:
    std::string title_;
    std::string meta_;
    std::string cover_path_;
    DownloadKind kind_;
    ui::Node* first_btn_ = nullptr;
};

class DownloadsScreen final : public ui::Page {
public:
    void Build() override {
        Services& svc = Svc();
        downloads_rev_ = DownloadsRevision();
        plugins_rev_ = svc.plugins ? svc.plugins->Revision() : 0;
        feature_rev_ = FeatureHostSvc() ? FeatureHostSvc()->Revision() : 0;
        checking_ = IsCheckingUpdates();
        width_ = PageWidth();

        ui::Node* content = BuildRailFrame(*this, "Downloads");
        content->pad_right = svc.theme->margin;
        const bool is_compact = width_ < 700.0f;

        ui::Node* list = content->Add(ui::MakeList(10));
        list->id = "downloads.list";
        list->pad_bottom = 28;

        const DownloadsSnapshot snap = GetDownloadsSnapshot();
        std::vector<PendingUpdate> updates;
        for (PendingUpdate& u : ListPendingUpdates()) {
            if (!u.queued_or_active) {
                updates.push_back(std::move(u));
            }
        }

        list->Emplace<DownloadActivityCard>();

        ui::Node* toolbar = list->Add(ui::MakeShelf(8));
        toolbar->id = "downloads.toolbar";
        toolbar->SetPadding(2, 2);
        if (snap.active || !snap.pending.empty()) {
            if (snap.queue_paused) {
                auto* btn = toolbar->Emplace<ui::Button>("Resume all", ResumeAllDownloads);
                btn->id = "downloads.resume_all";
                btn->height = 38;
                btn->SetPadding(14, 0);
            } else {
                auto* btn = toolbar->Emplace<ui::Button>("Pause all", PauseAllDownloads);
                btn->id = "downloads.pause_all";
                btn->height = 38;
                btn->SetPadding(14, 0);
            }
        }
        if (!updates.empty()) {
            auto* update_all = toolbar->Emplace<ui::Button>(
                std::format("Update all ({})", updates.size()), [] { QueueAllUpdates(); });
            update_all->id = "downloads.update_all";
            update_all->height = 38;
            update_all->SetPadding(14, 0);
        }
        auto* check_btn = toolbar->Emplace<ui::Button>(checking_ ? "Checking" : "Check for updates",
                                                       [] { CheckForUpdates(); });
        check_btn->id = "downloads.check_updates";
        check_btn->height = 38;
        check_btn->SetPadding(14, 0);
        if (!snap.history.empty()) {
            auto* clear_btn = toolbar->Emplace<ui::Button>("Clear completed", ClearDownloadHistory);
            clear_btn->id = "downloads.clear_history";
            clear_btn->height = 38;
            clear_btn->SetPadding(14, 0);
        }

        if (snap.active) {
            AddHeading(list, "Currently downloading");
            list->Emplace<ActiveDownloadCard>(*snap.active);
        }

        if (!snap.pending.empty()) {
            AddHeading(list, std::format("Up next ({})", snap.pending.size()));
            for (std::size_t i = 0; i < snap.pending.size(); ++i) {
                list->Emplace<DownloadQueueRow>(snap.pending[i], i, is_compact);
            }
        }

        if (!updates.empty()) {
            AddHeading(list, std::format("Updates available ({})", updates.size()));
            for (const PendingUpdate& u : updates) {
                list->Emplace<UpdateRow>(u);
            }
        }

        if (!snap.history.empty()) {
            AddHeading(list, "Completed");
            for (const DownloadRecord& h : snap.history) {
                list->Emplace<HistoryRow>(h);
            }
        }

        if (!snap.active && snap.pending.empty() && updates.empty() && snap.history.empty()) {
            ui::Node* empty = list->Add(ui::MakeBox(ui::Axis::Column, 10));
            empty->id = "downloads.empty";
            empty->background = svc.theme->panel;
            empty->SetPadding(24, 24);
            empty->Emplace<ui::Label>("No downloads right now", svc.theme->text_body + 2.0f,
                                      gfx::FONT_BOLD);
            auto* hint = empty->Emplace<ui::Label>(
                "Add games to the queue from Library, or check for console and plugin updates.");
            hint->tone = ui::Tone::Dim;
            ui::Node* actions = empty->Add(ui::MakeBox(ui::Axis::Row, 10));
            actions->pad_top = 6;
            auto* lib_btn = actions->Emplace<ui::Button>("Browse Library", [] {
                Svc().stage->PopToRoot();
                Svc().stage->Replace("library");
            });
            lib_btn->id = "downloads.browse_library";
            lib_btn->height = 38;
            lib_btn->SetPadding(16, 0);
        }
    }

    void Update(ui::Context&) override {
        const std::uint64_t now_dl = DownloadsRevision();
        const std::uint64_t now_plugins = Svc().plugins ? Svc().plugins->Revision() : 0;
        const std::uint64_t now_feature = FeatureHostSvc() ? FeatureHostSvc()->Revision() : 0;
        const bool now_checking = IsCheckingUpdates();
        if (now_dl != downloads_rev_ || now_plugins != plugins_rev_ || now_feature != feature_rev_ ||
            now_checking != checking_ || PageWidth() != width_) {
            Rebuild();
        }
    }

    std::vector<ui::Hint> Hints() const override {
        return {{input::Nav::Confirm, "Select"},
                {input::Nav::Option, "Check updates"},
                {input::Nav::Back, "Back"}};
    }

    bool OnNav(input::Nav nav) override {
        if (nav == input::Nav::Option) {
            if (GetDownloadsOverview().updates_available > 0) {
                QueueAllUpdates();
            } else {
                CheckForUpdates();
            }
            return true;
        }
        if (nav != input::Nav::Back) {
            return false;
        }
        if (GetStage().Depth() > 1) {
            GetStage().Pop();
        } else {
            GetStage().Replace("home");
        }
        return true;
    }

private:
    static void AddHeading(ui::Node* list, const std::string& text) {
        auto heading = ui::MakeHeading(text);
        heading->size = 18;
        heading->tone = ui::Tone::Dim;
        heading->pad_top = 6;
        list->Add(std::move(heading));
    }

    std::uint64_t downloads_rev_ = 0;
    std::uint64_t plugins_rev_ = 0;
    std::uint64_t feature_rev_ = 0;
    bool checking_ = false;
    float width_ = 0.0f;
};

} // namespace

DEN_REGISTER_SCREEN("downloads", DownloadsScreen);
DEN_REGISTER_RAIL(70, "Downloads", "downloads");

} // namespace den::app
