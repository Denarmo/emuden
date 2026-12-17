// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <filesystem>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>

#include "den/base/result.h"
#include "den/host/host_config.h"
#include "den/host/host_optimizer.h"

namespace den::host {

struct LanAdapterCandidate {
    std::uint32_t ip_host_order = 0;
    std::string mac;
    std::string name;
    std::string description;
    std::uint32_t if_type = 0;
    bool oper_up = false;
    bool has_gateway = false;
    bool dad_preferred = false;
};

/// Selects the best physical LAN adapter index for streaming discovery/RTSP, avoiding virtual
/// Hyper-V/WSL/VPN/link-local interfaces even if Windows enumerates them before Ethernet/Wi-Fi.
int SelectPrimaryLanAdapterIndex(std::span<const LanAdapterCandidate> candidates);

/// Main Windows EmuDEN host orchestrator:
/// - Auto-optimizes GPU/encoder/NIC settings
/// - Serves `/serverinfo`, `/pair`, `/unpair`, `/emuden/*` (HTTP)
/// - Serves `/applist`, `/appasset`, `/launch`, `/resume`, `/cancel` (SChannel mTLS HTTPS)
/// - Serves Steam library games & Big Picture virtual-display launches
/// - Serves RTSP + ENet control + DXGI/MF HW video + WASAPI/Opus audio + ViGEm/SendInput
/// - Serves LAN ROM catalog & streaming transfer (`/emuden/roms/catalog` & `/file`)
/// - Responds to mDNS (`_nvstream._tcp.local` & `_emuden-host._tcp.local`)
class HostServer {
public:
    explicit HostServer(std::filesystem::path user_data_dir);
    ~HostServer();

    HostServer(const HostServer&) = delete;
    HostServer& operator=(const HostServer&) = delete;

    Status Start();
    void Stop();

    bool Running() const {
        return running_.load();
    }

    std::uint16_t HttpPort() const {
        return http_port_.load();
    }
    std::uint16_t HttpsPort() const {
        return https_port_.load();
    }
    std::uint16_t RtspPort() const {
        return rtsp_port_.load();
    }
    std::uint16_t RomPort() const {
        return rom_port_.load();
    }

    /// Writes current status snapshot to `<user_data_dir>/host/status.json` and returns JSON text.
    std::string StatusJson() const;

    /// Approves the currently pending pairing PIN.
    Status SubmitPairingPin(std::string_view pin);

    /// Triggers re-optimization of hardware & network settings.
    void RunAutoOptimize();

    /// Registers an optional callback invoked asynchronously on `/emuden/restart`.
    void SetRestartCallback(std::function<void()> callback);

    /// Exposes internal components for unit testing (no live desktop capture started until `/launch`).
    const HostConfig& Config() const;
    const HostHardwareProbe& HardwareProbe() const;
    const HostOptimalProfile& OptimalProfile() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::atomic<bool> running_{false};
    std::atomic<std::uint16_t> http_port_{0};
    std::atomic<std::uint16_t> https_port_{0};
    std::atomic<std::uint16_t> rtsp_port_{0};
    std::atomic<std::uint16_t> rom_port_{0};
};

} // namespace den::host
