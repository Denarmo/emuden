// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// UI rendering backend selection and capability probe boundary.
// OpenGL / GLES3 renders the UI today; Vulkan swapchain UI rendering is tracked as a future
// implementation behind this interface so callers can persist user preference safely.

#pragma once

#include <string>
#include <string_view>

namespace den::gfx {

enum class UiBackend {
    OpenGL,
    Vulkan,
};

struct UiBackendStatus {
    UiBackend requested = UiBackend::OpenGL;
    UiBackend active = UiBackend::OpenGL;
    bool vulkan_loader_present = false;
    bool vulkan_ui_implemented = false;
    std::string note;
};

const char* UiBackendName(UiBackend backend);
UiBackend ParseUiBackend(std::string_view text);
UiBackendStatus ResolveUiBackend(std::string_view requested);

} // namespace den::gfx
