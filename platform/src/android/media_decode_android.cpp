// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "den/platform/media_decode.h"

#include <media/NdkMediaCodec.h>
#include <media/NdkMediaError.h>
#include <media/NdkMediaFormat.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <mutex>

namespace den::pal::media {

namespace {

constexpr std::int32_t kColorFormatYuv420Planar = 19;
constexpr std::int32_t kColorFormatYuv420PackedPlanar = 20;
constexpr std::int32_t kColorFormatYuvP010 = 0x36; // 54: 10-bit semi-planar P010 (16-bit LE)
constexpr std::int32_t kColorFormatYuv420Flexible = 0x7F420888;
constexpr std::uint32_t kBufferFlagKeyFrame = 1;

const char* MimeForCodec(VideoCodec codec) {
    switch (codec) {
    case VideoCodec::H264:
        return "video/avc";
    case VideoCodec::Hevc:
        return "video/hevc";
    case VideoCodec::Av1:
        return "video/av01";
    }
    return "video/avc";
}

void AppendLe16(std::vector<std::uint8_t>& out, std::uint16_t v) {
    out.push_back(static_cast<std::uint8_t>(v & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFFu));
}

void AppendLe32(std::vector<std::uint8_t>& out, std::uint32_t v) {
    out.push_back(static_cast<std::uint8_t>(v & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 16) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 24) & 0xFFu));
}

void AppendLe64(std::vector<std::uint8_t>& out, std::uint64_t v) {
    for (int i = 0; i < 8; ++i) {
        out.push_back(static_cast<std::uint8_t>((v >> (i * 8)) & 0xFFu));
    }
}

class AndroidVideoDecoder final : public VideoDecoder {
public:
    AndroidVideoDecoder(VideoCodec codec, AMediaCodec* mc, int width, int height)
        : codec_(codec), mc_(mc), width_(width), height_(height) {
        RefreshOutputFormat();
    }

    ~AndroidVideoDecoder() override {
        std::lock_guard lock(mu_);
        if (mc_) {
            AMediaCodec_stop(mc_);
            AMediaCodec_delete(mc_);
            mc_ = nullptr;
        }
    }

    VideoCodec Codec() const override {
        return codec_;
    }

    bool DecodeFrame(std::span<const std::uint8_t> bitstream,
                     std::uint64_t pts_us,
                     bool is_idr,
                     DecodedVideoFrame& out_frame,
                     bool* input_accepted = nullptr) override {
        if (input_accepted) {
            *input_accepted = false;
        }
        if (!mc_ || bitstream.empty()) {
            return false;
        }
        std::lock_guard lock(mu_);

        bool got_frame = false;
        auto drain_outputs = [&](int64_t first_wait_us) {
            AMediaCodecBufferInfo info{};
            for (int attempt = 0; attempt < 8; ++attempt) {
                const int64_t wait_us = (attempt == 0) ? first_wait_us : 0;
                const ssize_t out_idx = AMediaCodec_dequeueOutputBuffer(mc_, &info, wait_us);
                if (out_idx == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
                    RefreshOutputFormat();
                    continue;
                }
                if (out_idx == AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED) {
                    continue;
                }
                if (out_idx < 0) {
                    break;
                }

                std::size_t buf_cap = 0;
                const std::uint8_t* raw =
                    AMediaCodec_getOutputBuffer(mc_, static_cast<std::size_t>(out_idx), &buf_cap);
                if (raw && info.size > 0 && static_cast<std::size_t>(info.offset) < buf_cap) {
                    const std::size_t avail = std::min<std::size_t>(
                        static_cast<std::size_t>(info.size), buf_cap - static_cast<std::size_t>(info.offset));
                    if (ExtractFrame(raw + info.offset, avail, static_cast<std::uint64_t>(info.presentationTimeUs),
                                     out_frame)) {
                        got_frame = true;
                    }
                }
                AMediaCodec_releaseOutputBuffer(mc_, static_cast<std::size_t>(out_idx), false);
            }
        };

        // Drain any already-decoded frames before requesting an input buffer so the codec cannot stall.
        drain_outputs(0);

        const int64_t in_wait_us = has_output_ ? 4000 : 8000;
        const int64_t out_wait_us = has_output_ ? 1500 : 4000;
        ssize_t in_idx = AMediaCodec_dequeueInputBuffer(mc_, in_wait_us);
        if (in_idx < 0) {
            drain_outputs(out_wait_us);
            in_idx = AMediaCodec_dequeueInputBuffer(mc_, in_wait_us);
        }
        if (in_idx >= 0) {
            std::size_t in_cap = 0;
            std::uint8_t* in_buf = AMediaCodec_getInputBuffer(mc_, static_cast<std::size_t>(in_idx), &in_cap);
            if (!in_buf || in_cap < bitstream.size()) {
                AMediaCodec_queueInputBuffer(mc_, static_cast<std::size_t>(in_idx), 0, 0, pts_us, 0);
                return got_frame;
            }
            std::memcpy(in_buf, bitstream.data(), bitstream.size());
            const std::uint32_t flags = is_idr ? kBufferFlagKeyFrame : 0u;
            const media_status_t qst =
                AMediaCodec_queueInputBuffer(mc_, static_cast<std::size_t>(in_idx), 0, bitstream.size(), pts_us, flags);
            if (input_accepted) {
                *input_accepted = (qst == AMEDIA_OK);
            }
        }

        drain_outputs(got_frame ? 0 : out_wait_us);
        if (got_frame) {
            has_output_ = true;
        }
        return got_frame;
    }

    void Flush() override {
        std::lock_guard lock(mu_);
        has_output_ = false;
        if (mc_) {
            AMediaCodec_flush(mc_);
        }
    }

    bool IsHardwareAccelerated() const override {
        return true;
    }

    std::string BackendName() const override {
        return "Android AMediaCodec";
    }

private:
    void RefreshOutputFormat() {
        if (!mc_) {
            return;
        }
        AMediaFormat* fmt = AMediaCodec_getOutputFormat(mc_);
        if (!fmt) {
            return;
        }
        std::int32_t w = width_, h = height_, stride = width_, slice_h = height_, cf = 0;
        (void)AMediaFormat_getInt32(fmt, AMEDIAFORMAT_KEY_WIDTH, &w);
        (void)AMediaFormat_getInt32(fmt, AMEDIAFORMAT_KEY_HEIGHT, &h);
        if (!AMediaFormat_getInt32(fmt, "stride", &stride)) {
            stride = w;
        }
        if (!AMediaFormat_getInt32(fmt, "slice-height", &slice_h)) {
            slice_h = h;
        }
        (void)AMediaFormat_getInt32(fmt, AMEDIAFORMAT_KEY_COLOR_FORMAT, &cf);

        std::int32_t cl = 0, ct = 0, cr = w - 1, cb = h - 1;
        const bool has_crop = AMediaFormat_getInt32(fmt, "crop-left", &cl) &&
                              AMediaFormat_getInt32(fmt, "crop-top", &ct) &&
                              AMediaFormat_getInt32(fmt, "crop-right", &cr) &&
                              AMediaFormat_getInt32(fmt, "crop-bottom", &cb);
        AMediaFormat_delete(fmt);

        width_ = std::max(1, w);
        height_ = std::max(1, h);
        stride_ = std::max(width_, stride);
        slice_height_ = std::max(height_, slice_h);
        color_format_ = cf;
        if (has_crop && cr >= cl && cb >= ct) {
            crop_left_ = std::max(0, cl);
            crop_top_ = std::max(0, ct);
            crop_width_ = std::min(width_ - crop_left_, cr - cl + 1);
            crop_height_ = std::min(height_ - crop_top_, cb - ct + 1);
        } else {
            crop_left_ = 0;
            crop_top_ = 0;
            crop_width_ = width_;
            crop_height_ = height_;
        }
    }

    bool ExtractP010ToNv12(const std::uint8_t* src,
                           std::size_t avail,
                           std::uint64_t pts_us,
                           int cw,
                           int ch,
                           DecodedVideoFrame& out) const {
        const std::size_t raw_stride = static_cast<std::size_t>(std::max(stride_, cw));
        const std::size_t byte_stride =
            (stride_ >= width_ * 2) ? raw_stride : raw_stride * 2u;
        const std::size_t slice_h = static_cast<std::size_t>(std::max(slice_height_, crop_top_ + ch));

        const std::size_t y_needed = static_cast<std::size_t>(crop_top_ + ch - 1) * byte_stride +
                                     static_cast<std::size_t>(crop_left_ + cw) * 2u;
        if (avail < y_needed) {
            return false;
        }

        const int half_h = ch / 2;
        std::size_t uv_base = byte_stride * slice_h;
        const std::size_t uv_needed = static_cast<std::size_t>(crop_top_ / 2 + half_h - 1) * byte_stride +
                                      static_cast<std::size_t>((crop_left_ & ~1) + cw) * 2u;
        if (uv_base + uv_needed > avail &&
            byte_stride * static_cast<std::size_t>(height_) + uv_needed <= avail) {
            uv_base = byte_stride * static_cast<std::size_t>(height_);
        }
        if (uv_base + uv_needed > avail) {
            return false;
        }

        out.width = cw;
        out.height = ch;
        out.pts_us = pts_us;
        out.format = VideoPixelFormat::Nv12;
        out.y_stride = cw;
        out.uv_stride = cw;
        out.u_plane.clear();
        out.v_plane.clear();
        out.y_plane.resize(static_cast<std::size_t>(cw) * static_cast<std::size_t>(ch));
        out.uv_plane.resize(static_cast<std::size_t>(cw) * static_cast<std::size_t>(half_h));

        auto read_p010_hi8 = [](const std::uint8_t* p) -> std::uint8_t {
            const std::uint16_t sample = static_cast<std::uint16_t>(p[0]) |
                                         (static_cast<std::uint16_t>(p[1]) << 8);
            return static_cast<std::uint8_t>(sample >> 8);
        };

        for (int row = 0; row < ch; ++row) {
            const std::size_t src_off = static_cast<std::size_t>(crop_top_ + row) * byte_stride +
                                        static_cast<std::size_t>(crop_left_) * 2u;
            std::uint8_t* dst = out.y_plane.data() + static_cast<std::size_t>(row) * cw;
            for (int col = 0; col < cw; ++col) {
                dst[col] = read_p010_hi8(src + src_off + static_cast<std::size_t>(col) * 2u);
            }
        }

        for (int row = 0; row < half_h; ++row) {
            const std::size_t src_off = uv_base + static_cast<std::size_t>(crop_top_ / 2 + row) * byte_stride +
                                        static_cast<std::size_t>(crop_left_ & ~1) * 2u;
            std::uint8_t* dst = out.uv_plane.data() + static_cast<std::size_t>(row) * cw;
            for (int col = 0; col < cw; ++col) {
                dst[col] = read_p010_hi8(src + src_off + static_cast<std::size_t>(col) * 2u);
            }
        }
        return true;
    }

    bool ExtractFrame(const std::uint8_t* src,
                      std::size_t avail,
                      std::uint64_t pts_us,
                      DecodedVideoFrame& out) const {
        const int cw = std::max(2, crop_width_ & ~1);
        const int ch = std::max(2, crop_height_ & ~1);
        if (color_format_ == kColorFormatYuvP010) {
            return ExtractP010ToNv12(src, avail, pts_us, cw, ch, out);
        }
        const std::size_t stride = static_cast<std::size_t>(std::max(stride_, cw));
        const std::size_t slice_h = static_cast<std::size_t>(std::max(slice_height_, crop_top_ + ch));

        const std::size_t y_needed = static_cast<std::size_t>(crop_top_ + ch - 1) * stride +
                                     static_cast<std::size_t>(crop_left_ + cw);
        if (avail < y_needed) {
            return false;
        }

        out.width = cw;
        out.height = ch;
        out.pts_us = pts_us;
        out.y_stride = cw;
        out.y_plane.resize(static_cast<std::size_t>(cw) * static_cast<std::size_t>(ch));
        if (crop_left_ == 0 && stride == static_cast<std::size_t>(cw)) {
            const std::size_t y_src_off = static_cast<std::size_t>(crop_top_) * stride;
            std::memcpy(out.y_plane.data(), src + y_src_off,
                        static_cast<std::size_t>(cw) * static_cast<std::size_t>(ch));
        } else {
            for (int row = 0; row < ch; ++row) {
                const std::size_t src_off = static_cast<std::size_t>(crop_top_ + row) * stride +
                                            static_cast<std::size_t>(crop_left_);
                std::memcpy(out.y_plane.data() + static_cast<std::size_t>(row) * cw, src + src_off,
                            static_cast<std::size_t>(cw));
            }
        }

        const bool is_i420 =
            (color_format_ == kColorFormatYuv420Planar || color_format_ == kColorFormatYuv420PackedPlanar);
        if (is_i420) {
            out.format = VideoPixelFormat::I420;
            out.uv_plane.clear();
            const int half_w = cw / 2;
            const int half_h = ch / 2;
            const std::size_t c_stride = std::max<std::size_t>(stride / 2, static_cast<std::size_t>(half_w));
            const std::size_t c_slice_h = std::max<std::size_t>(slice_h / 2, static_cast<std::size_t>(half_h));
            std::size_t u_base = stride * slice_h;
            if (u_base + c_stride * c_slice_h + c_stride * half_h > avail &&
                stride * static_cast<std::size_t>(height_) + c_stride * (height_ / 2) + c_stride * half_h <= avail) {
                u_base = stride * static_cast<std::size_t>(height_);
            }
            const std::size_t v_base = u_base + c_stride * c_slice_h;
            if (v_base + static_cast<std::size_t>(crop_top_ / 2 + half_h - 1) * c_stride +
                    static_cast<std::size_t>(crop_left_ / 2 + half_w) >
                avail) {
                return false;
            }
            out.uv_stride = half_w;
            out.u_plane.resize(static_cast<std::size_t>(half_w) * static_cast<std::size_t>(half_h));
            out.v_plane.resize(static_cast<std::size_t>(half_w) * static_cast<std::size_t>(half_h));
            for (int row = 0; row < half_h; ++row) {
                const std::size_t row_off = static_cast<std::size_t>(crop_top_ / 2 + row) * c_stride +
                                          static_cast<std::size_t>(crop_left_ / 2);
                std::memcpy(out.u_plane.data() + static_cast<std::size_t>(row) * half_w,
                            src + u_base + row_off, static_cast<std::size_t>(half_w));
                std::memcpy(out.v_plane.data() + static_cast<std::size_t>(row) * half_w,
                            src + v_base + row_off, static_cast<std::size_t>(half_w));
            }
            return true;
        }

        // Semi-planar NV12 (Qualcomm Adreno / Mali standard ByteBuffer output).
        out.format = VideoPixelFormat::Nv12;
        out.u_plane.clear();
        out.v_plane.clear();
        out.uv_stride = cw;
        const int half_h = ch / 2;
        std::size_t uv_base = stride * slice_h;
        const std::size_t uv_needed = static_cast<std::size_t>(crop_top_ / 2 + half_h - 1) * stride +
                                      static_cast<std::size_t>((crop_left_ & ~1) + cw);
        if (uv_base + uv_needed > avail &&
            stride * static_cast<std::size_t>(height_) + uv_needed <= avail) {
            uv_base = stride * static_cast<std::size_t>(height_);
        }
        if (uv_base + uv_needed > avail) {
            return false;
        }
        out.uv_plane.resize(static_cast<std::size_t>(cw) * static_cast<std::size_t>(half_h));
        if ((crop_left_ & ~1) == 0 && stride == static_cast<std::size_t>(cw)) {
            const std::size_t uv_src_off = uv_base + static_cast<std::size_t>(crop_top_ / 2) * stride;
            std::memcpy(out.uv_plane.data(), src + uv_src_off,
                        static_cast<std::size_t>(cw) * static_cast<std::size_t>(half_h));
        } else {
            for (int row = 0; row < half_h; ++row) {
                const std::size_t src_off = uv_base + static_cast<std::size_t>(crop_top_ / 2 + row) * stride +
                                            static_cast<std::size_t>(crop_left_ & ~1);
                std::memcpy(out.uv_plane.data() + static_cast<std::size_t>(row) * cw, src + src_off,
                            static_cast<std::size_t>(cw));
            }
        }
        return true;
    }

    VideoCodec codec_;
    AMediaCodec* mc_ = nullptr;
    bool has_output_ = false;
    int width_ = 0;
    int height_ = 0;
    int stride_ = 0;
    int slice_height_ = 0;
    int color_format_ = 0;
    int crop_left_ = 0;
    int crop_top_ = 0;
    int crop_width_ = 0;
    int crop_height_ = 0;
    std::mutex mu_;
};

class AndroidOpusDecoder final : public OpusAudioDecoder {
public:
    AndroidOpusDecoder(AMediaCodec* mc, int channels) : mc_(mc), channels_(channels) {}

    ~AndroidOpusDecoder() override {
        std::lock_guard lock(mu_);
        if (mc_) {
            AMediaCodec_stop(mc_);
            AMediaCodec_delete(mc_);
            mc_ = nullptr;
        }
    }

    bool Decode(std::span<const std::uint8_t> opus_packet,
                std::vector<std::int16_t>& out_pcm_interleaved) override {
        out_pcm_interleaved.clear();
        if (!mc_ || opus_packet.empty()) {
            return false;
        }
        std::lock_guard lock(mu_);

        const ssize_t in_idx = AMediaCodec_dequeueInputBuffer(mc_, 4000);
        if (in_idx >= 0) {
            std::size_t in_cap = 0;
            std::uint8_t* in_buf = AMediaCodec_getInputBuffer(mc_, static_cast<std::size_t>(in_idx), &in_cap);
            if (!in_buf || in_cap < opus_packet.size()) {
                AMediaCodec_queueInputBuffer(mc_, static_cast<std::size_t>(in_idx), 0, 0, pts_us_, 0);
                return false;
            }
            std::memcpy(in_buf, opus_packet.data(), opus_packet.size());
            AMediaCodec_queueInputBuffer(mc_, static_cast<std::size_t>(in_idx), 0, opus_packet.size(), pts_us_, 0);
            pts_us_ += 5000;
        }

        AMediaCodecBufferInfo info{};
        bool decoded = false;
        for (int attempt = 0; attempt < 4; ++attempt) {
            const ssize_t out_idx = AMediaCodec_dequeueOutputBuffer(mc_, &info, attempt == 0 ? 3000 : 0);
            if (out_idx == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED ||
                out_idx == AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED) {
                continue;
            }
            if (out_idx < 0) {
                break;
            }
            std::size_t buf_cap = 0;
            const std::uint8_t* raw =
                AMediaCodec_getOutputBuffer(mc_, static_cast<std::size_t>(out_idx), &buf_cap);
            if (raw && info.size > 0 && static_cast<std::size_t>(info.offset) < buf_cap) {
                const std::size_t avail = std::min<std::size_t>(
                    static_cast<std::size_t>(info.size), buf_cap - static_cast<std::size_t>(info.offset));
                const std::size_t samples = avail / sizeof(std::int16_t);
                const std::size_t prev = out_pcm_interleaved.size();
                out_pcm_interleaved.resize(prev + samples);
                std::memcpy(out_pcm_interleaved.data() + prev, raw + info.offset,
                            samples * sizeof(std::int16_t));
                decoded = samples > 0;
            }
            AMediaCodec_releaseOutputBuffer(mc_, static_cast<std::size_t>(out_idx), false);
        }
        (void)channels_;
        return decoded;
    }

    void Flush() override {
        std::lock_guard lock(mu_);
        if (mc_) {
            AMediaCodec_flush(mc_);
        }
    }

    std::string BackendName() const override {
        return "Android AMediaCodec Opus";
    }

private:
    AMediaCodec* mc_ = nullptr;
    int channels_ = 2;
    std::uint64_t pts_us_ = 0;
    std::mutex mu_;
};

} // namespace

std::unique_ptr<VideoDecoder> VideoDecoder::Create(VideoCodec codec,
                                                   int width,
                                                   int height,
                                                   std::string* error_out) {
    return Create(codec, width, height, 60, error_out);
}

std::unique_ptr<VideoDecoder> VideoDecoder::Create(VideoCodec codec,
                                                   int width,
                                                   int height,
                                                   int target_fps,
                                                   std::string* error_out) {
    const char* mime = MimeForCodec(codec);
    AMediaCodec* mc = AMediaCodec_createDecoderByType(mime);
    if (!mc) {
        if (error_out) {
            *error_out = std::string("AMediaCodec_createDecoderByType failed for ") + mime;
        }
        return nullptr;
    }

    const int eff_fps = std::clamp(target_fps > 0 ? target_fps : 60, 30, 240);
    auto configure = [&](bool with_color_format, bool with_low_latency_extras) -> media_status_t {
        AMediaFormat* fmt = AMediaFormat_new();
        AMediaFormat_setString(fmt, AMEDIAFORMAT_KEY_MIME, mime);
        AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_WIDTH, std::max(64, width));
        AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_HEIGHT, std::max(64, height));
        AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_MAX_INPUT_SIZE,
                              std::max(width * height * 2, 4 * 1024 * 1024));
        AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_FRAME_RATE, eff_fps);
#ifdef AMEDIAFORMAT_KEY_LOW_LATENCY
        AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_LOW_LATENCY, 1);
#else
        AMediaFormat_setInt32(fmt, "low-latency", 1);
#endif
        AMediaFormat_setInt32(fmt, "priority", 0);
        if (with_low_latency_extras) {
            // Lock VPU operating rate high and enable Qualcomm low-latency decoder mode to avoid
            // power-save clock throttling (30 fps clock states) on 120 Hz streams and reconnects.
            AMediaFormat_setInt32(fmt, "operating-rate", std::max(120, eff_fps * 2));
            AMediaFormat_setInt32(fmt, "vendor.qti-ext-dec-low-latency.enable", 1);
            AMediaFormat_setInt32(fmt, "vendor.qti-ext-dec-picture-order.enable", 1);
        }
        if (with_color_format) {
            AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_COLOR_FORMAT, kColorFormatYuv420Flexible);
        }
        const media_status_t st = AMediaCodec_configure(mc, fmt, nullptr, nullptr, 0);
        AMediaFormat_delete(fmt);
        return st;
    };

    media_status_t st = configure(true, true);
    if (st != AMEDIA_OK) {
        st = configure(false, true);
    }
    if (st != AMEDIA_OK) {
        st = configure(true, false);
    }
    if (st != AMEDIA_OK) {
        st = configure(false, false);
    }
    if (st != AMEDIA_OK) {
        AMediaCodec_delete(mc);
        if (error_out) {
            *error_out = std::string("AMediaCodec_configure failed for ") + mime;
        }
        return nullptr;
    }

    if (AMediaCodec_start(mc) != AMEDIA_OK) {
        AMediaCodec_delete(mc);
        if (error_out) {
            *error_out = std::string("AMediaCodec_start failed for ") + mime;
        }
        return nullptr;
    }
    return std::make_unique<AndroidVideoDecoder>(codec, mc, width, height);
}

std::unique_ptr<OpusAudioDecoder> OpusAudioDecoder::Create(int sample_rate,
                                                           int channels,
                                                           std::string* error_out) {
    AMediaCodec* mc = AMediaCodec_createDecoderByType("audio/opus");
    if (!mc) {
        if (error_out) {
            *error_out = "AMediaCodec_createDecoderByType failed for audio/opus";
        }
        return nullptr;
    }

    const int eff_rate = sample_rate > 0 ? sample_rate : 48000;
    const int eff_ch = std::clamp(channels, 1, 2);

    // 19-byte OpusHead CSD-0
    std::vector<std::uint8_t> csd0;
    csd0.reserve(19);
    const char magic[] = "OpusHead";
    csd0.insert(csd0.end(), magic, magic + 8);
    csd0.push_back(1);                               // version
    csd0.push_back(static_cast<std::uint8_t>(eff_ch)); // channel count
    AppendLe16(csd0, 312);                           // pre-skip (6.5ms @ 48kHz)
    AppendLe32(csd0, static_cast<std::uint32_t>(eff_rate));
    AppendLe16(csd0, 0);                             // output gain
    csd0.push_back(0);                               // channel mapping family 0

    // 8-byte pre-skip CSD-1 (6.5 ms in ns) and 8-byte seek pre-roll CSD-2 (80 ms in ns)
    std::vector<std::uint8_t> csd1;
    AppendLe64(csd1, 6500000ULL);
    std::vector<std::uint8_t> csd2;
    AppendLe64(csd2, 80000000ULL);

    AMediaFormat* fmt = AMediaFormat_new();
    AMediaFormat_setString(fmt, AMEDIAFORMAT_KEY_MIME, "audio/opus");
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_SAMPLE_RATE, eff_rate);
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_CHANNEL_COUNT, eff_ch);
    AMediaFormat_setBuffer(fmt, "csd-0", csd0.data(), csd0.size());
    AMediaFormat_setBuffer(fmt, "csd-1", csd1.data(), csd1.size());
    AMediaFormat_setBuffer(fmt, "csd-2", csd2.data(), csd2.size());

    const media_status_t st = AMediaCodec_configure(mc, fmt, nullptr, nullptr, 0);
    AMediaFormat_delete(fmt);
    if (st != AMEDIA_OK || AMediaCodec_start(mc) != AMEDIA_OK) {
        AMediaCodec_delete(mc);
        if (error_out) {
            *error_out = "AMediaCodec configure/start failed for audio/opus";
        }
        return nullptr;
    }
    return std::make_unique<AndroidOpusDecoder>(mc, eff_ch);
}

} // namespace den::pal::media
