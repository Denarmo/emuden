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

enum class VideoPixelFormat { Nv12, I420, Rgba8, HardwareBuffer };

/// Reference-counted owner for a platform hardware video buffer (e.g. Android AImage/AHardwareBuffer).
struct HwFrameOwner {
    virtual ~HwFrameOwner() = default;
    /// Transfers ownership of the acquire sync fence fd (-1 if none or already taken).
    virtual int TakeAcquireFenceFd() {
        return -1;
    }
};

struct HwFrameRef {
    void* native_handle = nullptr; // AHardwareBuffer* on Android
    int buffer_width = 0;
    int buffer_height = 0;
    int crop_left = 0;
    int crop_top = 0;
    int crop_right = 0;
    int crop_bottom = 0;
    std::shared_ptr<HwFrameOwner> owner;
};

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
    std::vector<std::uint8_t> rgba_plane; // Tightly packed RGBA8 for 4:4:4 codecs (DenWave)
    HwFrameRef hw;

    bool HasData() const {
        switch (format) {
        case VideoPixelFormat::HardwareBuffer:
            return hw.native_handle != nullptr && hw.owner != nullptr;
        case VideoPixelFormat::Rgba8:
            return !rgba_plane.empty();
        case VideoPixelFormat::Nv12:
        case VideoPixelFormat::I420:
            return !y_plane.empty();
        }
        return false;
    }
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
    /// Pops a single already-decoded frame without queueing new input, waiting up to `timeout_us`.
    virtual bool TryPopDecodedFrame(DecodedVideoFrame& out_frame, int timeout_us) {
        (void)out_frame;
        (void)timeout_us;
        return false;
    }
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
