// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Cross-platform hardware video (H.264 / HEVC / AV1) and Opus audio decoding
// for EmuDEN's Artemis / Moonlight / Apollo PC streaming client.

#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace den::pal::media {

enum class VideoCodec { H264, Hevc, Av1 };

enum class VideoPixelFormat { Nv12, I420 };

struct DecodedVideoFrame {
    int width = 0;
    int height = 0;
    VideoPixelFormat format = VideoPixelFormat::Nv12;
    std::uint64_t pts_us = 0;
    std::vector<std::uint8_t> y_plane;
    int y_stride = 0;
    std::vector<std::uint8_t> uv_plane; // Interleaved U/V for Nv12
    std::vector<std::uint8_t> u_plane;  // Planar U for I420
    std::vector<std::uint8_t> v_plane;  // Planar V for I420
    int uv_stride = 0;
};

class VideoDecoder {
public:
    static std::unique_ptr<VideoDecoder> Create(VideoCodec codec,
                                                int width,
                                                int height,
                                                std::string* error_out = nullptr);
    static std::unique_ptr<VideoDecoder> Create(VideoCodec codec,
                                                int width,
                                                int height,
                                                int target_fps,
                                                std::string* error_out = nullptr);

    virtual ~VideoDecoder() = default;
    virtual VideoCodec Codec() const = 0;
    /// Feeds one compressed frame (Annex B for H264/HEVC, OBU for AV1). Returns true when
    /// `out_frame` is populated with a newly decoded frame.
    /// If `input_accepted` is non-null, sets it to true when the bitstream was handed to the
    /// underlying decoder (false if input buffer queueing failed or the buffer was too small).
    virtual bool DecodeFrame(std::span<const std::uint8_t> bitstream,
                             std::uint64_t pts_us,
                             bool is_idr,
                             DecodedVideoFrame& out_frame,
                             bool* input_accepted = nullptr) = 0;
    virtual void Flush() = 0;
    virtual bool IsHardwareAccelerated() const = 0;
    virtual std::string BackendName() const = 0;
};

class OpusAudioDecoder {
public:
    static std::unique_ptr<OpusAudioDecoder> Create(int sample_rate = 48000,
                                                    int channels = 2,
                                                    std::string* error_out = nullptr);

    virtual ~OpusAudioDecoder() = default;
    /// Decodes one Opus packet into interleaved 48 kHz int16 PCM.
    virtual bool Decode(std::span<const std::uint8_t> opus_packet,
                        std::vector<std::int16_t>& out_pcm_interleaved) = 0;
    virtual void Flush() = 0;
    virtual std::string BackendName() const = 0;
};

} // namespace den::pal::media
