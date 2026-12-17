// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include "den/ui/theme.h"
#include "engine_loading.h"

using namespace den;
using namespace den::app;

namespace {

bool SameColor(gfx::Color a, gfx::Color b) {
    return a.r == b.r && a.g == b.g && a.b == b.b && a.a == b.a;
}

} // namespace

TEST_CASE("loading stage labels and step indices follow the ECP precompile stages", "[app][loading]") {
    CHECK(LoadingStageStep("loading_content") == 0);
    CHECK(LoadingStageStep("initializing") == 0);
    CHECK(LoadingStageStep("compiling_shaders") == 1);
    CHECK(LoadingStageStep("building_pipelines") == 2);
    CHECK(LoadingStageStep("starting") == 3);
    CHECK(LoadingStageStep("custom_stage") == -1);

    CHECK(FormatLoadingStage("loading_content", "", false) == "Loading game");
    CHECK(FormatLoadingStage("initializing", "", false) == "Initializing graphics");
    CHECK(FormatLoadingStage("compiling_shaders", "", false) == "Compiling shaders");
    CHECK(FormatLoadingStage("building_pipelines", "", false) == "Building pipelines");
    CHECK(FormatLoadingStage("starting", "", false) == "Starting game");
    CHECK(FormatLoadingStage("unknown", "Preparing assets", false) == "Preparing assets");
    CHECK(FormatLoadingStage("", "", false) == "Starting\xE2\x80\xA6");
    CHECK(FormatLoadingStage("compiling_shaders", "Compiling shaders", true) == "Stopping\xE2\x80\xA6");
}

TEST_CASE("loading counter formatting clamps counts and hides text when indeterminate", "[app][loading]") {
    CHECK(FormatLoadingCounts(42, 180, 42.0f / 180.0f, false) == "42 / 180  \xC2\xB7  23%");
    CHECK(FormatLoadingCounts(250, 100, 1.5f, false) == "100 / 100  \xC2\xB7  100%");
    CHECK(FormatLoadingCounts(0, 0, 0.55f, false) == "55%");
    CHECK(FormatLoadingCounts(10, 20, 0.5f, true).empty());
    CHECK(FormatLoadingCounts(0, 0, -1.0f, false).empty());
    CHECK(FormatLoadingStage("building_pipelines", "Building graphics pipelines", false) == "Building graphics pipelines");
}

TEST_CASE("loading progress animation eases smoothly and resets cleanly on stage change", "[app][loading]") {
    LoadingProgressAnim anim;
    CHECK(anim.Indeterminate());
    CHECK(anim.DisplayProgress() < 0.0f);
    CHECK_FALSE(anim.ShowStepper());

    // Enter compiling_shaders at 0 / 100.
    LoadingProgressInput in;
    in.active = true;
    in.stage = "compiling_shaders";
    in.text = "Compiling shaders";
    in.done = 0;
    in.total = 100;
    in.progress = 0.0;
    in.indeterminate = false;
    anim.Update(in, 0.016f);
    CHECK_FALSE(anim.Indeterminate());
    CHECK(anim.ShowStepper());
    CHECK(anim.StageStep() == 1);
    CHECK(anim.DisplayProgress() == Catch::Approx(0.0f));

    // Jump to 80 / 100: display progress should smoothly lag behind target, then converge.
    in.done = 80;
    in.progress = 0.8;
    anim.Update(in, 0.016f);
    CHECK(anim.DisplayProgress() > 0.0f);
    CHECK(anim.DisplayProgress() < 0.8f);
    for (int i = 0; i < 60; ++i) {
        anim.Update(in, 0.016f);
    }
    CHECK(anim.DisplayProgress() == Catch::Approx(0.8f).margin(0.01f));
    CHECK(anim.CountLabel() == "80 / 100  \xC2\xB7  80%");

    // Stage transition to building_pipelines at 0 / 50 resets immediately instead of easing backwards.
    in.stage = "building_pipelines";
    in.text = "Building pipelines";
    in.done = 0;
    in.total = 50;
    in.progress = 0.0;
    anim.Update(in, 0.016f);
    CHECK(anim.StageStep() == 2);
    CHECK(anim.DisplayProgress() == Catch::Approx(0.0f));

    // Cancelling forces indeterminate mode and "Stopping..." stage label.
    in.cancelling = true;
    anim.Update(in, 0.016f);
    CHECK(anim.Indeterminate());
    CHECK(anim.DisplayProgress() < 0.0f);
    CHECK(anim.StageLabel() == "Stopping\xE2\x80\xA6");
    CHECK(anim.CountLabel().empty());
}

TEST_CASE("indeterminate sweep and shimmer bands stay bounded in [0, 1]", "[app][loading]") {
    bool saw_visible_sweep = false;
    bool saw_visible_shimmer = false;
    for (int i = 0; i < 100; ++i) {
        const float phase = static_cast<float>(i) / 100.0f;
        const BarSpan sweep = ComputeIndeterminateSweep(phase);
        CHECK(sweep.start >= 0.0f);
        CHECK(sweep.end <= 1.0f);
        CHECK(sweep.start <= sweep.end);
        CHECK(sweep.alpha >= 0.0f);
        CHECK(sweep.alpha <= 1.0f);
        CHECK(sweep.end - sweep.start >= 0.2f);
        CHECK(sweep.alpha >= 0.8f);
        if (sweep.end - sweep.start > 0.15f && sweep.alpha > 0.5f) {
            saw_visible_sweep = true;
        }

        const BarSpan shimmer = ComputeShimmerBand(phase);
        CHECK(shimmer.start >= 0.0f);
        CHECK(shimmer.end <= 1.0f);
        CHECK(shimmer.start <= shimmer.end);
        CHECK(shimmer.alpha >= 0.0f);
        CHECK(shimmer.alpha <= 1.0f);
        if (shimmer.end - shimmer.start > 0.1f && shimmer.alpha > 0.5f) {
            saw_visible_shimmer = true;
        }
    }
    CHECK(saw_visible_sweep);
    CHECK(saw_visible_shimmer);
}

TEST_CASE("loading palette meets WCAG contrast and never uses Theme::accent across all built-in themes",
          "[app][loading][theme]") {
    for (const std::string& name : ui::ThemeNames()) {
        const ui::Theme& theme = ui::ThemeByName(name);
        const LoadingPalette p = ComputeLoadingPalette(theme);
        INFO("Theme: " << name);
        CHECK(ui::ContrastRatio(p.title, p.card_fill) >= 4.5);
        CHECK(ui::ContrastRatio(p.stage_text, p.card_fill) >= 4.5);
        CHECK(ui::ContrastRatio(p.count_text, p.card_fill) >= 4.5);
        CHECK_FALSE(SameColor(p.bar_fill, theme.accent));
        CHECK_FALSE(SameColor(p.title, theme.accent));
        CHECK_FALSE(SameColor(p.bar_shimmer, theme.accent));
        CHECK_FALSE(SameColor(p.card_border, theme.accent));
    }
}
