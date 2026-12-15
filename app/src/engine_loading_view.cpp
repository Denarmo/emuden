// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "den/app/engine_loading_view.h"

#include <algorithm>
#include <array>
#include <cmath>

#include "den/base/files.h"
#include "den/platform/pal.h"
#include "den/ui/selection.h"
#include "den/ui/translate.h"
#include "den/ui/widgets.h"

namespace den::app {

namespace {

constexpr float PI = 3.14159265f;
constexpr float BACK_CONFIRM_WINDOW_S = 4.0f;
constexpr float CONFIRM_GRACE_S = 0.6f;

constexpr std::array<const char*, 4> STEP_LABELS = {
    "Game",
    "Shaders",
    "Pipelines",
    "Ready",
};

void DrawBrandLockup(ui::Context& ctx, float cx, float top, float mark_size, const LoadingPalette& palette,
                     float glint_phase) {
    gfx::Canvas& canvas = *ctx.canvas;
    gfx::Text& text = ctx.Text();
    const float word_size = std::clamp(mark_size * 0.68f, 20.0f, 34.0f);
    const float emu_w = text.Measure("Emu", word_size, gfx::FONT_REGULAR);
    const float den_w = text.Measure("DEN", word_size, gfx::FONT_BOLD);
    const float gap = std::max(8.0f, mark_size * 0.24f);
    const float total_w = mark_size + gap + emu_w + den_w;
    const float left = cx - total_w * 0.5f;

    const gfx::Rect mark_rect{left, top, mark_size, mark_size};
    static const std::string mark_path = PathToUtf8(pal::AssetsDir() / "branding" / "mark-white.png");
    if (const gfx::Texture texture = ctx.textures ? ctx.textures->Get(mark_path, 128) : gfx::Texture{}) {
        canvas.DrawImage(mark_rect, texture, palette.title);
    } else {
        canvas.FillRect(mark_rect, palette.title, mark_size * 0.22f);
    }
    if (glint_phase >= 0.0f && glint_phase < 1.0f) {
        canvas.PushClip(mark_rect);
        const float band = mark_size * 0.24f;
        const float x = mark_rect.x - band + glint_phase * (mark_rect.w + band * 2.0f);
        canvas.FillRect(gfx::Rect{x, mark_rect.y, band, mark_rect.h},
                        palette.bar_shimmer.WithAlpha(0.55f * std::sin(PI * glint_phase)), band * 0.5f);
        canvas.PopClip();
    }

    const gfx::FontMetrics metrics = text.Metrics(word_size, gfx::FONT_BOLD);
    const float text_y = top + (mark_size - metrics.line_height) * 0.5f;
    const float word_x = mark_rect.Right() + gap;
    canvas.DrawText("Emu", word_x, text_y, word_size, palette.title.WithAlpha(0.84f), gfx::FONT_REGULAR);
    canvas.DrawText("DEN", word_x + emu_w, text_y, word_size, palette.title, gfx::FONT_BOLD);
}

void DrawStepper(ui::Context& ctx, const gfx::Rect& area, int current_step, const LoadingPalette& palette,
                 float elapsed) {
    gfx::Canvas& canvas = *ctx.canvas;
    const ui::Theme& theme = *ctx.theme;
    const float font_size = std::max(12.0f, theme.text_small - 1.0f);
    const std::size_t count = STEP_LABELS.size();
    const float slot_w = area.w / static_cast<float>(count);
    const float dot_y = area.y + 8.0f;

    // Connecting track between dots.
    if (count > 1) {
        const float x0 = area.x + slot_w * 0.5f;
        const float x1 = area.Right() - slot_w * 0.5f;
        canvas.FillRect(gfx::Rect{x0, dot_y - 1.0f, x1 - x0, 2.0f}, palette.trim, 1.0f);
        if (current_step > 0) {
            const float done_w = (x1 - x0) * (static_cast<float>(std::min<int>(current_step, static_cast<int>(count) - 1)) /
                                              static_cast<float>(count - 1));
            canvas.FillRect(gfx::Rect{x0, dot_y - 1.0f, done_w, 2.0f}, palette.step_done, 1.0f);
        }
    }

    const float pulse = 0.5f + 0.5f * std::sin(elapsed * 4.2f);
    for (std::size_t i = 0; i < count; ++i) {
        const int idx = static_cast<int>(i);
        const float cx = area.x + slot_w * (static_cast<float>(i) + 0.5f);
        const bool active = idx == current_step;
        const bool done = current_step > idx;
        const float r = active ? 5.5f : (done ? 4.5f : 3.5f);

        if (active) {
            const float halo_r = r + 3.0f + pulse * 2.5f;
            canvas.FillRect(gfx::Rect{cx - halo_r, dot_y - halo_r, halo_r * 2.0f, halo_r * 2.0f},
                            palette.step_active.WithAlpha(0.16f + 0.10f * (1.0f - pulse)), halo_r);
        }
        const gfx::Color dot_color = active ? palette.step_active : (done ? palette.step_done : palette.step_pending);
        canvas.FillRect(gfx::Rect{cx - r, dot_y - r, r * 2.0f, r * 2.0f}, dot_color, r);

        const gfx::Rect label_rect{area.x + slot_w * static_cast<float>(i), dot_y + 10.0f, slot_w, 18.0f};
        ui::DrawTextIn(ctx, label_rect, ui::Translate(STEP_LABELS[i]), font_size,
                       active ? gfx::FONT_BOLD : gfx::FONT_REGULAR,
                       active ? palette.step_active : (done ? palette.step_done : palette.step_pending),
                       ui::Align::Center);
    }
}

void DrawProgressBar(gfx::Canvas& canvas, const gfx::Rect& track, const LoadingProgressAnim& anim,
                     const LoadingPalette& palette) {
    const float radius = track.h * 0.5f;
    canvas.FillRect(track, palette.bar_track, radius);
    canvas.StrokeRect(track, palette.bar_border, 1.0f, radius);

    canvas.PushClip(track);
    if (anim.Indeterminate()) {
        const BarSpan span = ComputeIndeterminateSweep(anim.SweepPhase());
        const float x = track.x + span.start * track.w;
        const float w = std::max(track.h, (span.end - span.start) * track.w);
        if (span.alpha > 0.01f) {
            const gfx::Rect pill{x, track.y, w, track.h};
            canvas.FillRect(pill, palette.bar_fill.WithAlpha(0.88f * span.alpha), radius);
            const float highlight_w = std::min(w * 0.45f, 56.0f);
            canvas.FillRect(gfx::Rect{pill.Right() - highlight_w, pill.y, highlight_w, pill.h},
                            palette.bar_shimmer.WithAlpha(0.75f * span.alpha), radius);
        }
    } else {
        const float frac = std::clamp(anim.DisplayProgress(), 0.0f, 1.0f);
        const float fill_w = frac > 0.001f ? std::max(track.h, track.w * frac) : 0.0f;
        if (fill_w > 0.0f) {
            const gfx::Rect fill{track.x, track.y, std::min(fill_w, track.w), track.h};
            canvas.FillRect(fill, palette.bar_fill, radius);

            // Animated shimmer ribbon clipped inside the filled portion.
            const BarSpan shimmer = ComputeShimmerBand(anim.ShimmerPhase());
            if (shimmer.alpha > 0.01f && fill.w > track.h * 1.2f) {
                canvas.PushClip(fill);
                const float sx = fill.x + shimmer.start * fill.w;
                const float sw = std::max(18.0f, (shimmer.end - shimmer.start) * fill.w);
                canvas.FillRect(gfx::Rect{sx, fill.y, sw, fill.h},
                                palette.bar_shimmer.WithAlpha(shimmer.alpha), radius);
                // Leading-edge tip highlight while still progressing.
                if (frac < 0.995f) {
                    const float tip_w = std::min(16.0f, fill.w * 0.35f);
                    canvas.FillRect(gfx::Rect{fill.Right() - tip_w, fill.y, tip_w, fill.h},
                                    palette.bar_tip, radius);
                }
                canvas.PopClip();
            }
        }
    }
    canvas.PopClip();
}

} // namespace

void EngineLoadingView::Reset(EngineLoadingInfo info) {
    info_ = std::move(info);
    anim_.Reset();
    cancel_rect_ = {};
    cancel_focused_ = true;
    cancel_pressed_ = false;
    back_armed_ = false;
    back_arm_timer_ = 0.0f;
}

void EngineLoadingView::Update(const engine::LoadingState& state, bool cancelling, float dt) {
    LoadingProgressInput input;
    input.active = state.active;
    input.stage = state.stage;
    input.text = state.text;
    input.progress = state.progress;
    input.done = state.done;
    input.total = state.total;
    input.indeterminate = state.indeterminate;
    input.finished = state.finished;
    input.cancelling = cancelling;
    anim_.Update(input, dt);

    if (back_armed_) {
        back_arm_timer_ -= std::max(0.0f, dt);
        if (back_arm_timer_ <= 0.0f) {
            back_armed_ = false;
            back_arm_timer_ = 0.0f;
        }
    }
}

LoadingAction EngineLoadingView::HandleEvent(const input::Event& event, float canvas_scale) {
    if (anim_.Cancelling()) {
        return LoadingAction::None;
    }
    using Type = input::Event::Type;
    if (event.type == Type::Nav && !event.repeat) {
        if (event.nav == input::Nav::Confirm && cancel_focused_) {
            if (!back_armed_ && anim_.Elapsed() < CONFIRM_GRACE_S) {
                return LoadingAction::None;
            }
            return LoadingAction::CancelRequested;
        }
        if (event.nav == input::Nav::Back) {
            if (back_armed_) {
                back_armed_ = false;
                return LoadingAction::CancelRequested;
            }
            // First Back press arms cancellation instead of immediately killing a long precompile.
            cancel_focused_ = true;
            back_armed_ = true;
            back_arm_timer_ = BACK_CONFIRM_WINDOW_S;
            return LoadingAction::None;
        }
        if (event.nav == input::Nav::Up || event.nav == input::Nav::Down ||
            event.nav == input::Nav::Left || event.nav == input::Nav::Right) {
            cancel_focused_ = true;
        }
        return LoadingAction::None;
    }
    const bool down = event.type == Type::PointerDown || event.type == Type::FingerDown;
    const bool move = event.type == Type::PointerMove || event.type == Type::FingerMove;
    const bool up = event.type == Type::PointerUp || event.type == Type::FingerUp;
    if ((down || move || up) && canvas_scale > 0.0f && cancel_rect_.w > 0.0f) {
        const float x = event.x / canvas_scale;
        const float y = event.y / canvas_scale;
        const bool hit = cancel_rect_.Inset(-8.0f).Contains(x, y);
        if (down) {
            cancel_pressed_ = hit;
            if (hit) {
                cancel_focused_ = true;
            }
        } else if (move && cancel_pressed_) {
            cancel_pressed_ = hit;
        } else if (up) {
            const bool activate = cancel_pressed_ && hit;
            cancel_pressed_ = false;
            if (activate) {
                return LoadingAction::CancelRequested;
            }
        }
    }
    return LoadingAction::None;
}

void EngineLoadingView::Draw(ui::Context& ctx, const gfx::Rect& area, const gfx::Rect& safe_area) {
    gfx::Canvas& canvas = *ctx.canvas;
    const ui::Theme& theme = *ctx.theme;
    const LoadingPalette palette = ComputeLoadingPalette(theme);

    // Full-screen themed backdrop so every platform (including Android translucent overlay) looks cohesive.
    canvas.FillRect(area, palette.page);

    const float breath = 0.5f + 0.5f * std::sin(anim_.Elapsed() * 1.4f);
    const float aura_w = std::min(safe_area.w * 0.78f, 760.0f) + breath * 22.0f;
    const float aura_h = std::min(safe_area.h * 0.58f, 380.0f) + breath * 14.0f;
    canvas.FillRect(gfx::Rect{safe_area.CenterX() - aura_w * 0.5f, safe_area.CenterY() - aura_h * 0.5f,
                              aura_w, aura_h},
                    palette.aura, aura_h * 0.35f);

    // Subtle horizontal brand trim lines near the top and bottom of the safe area.
    const float trim_margin = std::clamp(safe_area.w * 0.06f, 24.0f, 64.0f);
    canvas.FillRect(gfx::Rect{safe_area.x + trim_margin, safe_area.y + 16.0f,
                              std::max(40.0f, safe_area.w - trim_margin * 2.0f), 1.5f},
                    palette.trim, 1.0f);
    canvas.FillRect(gfx::Rect{safe_area.x + trim_margin, safe_area.Bottom() - 18.0f,
                              std::max(40.0f, safe_area.w - trim_margin * 2.0f), 1.5f},
                    palette.trim, 1.0f);

    const bool compact = safe_area.w < 620.0f || safe_area.h < 500.0f;
    const float card_w = std::min(safe_area.w - (compact ? 32.0f : 80.0f), 680.0f);
    const float pad = compact ? 20.0f : 28.0f;
    const float mark_size = compact ? 32.0f : 40.0f;
    const float cover_side = compact ? 76.0f : 96.0f;
    const bool show_stepper = anim_.ShowStepper() && !anim_.Cancelling();

    // Estimate card height cleanly so the whole composition sits balanced around vertical center.
    const float header_h = cover_side;
    const float meta_h = theme.text_body + 10.0f;
    const float bar_h = 12.0f;
    const float stepper_h = show_stepper ? 40.0f : 0.0f;
    const float card_h = pad + header_h + (compact ? 18.0f : 24.0f) + meta_h + 10.0f + bar_h +
                         (show_stepper ? 18.0f + stepper_h : 0.0f) + pad;

    const float brand_gap = compact ? 16.0f : 24.0f;
    const float button_h = 44.0f;
    const float button_gap = compact ? 16.0f : 22.0f;
    const float hint_h = ctx.show_hints ? 22.0f : 0.0f;
    const float total_h = mark_size + brand_gap + card_h + button_gap + button_h + (hint_h > 0 ? 10.0f + hint_h : 0.0f);
    const float top = std::max(safe_area.y + 24.0f, safe_area.CenterY() - total_h * 0.5f);

    // 1. EmuDEN brand lockup (authentic mark + EmuDEN wordmark with periodic glint).
    DrawBrandLockup(ctx, safe_area.CenterX(), top, mark_size, palette, anim_.MarkGlintPhase());

    // 2. Elevated loading card.
    const gfx::Rect card{safe_area.CenterX() - card_w * 0.5f, top + mark_size + brand_gap, card_w, card_h};
    const float card_radius = std::max(theme.radius, 18.0f);
    canvas.FillRect(card, palette.card_fill, card_radius);
    canvas.StrokeRect(card, palette.card_border, 1.5f, card_radius);

    // 3. Game identity row: cover art (or themed monogram) + console pill + game title + engine badge.
    const gfx::Rect cover_rect{card.x + pad, card.y + pad, cover_side, cover_side};
    const float cover_radius = theme.radius;
    const gfx::Texture cover_tex =
        ctx.textures && !info_.cover_path.empty() ? ctx.textures->Get(info_.cover_path, 256) : gfx::Texture{};
    if (cover_tex) {
        canvas.DrawImage(cover_rect, cover_tex, gfx::Color{255, 255, 255, 255}, cover_radius,
                         gfx::CoverUv(cover_tex.width, cover_tex.height, cover_rect));
        canvas.StrokeRect(cover_rect, palette.card_border, 1.0f, cover_radius);
    } else {
        canvas.FillRect(cover_rect, palette.badge_fill, cover_radius);
        canvas.StrokeRect(cover_rect, palette.card_border, 1.0f, cover_radius);
        const std::string initial = !info_.title.empty() ? info_.title.substr(0, 1) : "D";
        ui::DrawTextIn(ctx, cover_rect, initial, cover_side * 0.42f, gfx::FONT_BOLD, palette.title,
                       ui::Align::Center);
    }

    const float info_x = cover_rect.Right() + (compact ? 16.0f : 22.0f);
    const float info_w = std::max(80.0f, card.Right() - pad - info_x);
    float info_y = cover_rect.y + 2.0f;

    if (!info_.console_name.empty()) {
        const float pill_font = std::max(12.0f, theme.text_small - 1.0f);
        const float pill_w = std::min(info_w, ctx.Text().Measure(info_.console_name, pill_font, gfx::FONT_BOLD) + 18.0f);
        const gfx::Rect pill{info_x, info_y, pill_w, 24.0f};
        canvas.FillRect(pill, palette.badge_fill, theme.radius_small);
        ui::DrawTextIn(ctx, gfx::Rect{pill.x + 8.0f, pill.y, std::max(0.0f, pill.w - 16.0f), pill.h},
                       info_.console_name, pill_font, gfx::FONT_BOLD, palette.title, ui::Align::Center);
        info_y += 30.0f;
    }

    const float title_size = compact ? std::max(18.0f, theme.text_heading - 2.0f) : theme.text_heading + 2.0f;
    const std::string title = info_.title.empty() ? ui::Translate("Playing") : info_.title;
    const auto lines = ui::WrapText(ctx.Text(), title, title_size, info_w);
    const float line_h = ctx.Text().Metrics(title_size, gfx::FONT_BOLD).line_height;
    const std::size_t max_lines = std::min<std::size_t>(lines.size(), 2);
    for (std::size_t i = 0; i < max_lines; ++i) {
        std::string line = lines[i];
        if (i + 1 == max_lines && lines.size() > max_lines) {
            line = ctx.Text().Elide(line + "\xE2\x80\xA6", title_size, info_w, gfx::FONT_BOLD);
        }
        canvas.DrawText(line, info_x, info_y, title_size, palette.title, gfx::FONT_BOLD);
        info_y += line_h + 2.0f;
    }

    if (!info_.engine_name.empty() && info_y + theme.text_small <= cover_rect.Bottom() + 6.0f) {
        const float dot_r = 3.5f;
        const float dot_alpha = 0.45f + 0.55f * (0.5f + 0.5f * std::sin(anim_.Elapsed() * 3.5f));
        canvas.FillRect(gfx::Rect{info_x, info_y + theme.text_small * 0.5f - dot_r + 1.0f, dot_r * 2.0f, dot_r * 2.0f},
                        palette.title.WithAlpha(dot_alpha), dot_r);
        canvas.DrawText(info_.engine_name, info_x + 14.0f, info_y, theme.text_small, palette.subtitle,
                        gfx::FONT_REGULAR);
    }

    // 4. Live stage text + count / percentage readout.
    const float bar_x = card.x + pad;
    const float bar_w = card.w - pad * 2.0f;
    const float meta_y = cover_rect.Bottom() + (compact ? 18.0f : 24.0f);
    const float stage_size = compact ? theme.text_body - 1.0f : theme.text_body;
    const std::string& counts = anim_.CountLabel();
    const float count_w = counts.empty() ? 0.0f : ctx.Text().Measure(counts, stage_size, gfx::FONT_BOLD);
    const float stage_max_w = std::max(80.0f, bar_w - (count_w > 0.0f ? count_w + 16.0f : 0.0f));
    ui::DrawTextIn(ctx, gfx::Rect{bar_x, meta_y, stage_max_w, meta_h}, ui::Translate(anim_.StageLabel()),
                   stage_size, gfx::FONT_BOLD, palette.stage_text, ui::Align::Start);
    if (!counts.empty()) {
        ui::DrawTextIn(ctx, gfx::Rect{bar_x + bar_w - count_w, meta_y, count_w, meta_h}, counts,
                       stage_size, gfx::FONT_BOLD, palette.count_text, ui::Align::End);
    }

    // 5. Animated progress bar.
    const gfx::Rect bar_rect{bar_x, meta_y + meta_h + 10.0f, bar_w, bar_h};
    DrawProgressBar(canvas, bar_rect, anim_, palette);

    // 6. Optional precompile stage stepper (when structured stages are emitted).
    if (show_stepper) {
        const gfx::Rect stepper_rect{bar_x, bar_rect.Bottom() + 18.0f, bar_w, stepper_h};
        DrawStepper(ctx, stepper_rect, anim_.StageStep(), palette, anim_.Elapsed());
    }

    // 7. Explicit focused Cancel button below the card.
    const std::string cancel_text = anim_.Cancelling()
                                        ? ui::Translate("Stopping\xE2\x80\xA6")
                                        : (back_armed_ ? ui::Translate("Confirm Cancel") : ui::Translate("Cancel"));
    const float btn_w = std::max(168.0f, ctx.Text().Measure(cancel_text, theme.text_body, gfx::FONT_BOLD) + 48.0f);
    cancel_rect_ = gfx::Rect{safe_area.CenterX() - btn_w * 0.5f, card.Bottom() + button_gap, btn_w, button_h};
    const bool lit = (cancel_focused_ || cancel_pressed_) && !anim_.Cancelling();
    canvas.FillRect(cancel_rect_, lit ? palette.button_focus : palette.button_fill, theme.radius);
    ui::DrawTextIn(ctx, cancel_rect_, cancel_text, theme.text_body,
                   lit ? gfx::FONT_BOLD : gfx::FONT_REGULAR,
                   anim_.Cancelling() ? palette.subtitle : palette.title, ui::Align::Center);
    if (cancel_focused_ && !anim_.Cancelling()) {
        ui::DrawSelectionBorder(canvas, cancel_rect_, theme.radius, ctx.time, theme.accent);
    }

    if (hint_h > 0.0f && !anim_.Cancelling()) {
        const std::string hint = back_armed_ ? ui::Translate("Press Back again or Confirm to stop loading")
                                             : ui::Translate("Press Confirm to cancel");
        ui::DrawTextIn(ctx, gfx::Rect{safe_area.x + 24.0f, cancel_rect_.Bottom() + 10.0f,
                                      safe_area.w - 48.0f, hint_h},
                       hint, theme.text_small, gfx::FONT_REGULAR, palette.subtitle, ui::Align::Center);
    }
}

} // namespace den::app
