// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Pure state, smoothing, animation kinematics, stage formatting and theme palette helpers
// for the EmuDEN-branded engine loading / precompilation screen.

#pragma once

#include <string>
#include <string_view>

#include "den/gfx/types.h"
#include "den/ui/theme.h"

namespace den::app {

/// Input snapshot fed each frame from an engine's LoadingState (decoupled from den::engine).
struct LoadingProgressInput {
    bool active = false;
    std::string stage;
    std::string text;
    double progress = -1.0;
    int done = 0;
    int total = 0;
    bool indeterminate = true;
    bool finished = false;
    bool cancelling = false;
};

/// Normalized [0..1] horizontal span inside a progress bar track or fill.
struct BarSpan {
    float start = 0.0f;
    float end = 0.0f;
    float alpha = 1.0f;
};

/// Theme-derived colors for the loading view (never uses Theme::accent).
struct LoadingPalette {
    gfx::Color page;
    gfx::Color aura;
    gfx::Color trim;
    gfx::Color card_fill;
    gfx::Color card_border;
    gfx::Color badge_fill;
    gfx::Color title;
    gfx::Color subtitle;
    gfx::Color stage_text;
    gfx::Color count_text;
    gfx::Color bar_track;
    gfx::Color bar_border;
    gfx::Color bar_fill;
    gfx::Color bar_shimmer;
    gfx::Color bar_tip;
    gfx::Color step_active;
    gfx::Color step_done;
    gfx::Color step_pending;
    gfx::Color button_fill;
    gfx::Color button_focus;
};

/// Maps known Switch 2 precompile stage ids to step indices 0..3 (-1 if unknown).
/// 0: loading_content / initializing, 1: compiling_shaders, 2: building_pipelines, 3: starting.
int LoadingStageStep(std::string_view stage);

/// Human-readable stage label; falls back to `text` for unknown stages or "Starting..." when empty.
std::string FormatLoadingStage(std::string_view stage, std::string_view text, bool cancelling);

/// Live counter readout ("42 / 180  ·  23%"), percentage only ("42%"), or "" when indeterminate.
std::string FormatLoadingCounts(int done, int total, float progress, bool indeterminate);

/// Smooth expanding/contracting indeterminate sweep bar span inside [0..1].
BarSpan ComputeIndeterminateSweep(float phase);

/// Subtle highlight shimmer ribbon gliding across a determinate bar fill.
BarSpan ComputeShimmerBand(float phase);

/// Derives accessible, high-contrast loading UI colors from any ui::Theme (Light, Dark, High contrast, custom).
LoadingPalette ComputeLoadingPalette(const ui::Theme& theme);

/// Stateful animation controller updated every frame while an engine loads or precompiles.
class LoadingProgressAnim {
public:
    void Reset();
    void Update(const LoadingProgressInput& input, float dt);

    bool HasEvents() const {
        return has_events_;
    }
    const std::string& Stage() const {
        return stage_;
    }
    const std::string& StageLabel() const {
        return stage_label_;
    }
    const std::string& CountLabel() const {
        return count_label_;
    }
    int StageStep() const {
        return stage_step_;
    }
    bool ShowStepper() const {
        return seen_structured_stage_;
    }
    bool Indeterminate() const {
        return indeterminate_;
    }
    bool Cancelling() const {
        return cancelling_;
    }
    bool Finished() const {
        return finished_;
    }
    int Done() const {
        return done_;
    }
    int Total() const {
        return total_;
    }
    /// Smoothed fill fraction [0..1], or -1 when indeterminate.
    float DisplayProgress() const {
        return display_progress_;
    }
    float TargetProgress() const {
        return target_progress_;
    }
    float Elapsed() const {
        return elapsed_;
    }
    float ShimmerPhase() const {
        return shimmer_phase_;
    }
    float SweepPhase() const {
        return sweep_phase_;
    }
    /// Periodic glint progress [0..1] across the EmuDEN mark (< 0 while resting between glints).
    float MarkGlintPhase() const;

private:
    bool has_events_ = false;
    bool seen_structured_stage_ = false;
    bool indeterminate_ = true;
    bool cancelling_ = false;
    bool finished_ = false;
    std::string stage_;
    std::string stage_label_ = "Starting\xE2\x80\xA6";
    std::string count_label_;
    int stage_step_ = -1;
    int done_ = 0;
    int total_ = 0;
    float target_progress_ = -1.0f;
    float display_progress_ = -1.0f;
    float elapsed_ = 0.0f;
    float shimmer_phase_ = 0.0f;
    float sweep_phase_ = 0.0f;
};

} // namespace den::app
