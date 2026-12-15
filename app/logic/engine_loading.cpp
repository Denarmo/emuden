// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "engine_loading.h"

#include <algorithm>
#include <cmath>
#include <format>

namespace den::app {

namespace {

constexpr float EASE_SPEED = 11.0f;
constexpr float SHIMMER_PERIOD_S = 1.65f;
constexpr float SWEEP_PERIOD_S = 2.10f;
constexpr float GLINT_PERIOD_S = 3.8f;
constexpr float GLINT_DURATION_S = 0.55f;

float WrapUnit(float value) {
    if (!std::isfinite(value)) {
        return 0.0f;
    }
    const float wrapped = std::fmod(value, 1.0f);
    return wrapped < 0.0f ? wrapped + 1.0f : wrapped;
}

gfx::Color BlendOver(gfx::Color fg, gfx::Color bg) {
    const float a = static_cast<float>(fg.a) / 255.0f;
    const auto mix = [a](std::uint8_t f, std::uint8_t b) -> std::uint8_t {
        return static_cast<std::uint8_t>(std::clamp(std::lround(f * a + b * (1.0f - a)), 0l, 255l));
    };
    return gfx::Color{mix(fg.r, bg.r), mix(fg.g, bg.g), mix(fg.b, bg.b), 255};
}

} // namespace

int LoadingStageStep(std::string_view stage) {
    if (stage == "loading_content" || stage == "initializing") {
        return 0;
    }
    if (stage == "compiling_shaders") {
        return 1;
    }
    if (stage == "building_pipelines") {
        return 2;
    }
    if (stage == "starting") {
        return 3;
    }
    return -1;
}

std::string FormatLoadingStage(std::string_view stage, std::string_view text, bool cancelling) {
    if (cancelling) {
        return "Stopping\xE2\x80\xA6";
    }
    if (!text.empty()) {
        return std::string(text);
    }
    if (stage == "loading_content") {
        return "Loading game";
    }
    if (stage == "initializing") {
        return "Initializing graphics";
    }
    if (stage == "compiling_shaders") {
        return "Compiling shaders";
    }
    if (stage == "building_pipelines") {
        return "Building pipelines";
    }
    if (stage == "starting") {
        return "Starting game";
    }
    return "Starting\xE2\x80\xA6";
}

std::string FormatLoadingCounts(int done, int total, float progress, bool indeterminate) {
    if (indeterminate) {
        return {};
    }
    if (total > 0) {
        const int clamped_done = std::clamp(done, 0, total);
        const float frac = progress >= 0.0f
                               ? std::clamp(progress, 0.0f, 1.0f)
                               : static_cast<float>(clamped_done) / static_cast<float>(total);
        const int pct = std::clamp(static_cast<int>(std::lround(frac * 100.0f)), 0, 100);
        return std::format("{} / {}  \xC2\xB7  {}%", clamped_done, total, pct);
    }
    if (progress >= 0.0f) {
        const int pct = std::clamp(static_cast<int>(std::lround(std::clamp(progress, 0.0f, 1.0f) * 100.0f)), 0, 100);
        return std::format("{}%", pct);
    }
    return {};
}

BarSpan ComputeIndeterminateSweep(float phase) {
    const float p = WrapUnit(phase);
    // Smooth continuous shuttle gliding end-to-end with an organic swell in the middle,
    // staying visibly present across every frame (never blinking to an empty track).
    constexpr float TWO_PI = 6.28318530f;
    const float angle = TWO_PI * p;
    const float width = 0.24f + 0.14f * (0.5f - 0.5f * std::cos(2.0f * angle));
    const float travel = 0.5f - 0.5f * std::cos(angle);
    const float center = width * 0.5f + (1.0f - width) * travel;
    const float start = std::clamp(center - width * 0.5f, 0.0f, 1.0f);
    const float end = std::clamp(center + width * 0.5f, start, 1.0f);
    return BarSpan{start, end, 1.0f};
}

BarSpan ComputeShimmerBand(float phase) {
    const float p = WrapUnit(phase);
    constexpr float ACTIVE = 0.70f;
    if (p >= ACTIVE) {
        return BarSpan{0.0f, 0.0f, 0.0f};
    }
    const float t = p / ACTIVE;
    constexpr float WIDTH = 0.26f;
    const float center = -WIDTH * 0.5f + t * (1.0f + WIDTH);
    const float start = std::clamp(center - WIDTH * 0.5f, 0.0f, 1.0f);
    const float end = std::clamp(center + WIDTH * 0.5f, start, 1.0f);
    const float envelope = std::sin(3.14159265f * t);
    return BarSpan{start, end, std::clamp(envelope, 0.0f, 1.0f)};
}

LoadingPalette ComputeLoadingPalette(const ui::Theme& theme) {
    LoadingPalette p;
    p.page = theme.page;
    p.aura = theme.fg.WithAlpha(0.045f);
    p.trim = theme.fg.WithAlpha(0.12f);
    p.card_fill = BlendOver(theme.panel, theme.page);
    p.card_border = theme.fg.WithAlpha(0.16f);
    p.badge_fill = theme.panel_strong;
    p.title = theme.fg;
    p.subtitle = theme.text_dim;
    p.stage_text = theme.fg;
    p.count_text = theme.fg;
    p.bar_track = theme.panel_strong;
    p.bar_border = theme.fg.WithAlpha(0.20f);
    p.bar_fill = theme.fg;

    // Pick a highlight tint that visibly contrasts against the filled bar on both Light and Dark themes.
    const gfx::Color white{255, 255, 255, 255};
    const gfx::Color dark_tint = theme.page;
    const bool white_stronger = ui::ContrastRatio(white, p.bar_fill) >= ui::ContrastRatio(dark_tint, p.bar_fill);
    p.bar_shimmer = white_stronger ? white.WithAlpha(0.36f) : dark_tint.WithAlpha(0.32f);
    p.bar_tip = white_stronger ? white.WithAlpha(0.55f) : dark_tint.WithAlpha(0.45f);

    p.step_active = theme.fg;
    p.step_done = theme.fg.WithAlpha(0.72f);
    p.step_pending = theme.text_dim.WithAlpha(0.65f);
    p.button_fill = theme.panel;
    p.button_focus = theme.panel_strong;
    return p;
}

void LoadingProgressAnim::Reset() {
    *this = LoadingProgressAnim{};
}

void LoadingProgressAnim::Update(const LoadingProgressInput& input, float dt) {
    const float clamped_dt = std::isfinite(dt) ? std::clamp(dt, 0.0f, 0.1f) : 0.0f;
    elapsed_ += clamped_dt;
    shimmer_phase_ = WrapUnit(shimmer_phase_ + clamped_dt / SHIMMER_PERIOD_S);
    sweep_phase_ = WrapUnit(sweep_phase_ + clamped_dt / SWEEP_PERIOD_S);

    cancelling_ = input.cancelling;
    if (input.active) {
        has_events_ = true;
    }

    const int total = std::max(0, input.total);
    const int done = total > 0 ? std::clamp(input.done, 0, total) : std::max(0, input.done);
    double raw_progress = std::isfinite(input.progress) ? input.progress : -1.0;
    if (raw_progress < 0.0 && total > 0) {
        raw_progress = static_cast<double>(done) / static_cast<double>(total);
    }
    if (raw_progress >= 0.0) {
        raw_progress = std::clamp(raw_progress, 0.0, 1.0);
    }

    const bool indeterminate = cancelling_ || !input.active || input.indeterminate || (total <= 0 && raw_progress < 0.0);
    const bool stage_changed = input.active && input.stage != stage_;

    if (stage_changed) {
        stage_ = input.stage;
        const int step = LoadingStageStep(stage_);
        stage_step_ = step;
        if (step >= 0) {
            seen_structured_stage_ = true;
        }
        // Reset eased bar immediately on stage change instead of easing backwards.
        display_progress_ = indeterminate ? -1.0f : static_cast<float>(raw_progress);
    } else if (!input.active && !has_events_) {
        stage_.clear();
        stage_step_ = -1;
    }

    done_ = done;
    total_ = total;
    indeterminate_ = indeterminate;
    finished_ = input.finished;
    stage_label_ = FormatLoadingStage(input.stage, input.text, cancelling_);

    if (indeterminate_) {
        target_progress_ = -1.0f;
        display_progress_ = -1.0f;
        count_label_.clear();
    } else {
        target_progress_ = static_cast<float>(std::clamp(raw_progress, 0.0, 1.0));
        if (display_progress_ < 0.0f || target_progress_ < display_progress_) {
            display_progress_ = target_progress_;
        } else {
            const float step = 1.0f - std::exp(-clamped_dt * EASE_SPEED);
            display_progress_ += (target_progress_ - display_progress_) * step;
            if (std::fabs(target_progress_ - display_progress_) < 0.002f) {
                display_progress_ = target_progress_;
            }
        }
        display_progress_ = std::clamp(display_progress_, 0.0f, 1.0f);
        count_label_ = FormatLoadingCounts(done_, total_, target_progress_, false);
    }
}

float LoadingProgressAnim::MarkGlintPhase() const {
    const float cycle = std::fmod(elapsed_, GLINT_PERIOD_S);
    if (cycle < 0.0f || cycle >= GLINT_DURATION_S) {
        return -1.0f;
    }
    return cycle / GLINT_DURATION_S;
}

} // namespace den::app
