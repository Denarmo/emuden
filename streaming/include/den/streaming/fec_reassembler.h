// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// RTP / Moonlight video packet depacketizer, jitter-aware reorder buffer, and
// GF(256) Cauchy Reed-Solomon FEC parity encoder/decoder with NACK & IDR triggers.

#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <optional>
#include <vector>

namespace den::streaming {

struct VideoPacket {
    std::uint32_t frame_index = 0;
    std::uint16_t packet_index = 0;        // 0 .. data_packets-1 = data, data_packets .. total-1 = parity
    std::uint16_t total_data_packets = 1;  // K (1..200)
    std::uint16_t total_parity_packets = 0;// M (0..55, K + M <= 255)
    std::uint16_t sequence_number = 0;     // RTP sequence for NACK reporting
    std::uint64_t timestamp_us = 0;
    bool is_idr = false;
    std::vector<std::uint8_t> payload;
};

struct AssembledFrame {
    std::uint32_t frame_index = 0;
    std::uint64_t timestamp_us = 0;
    bool is_idr = false;
    bool recovered_via_fec = false;
    int recovered_packets = 0;
    std::vector<std::uint8_t> data;
};

struct ReassemblerStats {
    std::uint64_t packets_received = 0;
    std::uint64_t packets_duplicate = 0;
    std::uint64_t packets_reordered = 0;
    std::uint64_t packets_recovered_fec = 0;
    std::uint64_t frames_completed = 0;
    std::uint64_t frames_dropped_unrecoverable = 0;
    std::uint64_t idr_requests = 0;
};

struct ReassemblerOutput {
    std::vector<AssembledFrame> frames;
    bool needs_idr = false;
    std::vector<std::uint16_t> nack_sequences;
};

/// Systematic GF(256) Cauchy FEC parity generator: produces `parity_count` parity shards
/// of equal size (padded with zeros to the maximum data shard length).
/// Any up to `parity_count` missing data shards can be recovered.
std::vector<std::vector<std::uint8_t>> EncodeFecParity(const std::vector<std::vector<std::uint8_t>>& data_shards,
                                                       std::size_t parity_count);

/// Recovers missing data shards in-place using available data and parity shards.
/// `data_present[i]` indicates whether `data_shards[i]` arrived; `parity_present[j]` indicates
/// whether `parity_shards[j]` arrived. Returns true if all missing data shards were recovered.
bool RecoverFecDataShards(std::vector<std::vector<std::uint8_t>>& data_shards,
                          std::vector<bool>& data_present,
                          const std::vector<std::vector<std::uint8_t>>& parity_shards,
                          const std::vector<bool>& parity_present);

/// Reorders RTP/Moonlight video packets, recovers lost packets via GF(256) FEC parity,
/// emits completed video frames in order, and triggers NACK / IDR recovery on unrecoverable loss.
class FecReassembler {
public:
    /// `max_reorder_frames` controls how many newer frames can arrive before an incomplete older
    /// frame is finalized (dropped + IDR requested if parity is insufficient).
    explicit FecReassembler(std::uint32_t max_reorder_frames = 2);

    void Reset();
    ReassemblerOutput PushPacket(const VideoPacket& packet);

    /// Flushes frames older than `current_frame_index - max_reorder_frames` or timed out.
    ReassemblerOutput FlushStale(std::uint32_t latest_frame_index);

    const ReassemblerStats& Stats() const {
        return stats_;
    }

private:
    struct FrameSlot {
        std::uint32_t frame_index = 0;
        std::uint64_t timestamp_us = 0;
        std::uint16_t data_count = 0;
        std::uint16_t parity_count = 0;
        std::uint16_t first_sequence = 0;
        bool has_first_seq = false;
        bool is_idr = false;
        std::size_t max_shard_size = 0;
        std::vector<std::vector<std::uint8_t>> data_shards;
        std::vector<bool> data_present;
        std::vector<std::vector<std::uint8_t>> parity_shards;
        std::vector<bool> parity_present;
        std::size_t data_received = 0;
        std::size_t parity_received = 0;
    };

    bool TryComplete(FrameSlot& slot, ReassemblerOutput& out);
    void EmitCompleted(FrameSlot& slot, bool recovered, int recovered_count, ReassemblerOutput& out);

    std::uint32_t max_reorder_frames_ = 2;
    bool has_last_emitted_ = false;
    std::uint32_t last_emitted_frame_ = 0;
    std::uint32_t highest_frame_seen_ = 0;
    bool has_last_seq_ = false;
    std::uint16_t last_sequence_ = 0;
    std::map<std::uint32_t, FrameSlot> slots_;
    ReassemblerStats stats_;
};

} // namespace den::streaming
