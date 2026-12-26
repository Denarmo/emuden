// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "den/streaming/fec.h"

#include <algorithm>
#include <array>

namespace den::streaming {

namespace {

// --- nanors GF(256) Vandermonde RS tables (0x11D primitive polynomial) ---------------------------

struct NanoRsGfTables {
    std::array<std::uint8_t, 512> exp{};
    std::array<std::uint8_t, 256> log{};
    std::array<std::uint8_t, 256> inv{};
    std::array<std::array<std::uint8_t, 256>, 256> mul{};

    NanoRsGfTables() {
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
        inv[0] = 0;
        for (int a = 1; a < 256; ++a) {
            inv[static_cast<std::size_t>(a)] = exp[255u - static_cast<std::size_t>(log[a])];
        }
        for (int a = 1; a < 256; ++a) {
            const std::size_t log_a = log[static_cast<std::size_t>(a)];
            for (int b = 1; b < 256; ++b) {
                mul[static_cast<std::size_t>(a)][static_cast<std::size_t>(b)] =
                    exp[log_a + log[static_cast<std::size_t>(b)]];
            }
        }
    }
};

const NanoRsGfTables& RsGf() {
    static const NanoRsGfTables t;
    return t;
}

std::uint8_t RsMul(std::uint8_t a, std::uint8_t b) {
    return RsGf().mul[a][b];
}

// Matches nanors/rs.c: p[j * ds + i] = GF2_8_INV[(ps + i) ^ j]
std::uint8_t NanoRsCoeff(std::size_t parity_count, std::size_t parity_row, std::size_t data_col) {
    const auto idx = static_cast<std::uint8_t>((parity_count + data_col) ^ parity_row);
    return RsGf().inv[idx];
}

void RsMulAddSpan(std::vector<std::uint8_t>& dst, std::span<const std::uint8_t> src, std::uint8_t coeff) {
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
    const auto& row = RsGf().mul[coeff];
    for (std::size_t i = 0; i < n; ++i) {
        dst[i] ^= row[src[i]];
    }
}

bool InvertRsMatrix(std::vector<std::vector<std::uint8_t>>& mat) {
    const std::size_t n = mat.size();
    std::vector<std::vector<std::uint8_t>> inv(n, std::vector<std::uint8_t>(n, 0));
    for (std::size_t i = 0; i < n; ++i) {
        inv[i][i] = 1;
    }
    const auto& t = RsGf();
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
        const std::uint8_t inv_diag = t.inv[mat[col][col]];
        for (std::size_t j = 0; j < n; ++j) {
            mat[col][j] = RsMul(mat[col][j], inv_diag);
            inv[col][j] = RsMul(inv[col][j], inv_diag);
        }
        for (std::size_t row = 0; row < n; ++row) {
            if (row == col || mat[row][col] == 0) {
                continue;
            }
            const std::uint8_t f = mat[row][col];
            for (std::size_t j = 0; j < n; ++j) {
                mat[row][j] ^= RsMul(f, mat[col][j]);
                inv[row][j] ^= RsMul(f, inv[col][j]);
            }
        }
    }
    mat = std::move(inv);
    return true;
}

} // namespace

std::vector<std::vector<std::uint8_t>> EncodeNanoRsParity(
    std::span<const std::span<const std::uint8_t>> data_shards,
    std::size_t shard_size,
    std::size_t parity_count) {
    const std::size_t k = data_shards.size();
    if (k == 0 || parity_count == 0 || shard_size == 0 || k + parity_count > 255) {
        return {};
    }
    std::vector<std::vector<std::uint8_t>> parity(parity_count, std::vector<std::uint8_t>(shard_size, 0));
    for (std::size_t r = 0; r < parity_count; ++r) {
        for (std::size_t c = 0; c < k; ++c) {
            RsMulAddSpan(parity[r], data_shards[c], NanoRsCoeff(parity_count, r, c));
        }
    }
    return parity;
}

std::vector<std::vector<std::uint8_t>> EncodeNanoRsParity(
    const std::vector<std::vector<std::uint8_t>>& data_shards,
    std::size_t parity_count) {
    std::size_t shard_size = 0;
    std::vector<std::span<const std::uint8_t>> views;
    views.reserve(data_shards.size());
    for (const auto& s : data_shards) {
        shard_size = std::max(shard_size, s.size());
        views.emplace_back(s);
    }
    return EncodeNanoRsParity(views, shard_size, parity_count);
}

bool RecoverNanoRsDataShards(std::vector<std::vector<std::uint8_t>>& data_shards,
                             std::vector<bool>& data_present,
                             const std::vector<std::vector<std::uint8_t>>& parity_shards,
                             const std::vector<bool>& parity_present) {
    const std::size_t k = data_shards.size();
    const std::size_t m = parity_shards.size();
    if (k == 0 || data_present.size() != k || parity_present.size() != m || k + m > 255) {
        return false;
    }
    std::vector<std::size_t> missing;
    std::vector<std::size_t> present;
    std::size_t shard_size = 0;
    for (std::size_t c = 0; c < k; ++c) {
        if (data_present[c]) {
            present.push_back(c);
            shard_size = std::max(shard_size, data_shards[c].size());
        } else {
            missing.push_back(c);
        }
    }
    if (missing.empty()) {
        return true;
    }
    std::vector<std::size_t> usable_parity;
    for (std::size_t r = 0; r < m && usable_parity.size() < missing.size(); ++r) {
        if (parity_present[r]) {
            usable_parity.push_back(r);
            shard_size = std::max(shard_size, parity_shards[r].size());
        }
    }
    if (usable_parity.size() < missing.size()) {
        return false;
    }
    const std::size_t n = missing.size();
    std::vector<std::vector<std::uint8_t>> rhs(n, std::vector<std::uint8_t>(shard_size, 0));
    std::vector<std::vector<std::uint8_t>> sub(n, std::vector<std::uint8_t>(n, 0));
    for (std::size_t i = 0; i < n; ++i) {
        const std::size_t p_row = usable_parity[i];
        std::copy(parity_shards[p_row].begin(), parity_shards[p_row].end(), rhs[i].begin());
        for (const std::size_t c : present) {
            RsMulAddSpan(rhs[i], data_shards[c], NanoRsCoeff(m, p_row, c));
        }
        for (std::size_t j = 0; j < n; ++j) {
            sub[i][j] = NanoRsCoeff(m, p_row, missing[j]);
        }
    }
    if (!InvertRsMatrix(sub)) {
        return false;
    }
    for (std::size_t i = 0; i < n; ++i) {
        const std::size_t target = missing[i];
        data_shards[target].assign(shard_size, 0);
        for (std::size_t j = 0; j < n; ++j) {
            RsMulAddSpan(data_shards[target], rhs[j], sub[i][j]);
        }
        data_present[target] = true;
    }
    return true;
}

} // namespace den::streaming
