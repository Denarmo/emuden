// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// DenWave (DWV1): EmuDEN's ultra-low-latency 4:4:4 temporal-wavelet video codec.
// Inspired by PyroWave's wavelet-based artifact-free design, extended with:
//   - Reversible integer YCoCg-R 4:4:4 (full chroma resolution for native text/UI sharpness)
//   - 3-level 2D CDF 5/3 integer lifting wavelet on 32x32 tiles (lossless LL3 prevents block seams)
//   - Temporal tile skip + 1-reference diamond motion compensation (0 B-frames, 0 lookahead)
//   - Cyclic intra-refresh sweep for fast packet-loss healing without periodic IDR spikes
//   - Parallel multi-slice zero-run Rice coding + closed-loop per-frame rate control

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace den::streaming {

enum class DenWavePixelOrder { Bgra, Rgba };

struct DenWaveConfig {
    int width = 1920;
    int height = 1080;
    int fps = 60;
    int target_bitrate_kbps = 80000;
    int threads = 0; // 0 = auto
    int fixed_q = -1; // >= 0 overrides rate control (0 = exact lossless, 1..32 = lossy)
    int intra_refresh_period = 30; // tiles refresh every N frames (0 = off)
};

struct DenWaveFrameStats {
    bool is_keyframe = false;
    int q_index = 1;
    int tiles_total = 0;
    int tiles_skipped = 0;
    int tiles_intra = 0;
    int tiles_delta = 0;
    int tiles_inter_mv = 0;
    std::size_t bytes = 0;
};

class DenWaveEncoder {
public:
    DenWaveEncoder();
    ~DenWaveEncoder();

    DenWaveEncoder(const DenWaveEncoder&) = delete;
    DenWaveEncoder& operator=(const DenWaveEncoder&) = delete;

    bool Init(const DenWaveConfig& cfg);
    void SetTargetBitrateKbps(int kbps);
    void ResetState();

    /// Encodes one full-resolution 4:4:4 BGRA or RGBA frame into `out_bitstream`.
    /// `stride_bytes` is the byte pitch per row (must be >= width * 4).
    bool EncodeFrame(const std::uint8_t* pixels,
                     int stride_bytes,
                     DenWavePixelOrder order,
                     bool force_keyframe,
                     std::vector<std::uint8_t>& out_bitstream,
                     DenWaveFrameStats* out_stats = nullptr);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

class DenWaveDecoder {
public:
    DenWaveDecoder();
    ~DenWaveDecoder();

    DenWaveDecoder(const DenWaveDecoder&) = delete;
    DenWaveDecoder& operator=(const DenWaveDecoder&) = delete;

    bool Init(int width, int height, int threads = 0);
    void Reset();

    /// Decodes one DWV1 frame into tightly-packed RGBA8 (`out_rgba`, width * height * 4 bytes).
    bool DecodeFrame(std::span<const std::uint8_t> bitstream,
                     int& out_width,
                     int& out_height,
                     std::vector<std::uint8_t>& out_rgba,
                     bool* out_is_keyframe = nullptr);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

/// Returns true if `bitstream` begins with the DWV1 header magic and marks keyframe.
bool IsDenWaveKeyframe(std::span<const std::uint8_t> bitstream);

} // namespace den::streaming
