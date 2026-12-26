// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "den/base/result.h"

namespace den::host {

struct ActiveDisplayBackupEntry {
    std::uint32_t adapter_low = 0;
    std::int32_t adapter_high = 0;
    std::uint32_t source_id = 0;
    std::uint32_t target_id = 0;
    std::string gdi_device_name;
    int width = 0;
    int height = 0;
    int refresh_hz = 60;
    int pos_x = 0;
    int pos_y = 0;
};

struct VirtualDisplaySession {
    bool isolated = false;
    std::string virtual_gdi_name;
    std::string virtual_adapter_name;
    int width = 0;
    int height = 0;
    int fps = 60;
    std::vector<ActiveDisplayBackupEntry> previous_displays;
};

/// Native Win32 CCD manager that isolates a SudoVDA / Virtual Display Driver monitor for
/// streaming and guarantees physical monitors are restored afterward (even across crashes).
class VirtualDisplayManager {
public:
    explicit VirtualDisplayManager(std::filesystem::path backup_file);
    ~VirtualDisplayManager();

    VirtualDisplayManager(const VirtualDisplayManager&) = delete;
    VirtualDisplayManager& operator=(const VirtualDisplayManager&) = delete;

    /// If a stale backup exists from a prior crash, restores physical displays now.
    void RecoverStaleBackupIfNeeded();

    /// Returns true if a supported virtual display adapter/target is available on Windows.
    bool IsVirtualDisplayAvailable() const;

    /// Snapshots active physical displays to `backup_file_`, activates only the virtual
    /// display at `(width x height @ fps)`, and returns its GDI device name.
    Result<VirtualDisplaySession> IsolateVirtualDisplay(int width, int height, int fps);

    /// Re-applies virtual display isolation if Windows sign-in reloaded CCD topology and
    /// deactivated the virtual monitor or re-enabled physical monitors.
    Result<VirtualDisplaySession> EnsureVirtualDisplayActive(int width, int height, int fps);

    /// Restores the physical monitors saved during `IsolateVirtualDisplay`.
    Status RestorePhysicalDisplays();

    bool IsIsolated() const;
    std::string ActiveVirtualGdiName() const;

private:
    void CleanupSudoVdaLocked();

    std::filesystem::path backup_file_;
    mutable std::mutex mutex_;
    bool isolated_ = false;
    std::string active_virtual_gdi_;
    std::vector<ActiveDisplayBackupEntry> backup_entries_;
    void* sudovda_handle_ = nullptr;
    bool sudovda_display_added_ = false;
    std::atomic<bool> watchdog_stop_{false};
    std::thread watchdog_thread_;
};

} // namespace den::host
