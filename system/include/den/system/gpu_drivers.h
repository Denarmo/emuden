// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "den/base/result.h"
#include "den/system/settings.h"

namespace den::system {

inline constexpr const char* SYSTEM_GPU_DRIVER_ID = "system";

inline const Key<std::string> GPU_DRIVER_KEY{
    "gpu.driver",
    SYSTEM_GPU_DRIVER_ID,
    {.label = "GPU driver",
     .description = "Custom Vulkan driver for Android standalone engines.",
     .section = "Device",
     .per_console = true,
     .per_game = true,
     .device_only = true},
};

struct GpuDriverMeta {
    std::string name;
    std::string driver_version;
    std::string library_name;
    std::string author;
};

struct GpuDriverInfo {
    std::string id;
    std::string name;
    std::string driver_version;
    std::string library_name;
    std::string author;
    std::string source;    // "imported" or "plugin"
    std::string plugin_id; // non-empty when source == "plugin"
    std::filesystem::path zip_path;
};

bool IsSafeDriverId(std::string_view id);
bool IsSafeLibraryFilename(std::string_view name);

std::filesystem::path GpuDriversRoot(const std::filesystem::path& data_dir);

Result<GpuDriverMeta> InspectDriverZip(const std::filesystem::path& zip_path);
Result<GpuDriverInfo> ImportDriverZip(const std::filesystem::path& data_dir,
                                      const std::filesystem::path& zip_path);
std::vector<GpuDriverInfo> ListInstalledDrivers(const std::filesystem::path& data_dir);
Status RemoveImportedDriver(const std::filesystem::path& data_dir, std::string_view driver_id);
std::optional<GpuDriverInfo> ResolveDriver(const std::filesystem::path& data_dir,
                                           const SettingsStore& settings,
                                           const Scope& scope);

} // namespace den::system
