// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Cross-subnet LAN reverse TCP bridge & wire framing:
// Lets a host behind a secondary/child router (e.g. BatCasa) reach an EmuDEN client on the
// parent router's LAN (e.g. WifiPapis) via an outbound TCP control tunnel while keeping video,
// audio, and ENet input on direct UDP via NAT hole-punching.

#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "den/base/result.h"
#include "den/platform/net.h"
#include "den/streaming/moonlight_protocol.h"
#include "den/streaming/types.h"

namespace den::streaming {

constexpr std::uint16_t kEmudenSiblingPunchPort = 47995;
constexpr std::uint16_t kEmudenClientBeaconPort = 47996;
constexpr std::uint16_t kEmudenReverseBridgePort = 47997;

constexpr std::string_view kEmudenHostHelloPrefix = "EMUDEN_HOST_HELLO_V1\n";
constexpr std::string_view kEmudenClientBridgePrefix = "EMUDEN_CLIENT_BRIDGE_V1\n";
constexpr std::string_view kEmudenHostPunchPrefix = "EMUDEN_HOST_PUNCH_V1\n";
constexpr std::string_view kEmudenClientPunchPrefix = "EMUDEN_CLIENT_PUNCH_V1\n";
constexpr std::string_view kEmudenUdpPunchMagic = "EMUDEN_PUNCH_V1";

constexpr std::size_t kBridgeHeaderBytes = 9;
constexpr std::uint32_t kBridgeMaxFramePayloadBytes = 256u * 1024u;
constexpr std::uint32_t kBridgeInitialWindowBytes = 512u * 1024u;
constexpr std::uint32_t kBridgeWindowAckThreshold = 64u * 1024u;
constexpr std::size_t kBridgeChunkBytes = 32u * 1024u;

enum class BridgeFrameType : std::uint8_t {
    Hello = 1,
    Ping = 2,
    Pong = 3,
    Open = 4,
    OpenOk = 5,
    Data = 6,
    Close = 7,
    Window = 8,
};

struct BridgeFrame {
    BridgeFrameType type = BridgeFrameType::Data;
    std::uint32_t stream_id = 0;
    std::vector<std::uint8_t> payload;
};

/// Encodes one framed reverse-bridge message (9-byte header + payload).
std::vector<std::uint8_t> EncodeBridgeFrame(BridgeFrameType type,
                                            std::uint32_t stream_id,
                                            std::span<const std::uint8_t> payload = {});

/// Encodes an `Open` frame with a big-endian 16-bit target port payload.
std::vector<std::uint8_t> EncodeBridgeOpenFrame(std::uint32_t stream_id, std::uint16_t target_port);

/// Encodes a `Window` frame granting `credit_bytes` additional send credit to the peer.
std::vector<std::uint8_t> EncodeBridgeWindowFrame(std::uint32_t stream_id, std::uint32_t credit_bytes);

/// Attempts to decode one frame from the front of `buffer`, erasing consumed bytes on success.
/// Returns `false` if more bytes are needed or if an invalid/oversized frame cleared `buffer`.
bool TryDecodeBridgeFrame(std::vector<std::uint8_t>& buffer, BridgeFrame& out, bool* out_protocol_error = nullptr);

/// True for EmuDEN's UDP NAT hole-punch keepalive packet (`"EMUDEN_PUNCH_V1"`).
bool IsUdpPunchPacket(std::span<const std::uint8_t> data);

/// True for RFC1918 private IPv4 addresses (10.0.0.0/8, 172.16.0.0/12, 192.168.0.0/16).
bool IsPrivateIpv4(std::uint32_t ip_host_order);

/// True for RFC1918, loopback (127.0.0.0/8), or link-local (169.254.0.0/16) IPv4 addresses.
bool IsPrivateOrLoopbackIpv4(std::uint32_t ip_host_order);

/// Loopback proxy endpoints exposed on the client for an actively bridged remote host.
struct BridgedHostEndpoint {
    bool active = false;
    bool sibling_nat = false;
    bool is_wan = false;
    std::string address; // "127.0.0.1" when active
    std::uint16_t http_port = 0;
    std::uint16_t https_port = 0;
    std::uint16_t rtsp_port = 0;
    std::uint16_t rom_port = 0;
    std::string client_lan_ip; // Client's observed parent-LAN or WAN IPv4 for host UDP NAT punch
    std::string host_punch_ip; // Host's observed parent-LAN or WAN IPv4 for symmetric NAT punch
    double rtt_ms = -1.0;
};

/// Client-side listener accepting outbound reverse-bridge connections from EmuDEN hosts behind
/// a secondary NAT router (e.g. PC on BatCasa -> Odin on WifiPapis).
class ReverseHostBridge {
public:
    static ReverseHostBridge& Global();

    explicit ReverseHostBridge(std::uint16_t udp_beacon_port = kEmudenClientBeaconPort,
                               std::uint16_t tcp_bridge_port = kEmudenReverseBridgePort,
                               std::uint16_t sibling_udp_port = kEmudenSiblingPunchPort);
    ~ReverseHostBridge();

    ReverseHostBridge(const ReverseHostBridge&) = delete;
    ReverseHostBridge& operator=(const ReverseHostBridge&) = delete;

    Status Start();
    void Stop();

    bool Running() const {
        return running_.load(std::memory_order_acquire);
    }
    std::uint16_t BeaconPort() const {
        return active_beacon_port_.load(std::memory_order_acquire);
    }
    std::uint16_t BridgePort() const {
        return active_bridge_port_.load(std::memory_order_acquire);
    }
    std::uint16_t SiblingPort() const {
        return active_sibling_port_.load(std::memory_order_acquire);
    }

    /// Configures Google Drive internet rendezvous using `data_dir` (same account as `emuden.sync.gdrive`).
    void ConfigureGoogleDrive(std::filesystem::path data_dir);

    /// Wakes the background Google Drive WAN discovery loop immediately.
    void TriggerWanDiscovery();

    /// Actively attempts to discover, knock, and punch a WAN bridge to `host` via Google Drive,
    /// blocking up to `timeout_ms` (run on a worker thread / Job).
    BridgedHostEndpoint ConnectHostViaWan(const HostProfile& host, int timeout_ms = 8000);

    /// True if `emuden.sync.gdrive` credentials are present locally for internet streaming.
    bool IsGoogleDriveReady() const;

    /// Sends one sibling-NAT punch probe directly to `target` (used by unit tests).
    void TriggerSiblingProbeToForTest(const pal::net::Address& target);

    /// Registers an authorized WAN target + token and sends WAN punches to `target` (used by tests).
    void RegisterWanHostForTest(const pal::net::Address& target, std::string wan_token);

    /// Host entries discovered via the reverse bridge (pointing at local `127.0.0.1` ports).
    std::vector<DiscoveredHost> ListDiscoveredHosts() const;

    /// Resolves local loopback endpoints if `host` (by `unique_id`, `id`, or `address`) is
    /// currently connected through the reverse bridge.
    BridgedHostEndpoint ResolveHost(const HostProfile& host) const;
    BridgedHostEndpoint ResolveByKey(std::string_view unique_id,
                                     std::string_view host_id,
                                     std::string_view address) const;

    void SetOnChange(std::function<void()> cb);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::uint16_t udp_beacon_port_ = kEmudenClientBeaconPort;
    std::uint16_t tcp_bridge_port_ = kEmudenReverseBridgePort;
    std::uint16_t sibling_udp_port_ = kEmudenSiblingPunchPort;
    std::atomic<bool> running_{false};
    std::atomic<std::uint16_t> active_beacon_port_{0};
    std::atomic<std::uint16_t> active_bridge_port_{0};
    std::atomic<std::uint16_t> active_sibling_port_{0};
};

/// Shorthand for `ReverseHostBridge::Global().ResolveHost(host)`.
BridgedHostEndpoint ResolveHostForBridge(const HostProfile& host);

} // namespace den::streaming
