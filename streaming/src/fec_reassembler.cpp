// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "den/streaming/fec_reassembler.h"

#include <algorithm>
#include <array>

namespace den::streaming {

namespace {

// GF(2^8) tables with primitive polynomial x^8 + x^4 + x^3 + x^2 + 1 (0x11D).
struct GfTables {
    std::array<std::uint8_t, 512> exp{};
    std::array<std::uint8_t, 256> log{};

    GfTables() {
        int x = 1;
        for (int i = 0; i < 255; ++i) {
            exp[static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(x);
            log[static_cast<std::size_t>(x)] = static_cast<std::uint8_t>(i);
            x <<= 1;
            if (x & 0x100) {
                x ^= 0x11D;
            }
        }
        for (int i = 255; i < 512; ++i) {
            exp[static_cast<std::size_t>(i)] = exp[static_cast<std::size_t>(i - 255)];
        }
        log[0] = 0;
    }
};

const GfTables& Gf() {
    static const GfTables tables;
    return tables;
}

inline std::uint8_t GfMul(std::uint8_t a, std::uint8_t b) {
    if (a == 0 || b == 0) {
        return 0;
    }
    const auto& t = Gf();
    return t.exp[static_cast<std::size_t>(t.log[a]) + static_cast<std::size_t>(t.log[b])];
}

inline std::uint8_t GfInv(std::uint8_t a) {
    if (a == 0) {
        return 0;
    }
    const auto& t = Gf();
    return t.exp[255u - static_cast<std::size_t>(t.log[a])];
}

// Cauchy coefficient C[r][c] = 1 / ((data_count + r) ^ c) in GF(256).
// Every square submatrix of a Cauchy matrix is guaranteed invertible when data + parity <= 255.
inline std::uint8_t CauchyCoeff(std::size_t data_count, std::size_t parity_row, std::size_t data_col) {
    const auto x = static_cast<std::uint8_t>(data_count + parity_row);
    const auto y = static_cast<std::uint8_t>(data_col);
    return GfInv(static_cast<std::uint8_t>(x ^ y));
}

void GfMulAddSlice(std::vector<std::uint8_t>& dst, const std::vector<std::uint8_t>& src, std::uint8_t coeff) {
    if (coeff == 0 || src.empty()) {
        return;
    }
    const std::size_t n = std::min(dst.size(), src.size());
    if (coeff == 1) {
        for (std::size_t i = 0; i < n; ++i) {
            dst[i] ^= src[i];
        }
        return;
    }
    const auto& t = Gf();
    const std::size_t log_c = t.log[coeff];
    for (std::size_t i = 0; i < n; ++i) {
        const std::uint8_t s = src[i];
        if (s != 0) {
            dst[i] ^= t.exp[static_cast<std::size_t>(t.log[s]) + log_c];
        }
    }
}

bool InvertGfMatrix(std::vector<std::vector<std::uint8_t>>& mat) {
    const std::size_t n = mat.size();
    std::vector<std::vector<std::uint8_t>> inv(n, std::vector<std::uint8_t>(n, 0));
    for (std::size_t i = 0; i < n; ++i) {
        inv[i][i] = 1;
    }

    for (std::size_t col = 0; col < n; ++col) {
        std::size_t pivot = col;
        while (pivot < n && mat[pivot][col] == 0) {
            ++pivot;
        }
        if (pivot == n) {
            return false;
        }
        if (pivot != col) {
            std::swap(mat[pivot], mat[col]);
            std::swap(inv[pivot], inv[col]);
        }
        const std::uint8_t inv_diag = GfInv(mat[col][col]);
        for (std::size_t j = 0; j < n; ++j) {
            mat[col][j] = GfMul(mat[col][j], inv_diag);
            inv[col][j] = GfMul(inv[col][j], inv_diag);
        }
        for (std::size_t row = 0; row < n; ++row) {
            if (row == col || mat[row][col] == 0) {
                continue;
            }
            const std::uint8_t factor = mat[row][col];
            for (std::size_t j = 0; j < n; ++j) {
                mat[row][j] ^= GfMul(factor, mat[col][j]);
                inv[row][j] ^= GfMul(factor, inv[col][j]);
            }
        }
    }
    mat = std::move(inv);
    return true;
}

} // namespace

std::vector<std::vector<std::uint8_t>> EncodeFecParity(const std::vector<std::vector<std::uint8_t>>& data_shards,
                                                       std::size_t parity_count) {
    const std::size_t k = data_shards.size();
    if (k == 0 || parity_count == 0 || k + parity_count > 255) {
        return {};
    }
    std::size_t shard_size = 0;
    for (const auto& s : data_shards) {
        shard_size = std::max(shard_size, s.size());
    }
    std::vector<std::vector<std::uint8_t>> parity(parity_count, std::vector<std::uint8_t>(shard_size, 0));
    for (std::size_t r = 0; r < parity_count; ++r) {
        for (std::size_t c = 0; c < k; ++c) {
            const std::uint8_t coeff = CauchyCoeff(k, r, c);
            GfMulAddSlice(parity[r], data_shards[c], coeff);
        }
    }
    return parity;
}

bool RecoverFecDataShards(std::vector<std::vector<std::uint8_t>>& data_shards,
                          std::vector<bool>& data_present,
                          const std::vector<std::vector<std::uint8_t>>& parity_shards,
                          const std::vector<bool>& parity_present) {
    const std::size_t k = data_shards.size();
    const std::size_t m = parity_shards.size();
    if (k == 0 || data_present.size() != k || parity_present.size() != m || k + m > 255) {
        return false;
    }

    std::vector<std::size_t> missing_data;
    std::vector<std::size_t> present_data;
    std::size_t shard_size = 0;
    for (std::size_t c = 0; c < k; ++c) {
        if (data_present[c]) {
            present_data.push_back(c);
            shard_size = std::max(shard_size, data_shards[c].size());
        } else {
            missing_data.push_back(c);
        }
    }
    if (missing_data.empty()) {
        return true;
    }

    std::vector<std::size_t> usable_parity;
    for (std::size_t r = 0; r < m && usable_parity.size() < missing_data.size(); ++r) {
        if (parity_present[r]) {
            usable_parity.push_back(r);
            shard_size = std::max(shard_size, parity_shards[r].size());
        }
    }
    if (usable_parity.size() < missing_data.size()) {
        return false;
    }

    const std::size_t num_missing = missing_data.size();
    std::vector<std::vector<std::uint8_t>> rhs(num_missing, std::vector<std::uint8_t>(shard_size, 0));
    std::vector<std::vector<std::uint8_t>> submatrix(num_missing, std::vector<std::uint8_t>(num_missing, 0));

    for (std::size_t i = 0; i < num_missing; ++i) {
        const std::size_t p_row = usable_parity[i];
        std::copy(parity_shards[p_row].begin(), parity_shards[p_row].end(), rhs[i].begin());
        for (const std::size_t c : present_data) {
            GfMulAddSlice(rhs[i], data_shards[c], CauchyCoeff(k, p_row, c));
        }
        for (std::size_t j = 0; j < num_missing; ++j) {
            submatrix[i][j] = CauchyCoeff(k, p_row, missing_data[j]);
        }
    }

    if (!InvertGfMatrix(submatrix)) {
        return false;
    }

    for (std::size_t i = 0; i < num_missing; ++i) {
        const std::size_t target_idx = missing_data[i];
        data_shards[target_idx].assign(shard_size, 0);
        for (std::size_t j = 0; j < num_missing; ++j) {
            GfMulAddSlice(data_shards[target_idx], rhs[j], submatrix[i][j]);
        }
        data_present[target_idx] = true;
    }
    return true;
}

FecReassembler::FecReassembler(std::uint32_t max_reorder_frames)
    : max_reorder_frames_(std::max<std::uint32_t>(1, max_reorder_frames)) {}

void FecReassembler::Reset() {
    has_last_emitted_ = false;
    last_emitted_frame_ = 0;
    highest_frame_seen_ = 0;
    has_last_seq_ = false;
    last_sequence_ = 0;
    slots_.clear();
    stats_ = {};
}

ReassemblerOutput FecReassembler::PushPacket(const VideoPacket& packet) {
    ReassemblerOutput out;
    if (packet.total_data_packets == 0 ||
        static_cast<std::size_t>(packet.total_data_packets) + packet.total_parity_packets > 255) {
        return out;
    }
    const std::uint16_t total = static_cast<std::uint16_t>(packet.total_data_packets + packet.total_parity_packets);
    if (packet.packet_index >= total) {
        return out;
    }

    ++stats_.packets_received;
    if (has_last_seq_) {
        const auto diff = static_cast<std::int16_t>(packet.sequence_number - last_sequence_);
        if (diff < 0) {
            ++stats_.packets_reordered;
        } else {
            last_sequence_ = packet.sequence_number;
        }
    } else {
        has_last_seq_ = true;
        last_sequence_ = packet.sequence_number;
    }

    if (has_last_emitted_ && packet.frame_index <= last_emitted_frame_) {
        ++stats_.packets_duplicate;
        return out;
    }

    if (packet.frame_index > highest_frame_seen_) {
        highest_frame_seen_ = packet.frame_index;
    }

    auto [it, inserted] = slots_.try_emplace(packet.frame_index);
    FrameSlot& slot = it->second;
    if (inserted) {
        slot.frame_index = packet.frame_index;
        slot.timestamp_us = packet.timestamp_us;
        slot.data_count = packet.total_data_packets;
        slot.parity_count = packet.total_parity_packets;
        slot.is_idr = packet.is_idr;
        slot.data_shards.resize(slot.data_count);
        slot.data_present.assign(slot.data_count, false);
        slot.parity_shards.resize(slot.parity_count);
        slot.parity_present.assign(slot.parity_count, false);
    }
    if (packet.is_idr) {
        slot.is_idr = true;
    }
    if (!slot.has_first_seq && packet.packet_index == 0) {
        slot.first_sequence = packet.sequence_number;
        slot.has_first_seq = true;
    }

    if (packet.packet_index < slot.data_count) {
        if (slot.data_present[packet.packet_index]) {
            ++stats_.packets_duplicate;
            return out;
        }
        slot.data_shards[packet.packet_index] = packet.payload;
        slot.data_present[packet.packet_index] = true;
        slot.max_shard_size = std::max(slot.max_shard_size, packet.payload.size());
        ++slot.data_received;
    } else {
        const std::size_t p_idx = packet.packet_index - slot.data_count;
        if (p_idx >= slot.parity_count || slot.parity_present[p_idx]) {
            ++stats_.packets_duplicate;
            return out;
        }
        slot.parity_shards[p_idx] = packet.payload;
        slot.parity_present[p_idx] = true;
        slot.max_shard_size = std::max(slot.max_shard_size, packet.payload.size());
        ++slot.parity_received;
    }

    // Attempt in-order completion from the oldest queued frame forward.
    while (!slots_.empty()) {
        auto oldest = slots_.begin();
        if (TryComplete(oldest->second, out)) {
            slots_.erase(oldest);
            continue;
        }
        // If newer frames have moved past the reorder window, drop the stale incomplete frame
        // and request NACK + IDR recovery immediately.
        if (highest_frame_seen_ > oldest->first + max_reorder_frames_) {
            const FrameSlot& stale = oldest->second;
            ++stats_.frames_dropped_unrecoverable;
            ++stats_.idr_requests;
            out.needs_idr = true;
            if (stale.has_first_seq) {
                for (std::uint16_t i = 0; i < stale.data_count; ++i) {
                    if (!stale.data_present[i]) {
                        out.nack_sequences.push_back(static_cast<std::uint16_t>(stale.first_sequence + i));
                    }
                }
            }
            has_last_emitted_ = true;
            last_emitted_frame_ = oldest->first;
            slots_.erase(oldest);
            continue;
        }
        break;
    }

    return out;
}

ReassemblerOutput FecReassembler::FlushStale(std::uint32_t latest_frame_index) {
    ReassemblerOutput out;
    if (latest_frame_index > highest_frame_seen_) {
        highest_frame_seen_ = latest_frame_index;
    }
    while (!slots_.empty()) {
        auto oldest = slots_.begin();
        if (TryComplete(oldest->second, out)) {
            slots_.erase(oldest);
            continue;
        }
        if (highest_frame_seen_ >= oldest->first + max_reorder_frames_) {
            const FrameSlot& stale = oldest->second;
            ++stats_.frames_dropped_unrecoverable;
            ++stats_.idr_requests;
            out.needs_idr = true;
            if (stale.has_first_seq) {
                for (std::uint16_t i = 0; i < stale.data_count; ++i) {
                    if (!stale.data_present[i]) {
                        out.nack_sequences.push_back(static_cast<std::uint16_t>(stale.first_sequence + i));
                    }
                }
            }
            has_last_emitted_ = true;
            last_emitted_frame_ = oldest->first;
            slots_.erase(oldest);
            continue;
        }
        break;
    }
    return out;
}

bool FecReassembler::TryComplete(FrameSlot& slot, ReassemblerOutput& out) {
    if (slot.data_received == slot.data_count) {
        EmitCompleted(slot, false, 0, out);
        return true;
    }
    const std::size_t missing = slot.data_count - slot.data_received;
    if (missing <= slot.parity_received) {
        if (RecoverFecDataShards(slot.data_shards, slot.data_present, slot.parity_shards, slot.parity_present)) {
            stats_.packets_recovered_fec += missing;
            EmitCompleted(slot, true, static_cast<int>(missing), out);
            return true;
        }
    }
    return false;
}

void FecReassembler::EmitCompleted(FrameSlot& slot, bool recovered, int recovered_count, ReassemblerOutput& out) {
    AssembledFrame frame;
    frame.frame_index = slot.frame_index;
    frame.timestamp_us = slot.timestamp_us;
    frame.is_idr = slot.is_idr;
    frame.recovered_via_fec = recovered;
    frame.recovered_packets = recovered_count;
    std::size_t total_bytes = 0;
    for (const auto& shard : slot.data_shards) {
        total_bytes += shard.size();
    }
    frame.data.reserve(total_bytes);
    for (const auto& shard : slot.data_shards) {
        frame.data.insert(frame.data.end(), shard.begin(), shard.end());
    }
    ++stats_.frames_completed;
    has_last_emitted_ = true;
    last_emitted_frame_ = slot.frame_index;
    out.frames.push_back(std::move(frame));
}

} // namespace den::streaming
