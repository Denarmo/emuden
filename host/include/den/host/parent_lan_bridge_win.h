// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Host-side parent-LAN reverse-bridge client & subnet detector (Windows):
// When this PC sits behind a secondary router (double-NAT, e.g. BatCasa 192.168.68.0/22
// behind WifiPapis 192.168.1.0/24), `ParentLanBridge` automatically detects upstream private
// parent subnets via TTL-limited ICMP echo probes, discovers EmuDEN clients listening there,
// and opens outbound persistent TCP reverse tunnels back to `emuden-host`'s local services.

#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "den/streaming/stun.h"

namespace den::host {

/// Probes STUN directly on an already-bound Windows UDP `SOCKET` handle (cast to `std::uintptr_t`)
/// before a receive loop starts on it.
std::optional<streaming::StunProbeResult> ProbeStunOnWinSocket(std::uintptr_t raw_socket,
                                                               int timeout_ms = 400);

struct Ipv4Subnet {
    std::uint32_t network = 0; // host order (masked with `mask`)
    std::uint32_t mask = 0;    // host order
};

/// Parses `"192.168.1.0/24"` or `"192.168.1.0"` (defaults to `/24`) in host byte order.
std::optional<Ipv4Subnet> ParseIpv4Cidr(std::string_view text);

/// Formats `Ipv4Subnet` as `"A.B.C.D/prefix"`.
std::string FormatIpv4Subnet(const Ipv4Subnet& s);

/// Returns true if `ip_host_order` falls inside any subnet in `subnets`.
bool IsIpInSubnets(std::uint32_t ip_host_order, std::span<const Ipv4Subnet> subnets);

/// Returns all active non-loopback IPv4 interface subnets configured on this machine.
std::vector<Ipv4Subnet> CollectLocalIpv4Subnets();

/// Probes TTL=1..3 via Windows ICMP echo to identify upstream RFC1918 parent-router subnets
/// outside `local_subnets`, plus any valid entries from `extra_cidrs`.
std::vector<Ipv4Subnet> DetectParentLanSubnets(std::span<const Ipv4Subnet> local_subnets,
                                               std::span<const std::string> extra_cidrs = {});

struct ParentBridgeHostAdvertisement {
    std::string host_name;
    std::string unique_id;
    std::string local_ip = "127.0.0.1";
    std::string target_connect_ip; // defaults to local_ip (falls back to 127.0.0.1 if empty)
    std::uint16_t http_port = 0;
    std::uint16_t https_port = 0;
    std::uint16_t rtsp_port = 0;
    std::uint16_t rom_port = 0;
    bool virtual_display_ready = false;
    bool auto_pair_lan = true;
};

struct BridgedClientStatus {
    std::string client_ip;
    std::uint16_t bridge_port = 0;
    bool connected = false;
    bool is_wan = false;
};

struct WanRendezvousStatus {
    bool enabled = false;
    bool gdrive_ready = false;
    bool published = false;
    std::string wan_ip;
    std::uint16_t wan_port = 0;
    std::uint16_t wan_port_upnp = 0;
    std::string nat_type = "unknown";
    int wan_clients = 0;
    std::string last_error;
};

class ParentLanBridge {
public:
    ParentLanBridge();
    ~ParentLanBridge();

    ParentLanBridge(const ParentLanBridge&) = delete;
    ParentLanBridge& operator=(const ParentLanBridge&) = delete;

    /// Configures Google Drive internet rendezvous using the same `emuden.sync.gdrive` account
    /// stored under `user_data_dir`. Call before `Start()`.
    void ConfigureInternetRendezvous(std::filesystem::path user_data_dir, bool enabled = true);

    /// Starts parent-LAN discovery, sibling-NAT UDP hole-punching, and Google Drive WAN workers.
    void Start(ParentBridgeHostAdvertisement adv,
               std::vector<std::string> extra_parent_subnets = {},
               bool enable_scanner = true,
               std::uint16_t sibling_port = 47995);
    void Stop();

    /// Updates advertised fields (e.g., if `auto_pair_lan` or `rom_port` changes).
    void UpdateAdvertisement(ParentBridgeHostAdvertisement adv);

    /// Opens an outbound bridge directly to `client_ip:bridge_port` (used on UDP reply and in tests).
    void ConnectToClient(std::string client_ip, std::uint16_t bridge_port);

    /// Sends one sibling-NAT host punch packet to `client_ip:port` (used in tests).
    void SendSiblingPunchToForTest(std::string client_ip, std::uint16_t port);

    /// Configures a deterministic WAN punch token and enqueues an outbound WAN punch (for tests).
    void SetActiveWanTokenForTest(std::string wan_token);
    void RegisterWanPunchTargetForTest(std::string client_ip, std::uint16_t port, std::string wan_token);

    std::uint16_t SiblingPort() const;
    std::vector<std::string> ParentSubnets() const;
    std::vector<BridgedClientStatus> BridgedClients() const;
    bool HasBridgedClientIp(std::string_view ip) const;
    bool HasBridgedWanClientIp(std::string_view ip) const;
    bool HasAnyWanClient() const;
    WanRendezvousStatus WanStatus() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace den::host
