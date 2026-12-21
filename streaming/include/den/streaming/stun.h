// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Lightweight RFC 5389 STUN Binding client for discovering the NAT-mapped public IPv4 address
// and UDP port of an already-bound socket (used by both EmuDEN Host and guest clients).

#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "den/platform/net.h"

namespace den::streaming {

constexpr std::uint32_t kStunMagicCookie = 0x2112A442u;
constexpr std::uint16_t kStunBindingRequest = 0x0001u;
constexpr std::uint16_t kStunBindingSuccess = 0x0101u;

using StunTransactionId = std::array<std::uint8_t, 12>;

struct StunServerSpec {
    std::string host;
    std::uint16_t port = 3478;
};

struct StunMappedAddress {
    std::uint32_t ip = 0; // host byte order
    std::uint16_t port = 0;
    std::string ip_string;
};

struct StunProbeResult {
    bool ok = false;
    StunMappedAddress mapped;
    bool symmetric_nat = false; // true when two STUN servers observe different external ports
};

/// Generates a random 96-bit RFC 5389 STUN transaction ID.
StunTransactionId GenerateStunTransactionId();

/// Builds a 20-byte RFC 5389 STUN Binding Request packet.
std::array<std::uint8_t, 20> BuildStunBindingRequest(const StunTransactionId& txn_id);

/// Builds a minimal RFC 5389 STUN Binding Success Response with XOR-MAPPED-ADDRESS (for tests).
std::vector<std::uint8_t> BuildStunBindingResponse(const StunTransactionId& txn_id,
                                                   std::uint32_t mapped_ip_host_order,
                                                   std::uint16_t mapped_port,
                                                   bool xor_mapped = true);

/// Fast check: true when `packet` carries the RFC 5389 STUN header & magic cookie.
bool IsStunPacket(std::span<const std::uint8_t> packet);

/// Parses an RFC 5389 STUN Binding Success Response and extracts IPv4 `XOR-MAPPED-ADDRESS`
/// (preferred) or `MAPPED-ADDRESS`. If `expected_txn` is non-null, transaction IDs must match.
bool ParseStunBindingResponse(std::span<const std::uint8_t> packet,
                              const StunTransactionId* expected_txn,
                              StunMappedAddress& out);

/// Default public STUN servers (Google + Cloudflare).
std::vector<StunServerSpec> DefaultStunServers();

/// Resolves STUN server hostnames to IPv4 `pal::net::Address` entries (cached briefly).
std::vector<pal::net::Address> ResolveStunServerAddresses(
    std::span<const StunServerSpec> specs = {});

/// Probes STUN using `sock` directly so the returned external `ip:port` reflects the exact
/// NAT mapping of `sock`. Any non-STUN datagrams received during the probe can be collected
/// in `deferred_non_stun` instead of being dropped.
StunProbeResult ProbeStunOnUdpSocket(
    pal::net::UdpSocket& sock,
    int timeout_ms = 600,
    std::span<const pal::net::Address> servers = {},
    std::vector<pal::net::UdpSocket::Datagram>* deferred_non_stun = nullptr);

} // namespace den::streaming
