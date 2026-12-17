// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "den/streaming/udp_reliable.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <utility>

namespace den::streaming {

namespace {

constexpr std::array<std::uint8_t, 4> kMagic{'E', 'D', 'R', '1'};
constexpr std::uint8_t kFlagData = 0x01;
constexpr std::uint8_t kFlagAck = 0x02;
constexpr std::uint8_t kFlagSyn = 0x04;
constexpr std::uint8_t kFlagRst = 0x08;
constexpr std::size_t kMaxInflightPackets = 96;
constexpr std::uint32_t kMaxReorderWindow = 256;

void AppendBe32(std::vector<std::uint8_t>& out, std::uint32_t v) {
    out.push_back(static_cast<std::uint8_t>((v >> 24) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 16) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>(v & 0xFFu));
}

std::uint32_t ReadBe32(const std::uint8_t* p) {
    return (static_cast<std::uint32_t>(p[0]) << 24) |
           (static_cast<std::uint32_t>(p[1]) << 16) |
           (static_cast<std::uint32_t>(p[2]) << 8) |
           static_cast<std::uint32_t>(p[3]);
}

} // namespace

UdpReliableLink::UdpReliableLink(std::uint32_t session_id) {
    Reset(session_id);
}

bool UdpReliableLink::IsReliablePacket(std::span<const std::uint8_t> dgram) {
    return dgram.size() >= kUdpReliableHeaderBytes &&
           std::memcmp(dgram.data(), kMagic.data(), kMagic.size()) == 0;
}

void UdpReliableLink::Reset(std::uint32_t session_id) {
    session_id_ = session_id != 0 ? session_id : 1u;
    next_tx_seq_ = 1;
    next_rx_seq_ = 1;
    tx_pending_.clear();
    tx_inflight_.clear();
    rx_bytes_.clear();
    rx_reorder_.clear();
    ack_needed_ = false;
    immediate_ack_ = false;
    unacked_rx_count_ = 0;
    ack_trigger_s_ = 0.0;
    last_tx_s_ = 0.0;
    srtt_ms_ = 4.0;
    has_rtt_sample_ = false;
}

void UdpReliableLink::QueueSend(std::span<const std::uint8_t> bytes) {
    tx_pending_.insert(tx_pending_.end(), bytes.begin(), bytes.end());
}

std::size_t UdpReliableLink::PendingSendBytes() const {
    std::size_t total = tx_pending_.size();
    for (const auto& [seq, chunk] : tx_inflight_) {
        total += chunk.payload.size();
    }
    return total;
}

std::uint32_t UdpReliableLink::ComputeSackBits() const {
    std::uint32_t bits = 0;
    for (int i = 0; i < 32; ++i) {
        const std::uint32_t s = next_rx_seq_ + 1u + static_cast<std::uint32_t>(i);
        if (rx_reorder_.find(s) != rx_reorder_.end()) {
            bits |= (1u << i);
        }
    }
    return bits;
}

std::vector<std::uint8_t> UdpReliableLink::EncodePacket(std::uint8_t flags,
                                                        std::uint32_t seq,
                                                        std::span<const std::uint8_t> payload) const {
    std::vector<std::uint8_t> out;
    out.reserve(kUdpReliableHeaderBytes + payload.size());
    out.insert(out.end(), kMagic.begin(), kMagic.end());
    out.push_back(flags);
    out.push_back(0);
    out.push_back(0);
    out.push_back(0);
    AppendBe32(out, seq);
    AppendBe32(out, next_rx_seq_ - 1u);
    AppendBe32(out, ComputeSackBits());
    AppendBe32(out, session_id_);
    out.insert(out.end(), payload.begin(), payload.end());
    return out;
}

bool UdpReliableLink::OnDatagram(std::span<const std::uint8_t> dgram, double now_s) {
    if (!IsReliablePacket(dgram)) {
        return true;
    }
    const std::uint8_t flags = dgram[4];
    const std::uint32_t seq = ReadBe32(dgram.data() + 8);
    const std::uint32_t ack = ReadBe32(dgram.data() + 12);
    const std::uint32_t sack = ReadBe32(dgram.data() + 16);
    const std::uint32_t sid = ReadBe32(dgram.data() + 20);
    if (sid != 0 && sid != session_id_) {
        return false;
    }
    if ((flags & kFlagRst) != 0) {
        return false;
    }

    // 1. Process cumulative ACK + 32-packet SACK bitmask.
    if ((flags & kFlagAck) != 0 || ack > 0 || sack != 0) {
        double sample_ms = -1.0;
        for (auto it = tx_inflight_.begin(); it != tx_inflight_.end() && it->first <= ack;) {
            if (!it->second.retransmitted && now_s >= it->second.first_sent_s) {
                sample_ms = (now_s - it->second.first_sent_s) * 1000.0;
            }
            it = tx_inflight_.erase(it);
        }
        std::uint32_t highest_sacked = ack;
        if (sack != 0) {
            for (int i = 0; i < 32; ++i) {
                if ((sack & (1u << i)) == 0) {
                    continue;
                }
                const std::uint32_t s = ack + 2u + static_cast<std::uint32_t>(i);
                highest_sacked = std::max(highest_sacked, s);
                if (auto it = tx_inflight_.find(s); it != tx_inflight_.end()) {
                    if (!it->second.retransmitted && now_s >= it->second.first_sent_s) {
                        sample_ms = (now_s - it->second.first_sent_s) * 1000.0;
                    }
                    tx_inflight_.erase(it);
                }
            }
            for (auto& [s, chunk] : tx_inflight_) {
                if (s < highest_sacked) {
                    ++chunk.fast_retx_hits;
                }
            }
        }
        if (sample_ms >= 0.0) {
            sample_ms = std::clamp(sample_ms, 0.2, 500.0);
            srtt_ms_ = has_rtt_sample_ ? (srtt_ms_ * 0.8 + sample_ms * 0.2) : sample_ms;
            has_rtt_sample_ = true;
        }
    }

    // 2. Process payload DATA chunk.
    if ((flags & kFlagData) != 0 && seq > 0) {
        const auto payload = dgram.subspan(kUdpReliableHeaderBytes);
        if (!ack_needed_) {
            ack_needed_ = true;
            ack_trigger_s_ = now_s;
        }
        ++unacked_rx_count_;
        if (seq < next_rx_seq_) {
            immediate_ack_ = true; // Peer missed our prior ACK and retransmitted
        } else if (seq < next_rx_seq_ + kMaxReorderWindow) {
            if (seq == next_rx_seq_) {
                rx_bytes_.insert(rx_bytes_.end(), payload.begin(), payload.end());
                ++next_rx_seq_;
                for (auto it = rx_reorder_.find(next_rx_seq_); it != rx_reorder_.end();
                     it = rx_reorder_.find(next_rx_seq_)) {
                    rx_bytes_.insert(rx_bytes_.end(), it->second.begin(), it->second.end());
                    rx_reorder_.erase(it);
                    ++next_rx_seq_;
                }
            } else {
                rx_reorder_.try_emplace(seq, payload.begin(), payload.end());
                immediate_ack_ = true;
            }
        }
    } else if ((flags & kFlagSyn) != 0) {
        ack_needed_ = true;
        immediate_ack_ = true;
        ack_trigger_s_ = now_s;
    }

    return true;
}

std::vector<std::uint8_t> UdpReliableLink::TakeReceived() {
    std::vector<std::uint8_t> out;
    out.swap(rx_bytes_);
    return out;
}

std::vector<std::vector<std::uint8_t>> UdpReliableLink::PollOutgoing(double now_s) {
    std::vector<std::vector<std::uint8_t>> out;
    const double rto_s = std::clamp((srtt_ms_ * 2.5) / 1000.0, 0.025, 0.35);

    // 1. Retransmit SACK-gap or RTO-expired packets first (bounded burst).
    std::size_t retx_budget = 32;
    for (auto& [seq, chunk] : tx_inflight_) {
        if (retx_budget == 0) {
            break;
        }
        const bool gap_retx = chunk.fast_retx_hits >= 2 && (now_s - chunk.last_sent_s >= 0.008);
        const bool timeout_retx = (now_s - chunk.last_sent_s) >= rto_s;
        if (gap_retx || timeout_retx) {
            chunk.last_sent_s = now_s;
            chunk.fast_retx_hits = 0;
            chunk.retransmitted = true;
            out.push_back(EncodePacket(kFlagData | kFlagAck, seq, chunk.payload));
            --retx_budget;
        }
    }

    // 2. Emit fresh DATA segments up to congestion/flow window.
    while (tx_inflight_.size() < kMaxInflightPackets && !tx_pending_.empty()) {
        const std::size_t take = std::min(kUdpReliableMaxPayloadBytes, tx_pending_.size());
        InflightChunk chunk;
        chunk.payload.resize(take);
        for (std::size_t i = 0; i < take; ++i) {
            chunk.payload[i] = tx_pending_.front();
            tx_pending_.pop_front();
        }
        chunk.first_sent_s = now_s;
        chunk.last_sent_s = now_s;
        const std::uint32_t seq = next_tx_seq_++;
        out.push_back(EncodePacket(kFlagData | kFlagAck, seq, chunk.payload));
        tx_inflight_.emplace(seq, std::move(chunk));
    }

    // 3. Emit standalone ACK if we received data not already acknowledged by an outgoing DATA packet,
    // or a 4s NAT keepalive ACK when idle.
    const bool ack_due = ack_needed_ && (immediate_ack_ || unacked_rx_count_ >= 4 || !rx_reorder_.empty() ||
                                         (now_s - ack_trigger_s_) >= 0.004);
    const bool keepalive_due = (last_tx_s_ > 0.0) && (now_s - last_tx_s_ >= 4.0);
    if (!out.empty()) {
        ack_needed_ = false;
        immediate_ack_ = false;
        unacked_rx_count_ = 0;
        last_tx_s_ = now_s;
    } else if (ack_due || keepalive_due) {
        out.push_back(EncodePacket(kFlagAck, 0, {}));
        ack_needed_ = false;
        immediate_ack_ = false;
        unacked_rx_count_ = 0;
        last_tx_s_ = now_s;
    }

    return out;
}

std::vector<std::uint8_t> UdpReliableLink::BuildRstPacket() const {
    return EncodePacket(kFlagRst, 0, {});
}

} // namespace den::streaming
