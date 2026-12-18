// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "den/gfx/ui_backend.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif

#include "den/base/files.h"

namespace den::gfx {

namespace {

bool HasVulkanLoader() {
#ifdef _WIN32
    HMODULE mod = LoadLibraryW(L"vulkan-1.dll");
    if (!mod) {
        return false;
    }
    const bool ok = GetProcAddress(mod, "vkGetInstanceProcAddr") != nullptr;
    FreeLibrary(mod);
    return ok;
#else
    void* mod = dlopen("libvulkan.so.1", RTLD_LAZY | RTLD_LOCAL);
    if (!mod) {
        mod = dlopen("libvulkan.so", RTLD_LAZY | RTLD_LOCAL);
    }
    if (!mod) {
        return false;
    }
    const bool ok = dlsym(mod, "vkGetInstanceProcAddr") != nullptr;
    dlclose(mod);
    return ok;
#endif
}

} // namespace

const char* UiBackendName(UiBackend backend) {
    return backend == UiBackend::Vulkan ? "vulkan" : "opengl";
}

UiBackend ParseUiBackend(std::string_view text) {
    return ToLower(std::string(text)) == "vulkan" ? UiBackend::Vulkan : UiBackend::OpenGL;
}

UiBackendStatus ResolveUiBackend(std::string_view requested) {
    UiBackendStatus status;
    status.requested = ParseUiBackend(requested);
    status.vulkan_loader_present = HasVulkanLoader();
    status.vulkan_ui_implemented = false;
    status.active = UiBackend::OpenGL;
    if (status.requested == UiBackend::Vulkan) {
        status.note = status.vulkan_loader_present
                          ? "Vulkan UI swapchain renderer is not yet implemented; using OpenGL."
                          : "No Vulkan loader found; using OpenGL.";
    }
    return status;
}

} // namespace den::gfx
