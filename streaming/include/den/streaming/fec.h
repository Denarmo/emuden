// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// nanors GF(256) Vandermonde Reed-Solomon FEC parity encoder/decoder matching Apollo & moonlight-common-c.

#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace den::streaming {

/// Generates `parity_count` GF(256) nanors parity shards over `data_shards` (each padded to max size).
std::vector<std::vector<std::uint8_t>> EncodeNanoRsParity(
    const std::vector<std::vector<std::uint8_t>>& data_shards,
    std::size_t parity_count);

/// Generates `parity_count` GF(256) nanors parity shards of length `shard_size` over span views.
std::vector<std::vector<std::uint8_t>> EncodeNanoRsParity(
    std::span<const std::span<const std::uint8_t>> data_shards,
    std::size_t shard_size,
    std::size_t parity_count);

/// Recovers missing `data_shards` in place from available `data_shards` + `parity_shards`.
bool RecoverNanoRsDataShards(std::vector<std::vector<std::uint8_t>>& data_shards,
                             std::vector<bool>& data_present,
                             const std::vector<std::vector<std::uint8_t>>& parity_shards,
                             const std::vector<bool>& parity_present);

} // namespace den::streaming
