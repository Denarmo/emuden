// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Lightweight SACK-capable reliable byte-stream layer over UDP datagrams for cross-NAT
// EmuDEN reverse bridges (control/HTTP/HTTPS/RTSP/LAN-ROM). Live video, audio, and ENet
// input bypass this layer and flow on direct punched UDP sockets.

#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <span>
#include <vector>

namespace den::streaming {

constexpr std::size_t kUdpReliableHeaderBytes = 24;
constexpr std::size_t kUdpReliableMaxPayloadBytes = 1200;

class UdpReliableLink {
public:
    explicit UdpReliableLink(std::uint32_t session_id = 1);

    static bool IsReliablePacket(std::span<const std::uint8_t> dgram);

    void Reset(std::uint32_t session_id);
    std::uint32_t SessionId() const {
        return session_id_;
    }

    /// Appends bytes to the reliable outbound stream.
    void QueueSend(std::span<const std::uint8_t> bytes);

    std::size_t PendingSendBytes() const;

    /// Processes an incoming `EDR1` datagram. Returns `false` if RST or session mismatch.
    bool OnDatagram(std::span<const std::uint8_t> dgram, double now_s);

    /// Takes all newly arrived contiguous inbound stream bytes.
    std::vector<std::uint8_t> TakeReceived();

    /// Produces UDP datagrams ready to transmit (new DATA, SACK/RTO retransmits, ACKs, keepalive).
    std::vector<std::vector<std::uint8_t>> PollOutgoing(double now_s);

    std::vector<std::uint8_t> BuildRstPacket() const;

    double RttMs() const {
        return srtt_ms_;
    }

private:
    struct InflightChunk {
        std::vector<std::uint8_t> payload;
        double first_sent_s = 0.0;
        double last_sent_s = 0.0;
        int fast_retx_hits = 0;
        bool retransmitted = false;
    };

    std::uint32_t ComputeSackBits() const;
    std::vector<std::uint8_t> EncodePacket(std::uint8_t flags,
                                           std::uint32_t seq,
                                           std::span<const std::uint8_t> payload) const;

    std::uint32_t session_id_ = 1;
    std::uint32_t next_tx_seq_ = 1;
    std::uint32_t next_rx_seq_ = 1;

    std::deque<std::uint8_t> tx_pending_;
    std::map<std::uint32_t, InflightChunk> tx_inflight_;

    std::vector<std::uint8_t> rx_bytes_;
    std::map<std::uint32_t, std::vector<std::uint8_t>> rx_reorder_;

    bool ack_needed_ = false;
    bool immediate_ack_ = false;
    int unacked_rx_count_ = 0;
    double ack_trigger_s_ = 0.0;
    double last_tx_s_ = 0.0;
    double srtt_ms_ = 4.0;
    bool has_rtt_sample_ = false;
};

} // namespace den::streaming
