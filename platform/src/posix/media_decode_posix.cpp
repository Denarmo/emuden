// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <dlfcn.h>
#include <string>
#include <type_traits>
#include <vector>

#include <opus.h>

#include "den/platform/media_decode.h"

#if __has_include(<libavcodec/avcodec.h>) && __has_include(<libavutil/imgutils.h>)
#define DEN_HAVE_FFMPEG_HEADERS 1
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/imgutils.h>
#include <libavutil/pixfmt.h>
}
#endif

namespace den::pal::media {

namespace {

class PosixOpusDecoder final : public OpusAudioDecoder {
public:
    PosixOpusDecoder(OpusDecoder* dec, int channels) : dec_(dec), channels_(channels) {}
    ~PosixOpusDecoder() override {
        if (dec_) {
            opus_decoder_destroy(dec_);
        }
    }

    int Decode(std::span<const std::uint8_t> packet, std::vector<std::int16_t>& out_pcm) override {
        if (!dec_ || packet.empty()) {
            return 0;
        }
        constexpr int kMaxFrames = 5760;
        out_pcm.resize(static_cast<std::size_t>(kMaxFrames * channels_));
        const int decoded = opus_decode(dec_, packet.data(), static_cast<opus_int32>(packet.size()),
                                        out_pcm.data(), kMaxFrames, 0);
        if (decoded <= 0) {
            out_pcm.clear();
            return 0;
        }
        out_pcm.resize(static_cast<std::size_t>(decoded * channels_));
        return decoded;
    }

private:
    OpusDecoder* dec_ = nullptr;
    int channels_ = 2;
};

#ifdef DEN_HAVE_FFMPEG_HEADERS
// Runtime dlopen wrapper around libavcodec/libavutil so AppImages never hard-link FFmpeg.
struct FfmpegApi {
    void* libavcodec = nullptr;
    void* libavutil = nullptr;

    const AVCodec* (*find_decoder)(enum AVCodecID) = nullptr;
    AVCodecContext* (*alloc_context3)(const AVCodec*) = nullptr;
    void (*free_context)(AVCodecContext**) = nullptr;
    int (*open2)(AVCodecContext*, const AVCodec*, AVDictionary**) = nullptr;
    int (*send_packet)(AVCodecContext*, const AVPacket*) = nullptr;
    int (*receive_frame)(AVCodecContext*, AVFrame*) = nullptr;
    void (*flush_buffers)(AVCodecContext*) = nullptr;
    AVPacket* (*packet_alloc)() = nullptr;
    void (*packet_free)(AVPacket**) = nullptr;
    AVFrame* (*frame_alloc)() = nullptr;
    void (*frame_free)(AVFrame**) = nullptr;
    void (*frame_unref)(AVFrame*) = nullptr;
    int (*hw_device_ctx_create)(AVBufferRef**, enum AVHWDeviceType, const char*, AVDictionary*, int) = nullptr;
    AVBufferRef* (*buffer_ref)(const AVBufferRef*) = nullptr;
    void (*buffer_unref)(AVBufferRef**) = nullptr;
    int (*hwframe_transfer_data)(AVFrame*, const AVFrame*, int) = nullptr;

    bool Load() {
        static const char* kAvcodecNames[] = {"libavcodec.so.61", "libavcodec.so.60", "libavcodec.so.59",
                                              "libavcodec.so.58", "libavcodec.so"};
        static const char* kAvutilNames[] = {"libavutil.so.59", "libavutil.so.58", "libavutil.so.57",
                                             "libavutil.so.56", "libavutil.so"};
        for (const char* name : kAvcodecNames) {
            libavcodec = dlopen(name, RTLD_LAZY | RTLD_LOCAL);
            if (libavcodec) break;
        }
        for (const char* name : kAvutilNames) {
            libavutil = dlopen(name, RTLD_LAZY | RTLD_LOCAL);
            if (libavutil) break;
        }
        if (!libavcodec || !libavutil) {
            Unload();
            return false;
        }
        auto load = [](void* h, const char* sym, auto& fn) {
            fn = reinterpret_cast<std::decay_t<decltype(fn)>>(dlsym(h, sym));
            return fn != nullptr;
        };
        const bool ok =
            load(libavcodec, "avcodec_find_decoder", find_decoder) &&
            load(libavcodec, "avcodec_alloc_context3", alloc_context3) &&
            load(libavcodec, "avcodec_free_context", free_context) &&
            load(libavcodec, "avcodec_open2", open2) &&
            load(libavcodec, "avcodec_send_packet", send_packet) &&
            load(libavcodec, "avcodec_receive_frame", receive_frame) &&
            load(libavcodec, "avcodec_flush_buffers", flush_buffers) &&
            load(libavcodec, "av_packet_alloc", packet_alloc) &&
            load(libavcodec, "av_packet_free", packet_free) &&
            load(libavutil, "av_frame_alloc", frame_alloc) &&
            load(libavutil, "av_frame_free", frame_free) &&
            load(libavutil, "av_frame_unref", frame_unref) &&
            load(libavutil, "av_hwdevice_ctx_create", hw_device_ctx_create) &&
            load(libavutil, "av_buffer_ref", buffer_ref) &&
            load(libavutil, "av_buffer_unref", buffer_unref) &&
            load(libavutil, "av_hwframe_transfer_data", hwframe_transfer_data);
        if (!ok) {
            Unload();
        }
        return ok;
    }

    void Unload() {
        if (libavcodec) {
            dlclose(libavcodec);
            libavcodec = nullptr;
        }
        if (libavutil) {
            dlclose(libavutil);
            libavutil = nullptr;
        }
    }
};

class PosixFfmpegVideoDecoder final : public VideoDecoder {
public:
    PosixFfmpegVideoDecoder(FfmpegApi api, AVCodecContext* ctx, AVBufferRef* hw_ctx, bool vaapi)
        : api_(api), ctx_(ctx), hw_ctx_(hw_ctx), vaapi_(vaapi) {
        pkt_ = api_.packet_alloc();
        frame_ = api_.frame_alloc();
        sw_frame_ = api_.frame_alloc();
    }

    ~PosixFfmpegVideoDecoder() override {
        if (pkt_) api_.packet_free(&pkt_);
        if (frame_) api_.frame_free(&frame_);
        if (sw_frame_) api_.frame_free(&sw_frame_);
        if (ctx_) api_.free_context(&ctx_);
        if (hw_ctx_) api_.buffer_unref(&hw_ctx_);
        api_.Unload();
    }

    std::string BackendName() const override {
        return vaapi_ ? "FFmpeg VA-API (dlopen)" : "FFmpeg SW (dlopen)";
    }

    void Flush() override {
        if (ctx_) {
            api_.flush_buffers(ctx_);
        }
    }

    bool DecodeFrame(std::span<const std::uint8_t> bitstream,
                     std::uint64_t timestamp_us,
                     bool /*is_idr*/,
                     DecodedVideoFrame& out_frame,
                     bool* out_input_accepted) override {
        if (out_input_accepted) *out_input_accepted = false;
        if (!ctx_ || !pkt_ || !frame_ || bitstream.empty()) {
            return false;
        }
        pkt_->data = const_cast<std::uint8_t*>(bitstream.data());
        pkt_->size = static_cast<int>(bitstream.size());
        pkt_->pts = static_cast<std::int64_t>(timestamp_us);
        if (api_.send_packet(ctx_, pkt_) < 0) {
            return false;
        }
        if (out_input_accepted) *out_input_accepted = true;
        api_.frame_unref(frame_);
        if (api_.receive_frame(ctx_, frame_) < 0) {
            return false;
        }
        AVFrame* src = frame_;
        if (frame_->format == AV_PIX_FMT_VAAPI && sw_frame_) {
            api_.frame_unref(sw_frame_);
            if (api_.hwframe_transfer_data(sw_frame_, frame_, 0) < 0) {
                return false;
            }
            src = sw_frame_;
        }
        const int w = src->width;
        const int h = src->height;
        if (w <= 0 || h <= 0) {
            return false;
        }
        const int half_w = std::max(1, w / 2);
        const int half_h = std::max(1, h / 2);
        out_frame.width = w;
        out_frame.height = h;
        out_frame.y_stride = w;
        out_frame.uv_stride = src->format == AV_PIX_FMT_NV12 ? w : half_w;
        out_frame.format = src->format == AV_PIX_FMT_NV12 ? VideoPixelFormat::Nv12 : VideoPixelFormat::I420;
        out_frame.y_plane.resize(static_cast<std::size_t>(w * h));
        for (int row = 0; row < h; ++row) {
            std::memcpy(out_frame.y_plane.data() + static_cast<std::size_t>(row * w),
                        src->data[0] + static_cast<std::size_t>(row * src->linesize[0]),
                        static_cast<std::size_t>(w));
        }
        if (out_frame.format == VideoPixelFormat::Nv12) {
            out_frame.uv_plane.resize(static_cast<std::size_t>(w * half_h));
            for (int row = 0; row < half_h; ++row) {
                std::memcpy(out_frame.uv_plane.data() + static_cast<std::size_t>(row * w),
                            src->data[1] + static_cast<std::size_t>(row * src->linesize[1]),
                            static_cast<std::size_t>(w));
            }
            out_frame.v_plane.clear();
        } else {
            out_frame.uv_plane.resize(static_cast<std::size_t>(half_w * half_h));
            out_frame.v_plane.resize(static_cast<std::size_t>(half_w * half_h));
            for (int row = 0; row < half_h; ++row) {
                std::memcpy(out_frame.uv_plane.data() + static_cast<std::size_t>(row * half_w),
                            src->data[1] + static_cast<std::size_t>(row * src->linesize[1]),
                            static_cast<std::size_t>(half_w));
                std::memcpy(out_frame.v_plane.data() + static_cast<std::size_t>(row * half_w),
                            src->data[2] + static_cast<std::size_t>(row * src->linesize[2]),
                            static_cast<std::size_t>(half_w));
            }
        }
        out_frame.timestamp_us = timestamp_us;
        return true;
    }

private:
    FfmpegApi api_{};
    AVCodecContext* ctx_ = nullptr;
    AVBufferRef* hw_ctx_ = nullptr;
    AVPacket* pkt_ = nullptr;
    AVFrame* frame_ = nullptr;
    AVFrame* sw_frame_ = nullptr;
    bool vaapi_ = false;
};
#endif

} // namespace

std::unique_ptr<VideoDecoder> VideoDecoder::Create(VideoCodec codec,
                                                   int width,
                                                   int height,
                                                   std::string* error_out) {
#ifdef DEN_HAVE_FFMPEG_HEADERS
    FfmpegApi api;
    if (!api.Load()) {
        if (error_out) {
            *error_out = "FFmpeg runtime libraries (libavcodec/libavutil) were not found on this system.";
        }
        return nullptr;
    }
    const AVCodecID id = codec == VideoCodec::Av1   ? AV_CODEC_ID_AV1
                         : codec == VideoCodec::Hevc ? AV_CODEC_ID_HEVC
                                                     : AV_CODEC_ID_H264;
    const AVCodec* av_codec = api.find_decoder(id);
    if (!av_codec) {
        api.Unload();
        if (error_out) {
            *error_out = "FFmpeg has no decoder for the requested streaming codec.";
        }
        return nullptr;
    }
    AVCodecContext* ctx = api.alloc_context3(av_codec);
    if (!ctx) {
        api.Unload();
        if (error_out) {
            *error_out = "Could not allocate FFmpeg decoder context.";
        }
        return nullptr;
    }
    ctx->width = width;
    ctx->height = height;
    ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
    ctx->flags2 |= AV_CODEC_FLAG2_FAST;

    AVBufferRef* hw_ctx = nullptr;
    bool vaapi = false;
    if (api.hw_device_ctx_create(&hw_ctx, AV_HWDEVICE_TYPE_VAAPI, nullptr, nullptr, 0) == 0 && hw_ctx) {
        ctx->hw_device_ctx = api.buffer_ref(hw_ctx);
        vaapi = true;
    }
    if (api.open2(ctx, av_codec, nullptr) < 0) {
        if (hw_ctx) {
            api.buffer_unref(&ctx->hw_device_ctx);
            api.buffer_unref(&hw_ctx);
            vaapi = false;
            if (api.open2(ctx, av_codec, nullptr) < 0) {
                api.free_context(&ctx);
                api.Unload();
                if (error_out) {
                    *error_out = "FFmpeg failed to open decoder.";
                }
                return nullptr;
            }
        } else {
            api.free_context(&ctx);
            api.Unload();
            if (error_out) {
                *error_out = "FFmpeg failed to open decoder.";
            }
            return nullptr;
        }
    }
    return std::make_unique<PosixFfmpegVideoDecoder>(api, ctx, hw_ctx, vaapi);
#else
    (void)codec;
    (void)width;
    (void)height;
    if (error_out) {
        *error_out = "FFmpeg headers were not installed at build time; Linux video decode is unavailable.";
    }
    return nullptr;
#endif
}

std::unique_ptr<VideoDecoder> VideoDecoder::Create(VideoCodec codec,
                                                   int width,
                                                   int height,
                                                   int,
                                                   std::string* error_out) {
    return Create(codec, width, height, error_out);
}

std::unique_ptr<OpusAudioDecoder> OpusAudioDecoder::Create(int sample_rate,
                                                           int channels,
                                                           std::string* error_out) {
    int err = OPUS_OK;
    const int safe_rate = sample_rate > 0 ? sample_rate : 48000;
    const int safe_ch = std::clamp(channels, 1, 8);
    OpusDecoder* dec = opus_decoder_create(safe_rate, safe_ch, &err);
    if (!dec || err != OPUS_OK) {
        if (error_out) {
            *error_out = "Failed to initialize Opus decoder.";
        }
        return nullptr;
    }
    return std::make_unique<PosixOpusDecoder>(dec, safe_ch);
}

} // namespace den::pal::media
