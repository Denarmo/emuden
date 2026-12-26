// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <filesystem>
#include <span>
#include <string>

#include "den/base/result.h"

namespace den::host {

inline constexpr const wchar_t* kHostServiceName = L"EmuDENHostService";
inline constexpr const wchar_t* kHostServiceDisplayName = L"EmuDEN PC Streaming & LAN ROM Host";

/// Default per-user data folder (`%APPDATA%\EmuDEN`).
std::filesystem::path DefaultUserDataDir();

/// Picks the best existing EmuDEN user-data directory from candidate paths (preferring one
/// with `host/paired_clients.json`, then most recently modified `host/host_config.json`).
std::filesystem::path SelectBestHostDataDir(std::span<const std::filesystem::path> candidates);

/// Runs as the SCM Windows Service supervisor (Session 0 -> interactive session worker).
int RunServiceSupervisor();

/// Runs the background host server (no console UI) until shutdown event or Ctrl-C.
int RunHostWorker(const std::filesystem::path& user_data_dir);

/// Installs and starts `EmuDENHostService` + Windows Firewall rules when elevated, or falls back
/// cleanly to `HKCU\...\Run\EmuDENHost` + detached background daemon when not elevated.
Status InstallAndStartHostService(const std::filesystem::path& exe_path,
                                  const std::filesystem::path& user_data_dir,
                                  std::string& out_mode);

/// Stops and removes both the SCM service (if admin) and HKCU Run entry + background daemon.
Status UninstallHostService();

/// Queries local running host over HTTP or `<user_data_dir>/host/status.json`.
std::string QueryHostStatusJson(const std::filesystem::path& user_data_dir);

/// Sends a 4-digit pairing PIN to the running local host.
Status SendPinToRunningHost(const std::filesystem::path& user_data_dir, const std::string& pin);

/// Triggers auto-optimization on the running local host (or updates host_config.json offline).
Status TriggerAutoOptimize(const std::filesystem::path& user_data_dir);

/// Restarts `EmuDENHostService` via SCM (when permitted) or restarts the active worker via `/emuden/restart`.
Status RestartHostService(const std::filesystem::path& user_data_dir);

} // namespace den::host
