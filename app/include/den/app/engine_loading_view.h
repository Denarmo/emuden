// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Shared EmuDEN-branded animated loading screen drawn while an external engine (such as DenNX
// for Switch 2 / Switch) loads and precompiles shaders & pipelines before its first frame.

#pragma once

#include <string>

#include "den/engine/control.h"
#include "den/gfx/types.h"
#include "den/input/input.h"
#include "den/ui/node.h"
#include "engine_loading.h"

namespace den::app {

/// Metadata about the game being launched for the loading card.
struct EngineLoadingInfo {
    std::string title;
    std::string console_name;
    std::string engine_name;
    std::string cover_path;
};

/// Result of feeding a UI input event to EngineLoadingView.
enum class LoadingAction {
    None,
    CancelRequested,
};

class EngineLoadingView {
public:
    void Reset(EngineLoadingInfo info);
    void Update(const engine::LoadingState& state, bool cancelling, float dt);
    void Draw(ui::Context& ctx, const gfx::Rect& area, const gfx::Rect& safe_area);

    /// Handles pointer/touch clicks on the Cancel button and explicit keyboard/pad confirmation.
    /// A stray Back press does not immediately abort a long precompile; it highlights Cancel and
    /// prompts for confirmation.
    LoadingAction HandleEvent(const input::Event& event, float canvas_scale);

    const LoadingProgressAnim& Anim() const {
        return anim_;
    }
    gfx::Rect CancelRect() const {
        return cancel_rect_;
    }

private:
    EngineLoadingInfo info_;
    LoadingProgressAnim anim_;
    gfx::Rect cancel_rect_;
    bool cancel_focused_ = true;
    bool cancel_pressed_ = false;
    bool back_armed_ = false;
    float back_arm_timer_ = 0.0f;
};

} // namespace den::app
