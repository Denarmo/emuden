// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "den/platform/media_decode.h"

#include <windows.h>
#include <codecapi.h>
#include <icodecapi.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mftransform.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <mutex>

namespace den::pal::media {

namespace {

constexpr GUID kAv1Subtype = {
    0x31305641, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};
constexpr GUID kOpusSubtype = {
    0x0000704F, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};
constexpr GUID kLowLatencyModeGuid = {
    0x9c27891a, 0xed7a, 0x40e1, {0x88, 0xe8, 0xb2, 0x27, 0x27, 0xa0, 0x24, 0xee}};

template <typename T>
class MfPtr {
public:
    MfPtr() = default;
    ~MfPtr() {
        Reset();
    }
    MfPtr(const MfPtr&) = delete;
    MfPtr& operator=(const MfPtr&) = delete;
    MfPtr(MfPtr&& other) noexcept : ptr_(other.ptr_) {
        other.ptr_ = nullptr;
    }
    MfPtr& operator=(MfPtr&& other) noexcept {
        if (this != &other) {
            Reset();
            ptr_ = other.ptr_;
            other.ptr_ = nullptr;
        }
        return *this;
    }

    T* Get() const {
        return ptr_;
    }
    T* operator->() const {
        return ptr_;
    }
    T** Put() {
        Reset();
        return &ptr_;
    }
    explicit operator bool() const {
        return ptr_ != nullptr;
    }
    void Reset() {
        if (ptr_) {
            ptr_->Release();
            ptr_ = nullptr;
        }
    }

private:
    T* ptr_ = nullptr;
};

bool EnsureMfStarted() {
    static std::once_flag once;
    static bool ok = false;
    std::call_once(once, [] {
        const HRESULT com_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        (void)com_hr;
        ok = SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE));
    });
    return ok;
}

GUID VideoSubtypeForCodec(VideoCodec codec) {
    switch (codec) {
    case VideoCodec::H264:
        return MFVideoFormat_H264;
    case VideoCodec::Hevc:
        return MFVideoFormat_HEVC;
    case VideoCodec::Av1:
        return kAv1Subtype;
    }
    return MFVideoFormat_H264;
}

class WinMfVideoDecoder final : public VideoDecoder {
public:
    WinMfVideoDecoder(VideoCodec codec, MfPtr<IMFTransform> mft, int width, int height)
        : codec_(codec), mft_(std::move(mft)), width_(width), height_(height) {
        RefreshOutputDimensions();
    }

    ~WinMfVideoDecoder() override {
        std::lock_guard lock(mu_);
        if (mft_) {
            mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
            mft_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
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
        (void)is_idr;
        if (input_accepted) {
            *input_accepted = false;
        }
        if (!mft_ || bitstream.empty()) {
            return false;
        }
        std::lock_guard lock(mu_);

        MfPtr<IMFMediaBuffer> in_buf;
        if (FAILED(MFCreateMemoryBuffer(static_cast<DWORD>(bitstream.size()), in_buf.Put()))) {
            return false;
        }
        BYTE* dst = nullptr;
        if (FAILED(in_buf->Lock(&dst, nullptr, nullptr))) {
            return false;
        }
        std::memcpy(dst, bitstream.data(), bitstream.size());
        in_buf->Unlock();
        in_buf->SetCurrentLength(static_cast<DWORD>(bitstream.size()));

        MfPtr<IMFSample> in_sample;
        if (FAILED(MFCreateSample(in_sample.Put()))) {
            return false;
        }
        in_sample->AddBuffer(in_buf.Get());
        in_sample->SetSampleTime(static_cast<LONGLONG>(pts_us * 10ULL));

        bool pre_got = false;
        HRESULT hr = mft_->ProcessInput(0, in_sample.Get(), 0);
        if (hr == MF_E_NOTACCEPTING) {
            pre_got = PopOneOutputLocked(out_frame);
            hr = mft_->ProcessInput(0, in_sample.Get(), 0);
        }
        if (FAILED(hr)) {
            return pre_got;
        }
        if (input_accepted) {
            *input_accepted = true;
        }
        return pre_got ? true : PopOneOutputLocked(out_frame);
    }

    bool TryPopDecodedFrame(DecodedVideoFrame& out_frame, int timeout_us) override {
        (void)timeout_us;
        if (!mft_) {
            return false;
        }
        std::lock_guard lock(mu_);
        return PopOneOutputLocked(out_frame);
    }

    void Flush() override {
        std::lock_guard lock(mu_);
        if (mft_) {
            mft_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
        }
    }

    bool IsHardwareAccelerated() const override {
        return true;
    }

    std::string BackendName() const override {
        return "Windows Media Foundation";
    }

private:
    bool SelectNv12OutputType() {
        for (DWORD idx = 0;; ++idx) {
            MfPtr<IMFMediaType> type;
            const HRESULT hr = mft_->GetOutputAvailableType(0, idx, type.Put());
            if (FAILED(hr)) {
                break;
            }
            GUID sub{};
            if (SUCCEEDED(type->GetGUID(MF_MT_SUBTYPE, &sub)) &&
                (sub == MFVideoFormat_NV12 || sub == MFVideoFormat_P010 || sub == MFVideoFormat_IYUV)) {
                if (SUCCEEDED(mft_->SetOutputType(0, type.Get(), 0))) {
                    is_p010_ = (sub == MFVideoFormat_P010);
                    is_nv12_ = (sub == MFVideoFormat_NV12);
                    RefreshOutputDimensions();
                    return true;
                }
            }
        }
        return false;
    }

    void RefreshOutputDimensions() {
        MfPtr<IMFMediaType> cur;
        if (FAILED(mft_->GetOutputCurrentType(0, cur.Put()))) {
            return;
        }
        UINT32 w = 0, h = 0;
        if (SUCCEEDED(MFGetAttributeSize(cur.Get(), MF_MT_FRAME_SIZE, &w, &h)) && w > 0 && h > 0) {
            width_ = static_cast<int>(w);
            height_ = static_cast<int>(h);
        }
        UINT32 def_stride = 0;
        if (SUCCEEDED(cur->GetUINT32(MF_MT_DEFAULT_STRIDE, &def_stride)) && def_stride != 0) {
            stride_ = std::abs(static_cast<int>(static_cast<INT32>(def_stride)));
        } else {
            stride_ = width_;
        }
        GUID sub{};
        if (SUCCEEDED(cur->GetGUID(MF_MT_SUBTYPE, &sub))) {
            is_p010_ = (sub == MFVideoFormat_P010);
            is_nv12_ = (sub == MFVideoFormat_NV12);
        }
    }

    bool PopOneOutputLocked(DecodedVideoFrame& out_frame) {
        MFT_OUTPUT_STREAM_INFO stream_info{};
        mft_->GetOutputStreamInfo(0, &stream_info);
        const bool mft_provides = (stream_info.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES) != 0;

        for (int iter = 0; iter < 4; ++iter) {
            MFT_OUTPUT_DATA_BUFFER odb{};
            MfPtr<IMFSample> alloc_sample;
            if (!mft_provides) {
                if (FAILED(MFCreateSample(alloc_sample.Put()))) {
                    break;
                }
                const DWORD buf_sz = std::max<DWORD>(
                    stream_info.cbSize, static_cast<DWORD>(std::max(1, stride_) * std::max(1, height_) * 2));
                MfPtr<IMFMediaBuffer> buf;
                if (FAILED(MFCreateMemoryBuffer(buf_sz, buf.Put()))) {
                    break;
                }
                alloc_sample->AddBuffer(buf.Get());
                odb.pSample = alloc_sample.Get();
            }

            DWORD status = 0;
            const HRESULT hr = mft_->ProcessOutput(0, 1, &odb, &status);
            if (odb.pEvents) {
                odb.pEvents->Release();
            }
            if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
                if (mft_provides && odb.pSample) {
                    odb.pSample->Release();
                }
                SelectNv12OutputType();
                continue;
            }
            if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT || FAILED(hr)) {
                if (mft_provides && odb.pSample) {
                    odb.pSample->Release();
                }
                return false;
            }

            bool got = false;
            IMFSample* sample = odb.pSample;
            if (sample) {
                LONGLONG sample_time = 0;
                sample->GetSampleTime(&sample_time);
                MfPtr<IMFMediaBuffer> contig;
                if (SUCCEEDED(sample->ConvertToContiguousBuffer(contig.Put()))) {
                    BYTE* ptr = nullptr;
                    DWORD len = 0;
                    if (SUCCEEDED(contig->Lock(&ptr, nullptr, &len)) && ptr && len > 0) {
                        got = CopyFrame(ptr, len,
                                        static_cast<std::uint64_t>(std::max<LONGLONG>(0, sample_time / 10)),
                                        out_frame);
                        contig->Unlock();
                    }
                }
                if (mft_provides) {
                    sample->Release();
                }
            }
            return got;
        }
        return false;
    }

    bool CopyFrame(const BYTE* src, DWORD len, std::uint64_t pts_us, DecodedVideoFrame& out) const {
        const int w = std::max(2, width_ & ~1);
        const int h = std::max(2, height_ & ~1);
        if (is_p010_) {
            const int stride_bytes = std::max(w * 2, stride_);
            const std::size_t y_bytes = static_cast<std::size_t>(stride_bytes) * static_cast<std::size_t>(h);
            const int half_h = h / 2;
            if (len < y_bytes + static_cast<std::size_t>(stride_bytes) * static_cast<std::size_t>(half_h)) {
                return false;
            }
            out.width = w;
            out.height = h;
            out.pts_us = pts_us;
            out.format = VideoPixelFormat::Nv12;
            out.u_plane.clear();
            out.v_plane.clear();
            out.y_stride = w;
            out.uv_stride = w;
            out.y_plane.resize(static_cast<std::size_t>(w) * static_cast<std::size_t>(h));
            out.uv_plane.resize(static_cast<std::size_t>(w) * static_cast<std::size_t>(half_h));
            for (int row = 0; row < h; ++row) {
                const BYTE* srow = src + static_cast<std::size_t>(row) * static_cast<std::size_t>(stride_bytes);
                std::uint8_t* drow = out.y_plane.data() + static_cast<std::size_t>(row) * static_cast<std::size_t>(w);
                for (int x = 0; x < w; ++x) {
                    drow[x] = srow[x * 2 + 1];
                }
            }
            const BYTE* uv_src = src + y_bytes;
            for (int row = 0; row < half_h; ++row) {
                const BYTE* srow = uv_src + static_cast<std::size_t>(row) * static_cast<std::size_t>(stride_bytes);
                std::uint8_t* drow = out.uv_plane.data() + static_cast<std::size_t>(row) * static_cast<std::size_t>(w);
                for (int x = 0; x < w; ++x) {
                    drow[x] = srow[x * 2 + 1];
                }
            }
            return true;
        }
        const int stride = std::max(w, stride_);
        const std::size_t y_bytes = static_cast<std::size_t>(stride) * static_cast<std::size_t>(h);
        if (len < y_bytes + static_cast<std::size_t>(stride) * static_cast<std::size_t>(h / 2)) {
            return false;
        }
        out.width = w;
        out.height = h;
        out.pts_us = pts_us;
        out.y_stride = w;
        out.y_plane.resize(static_cast<std::size_t>(w) * static_cast<std::size_t>(h));
        for (int row = 0; row < h; ++row) {
            std::memcpy(out.y_plane.data() + static_cast<std::size_t>(row) * w,
                        src + static_cast<std::size_t>(row) * stride, static_cast<std::size_t>(w));
        }

        if (is_nv12_) {
            out.format = VideoPixelFormat::Nv12;
            out.u_plane.clear();
            out.v_plane.clear();
            out.uv_stride = w;
            const int half_h = h / 2;
            out.uv_plane.resize(static_cast<std::size_t>(w) * static_cast<std::size_t>(half_h));
            const BYTE* uv_src = src + y_bytes;
            for (int row = 0; row < half_h; ++row) {
                std::memcpy(out.uv_plane.data() + static_cast<std::size_t>(row) * w,
                            uv_src + static_cast<std::size_t>(row) * stride, static_cast<std::size_t>(w));
            }
        } else {
            out.format = VideoPixelFormat::I420;
            out.uv_plane.clear();
            const int half_w = w / 2;
            const int half_h = h / 2;
            const int c_stride = std::max(half_w, stride / 2);
            out.uv_stride = half_w;
            out.u_plane.resize(static_cast<std::size_t>(half_w) * static_cast<std::size_t>(half_h));
            out.v_plane.resize(static_cast<std::size_t>(half_w) * static_cast<std::size_t>(half_h));
            const BYTE* u_src = src + y_bytes;
            const BYTE* v_src = u_src + static_cast<std::size_t>(c_stride) * static_cast<std::size_t>(half_h);
            for (int row = 0; row < half_h; ++row) {
                std::memcpy(out.u_plane.data() + static_cast<std::size_t>(row) * half_w,
                            u_src + static_cast<std::size_t>(row) * c_stride, static_cast<std::size_t>(half_w));
                std::memcpy(out.v_plane.data() + static_cast<std::size_t>(row) * half_w,
                            v_src + static_cast<std::size_t>(row) * c_stride, static_cast<std::size_t>(half_w));
            }
        }
        return true;
    }

    VideoCodec codec_;
    MfPtr<IMFTransform> mft_;
    int width_ = 0;
    int height_ = 0;
    int stride_ = 0;
    bool is_nv12_ = true;
    bool is_p010_ = false;
    std::mutex mu_;
};

class WinMfOpusDecoder final : public OpusAudioDecoder {
public:
    WinMfOpusDecoder(MfPtr<IMFTransform> mft, int channels)
        : mft_(std::move(mft)), channels_(channels) {}

    ~WinMfOpusDecoder() override {
        std::lock_guard lock(mu_);
        if (mft_) {
            mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
            mft_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
        }
    }

    bool Decode(std::span<const std::uint8_t> opus_packet,
                std::vector<std::int16_t>& out_pcm_interleaved) override {
        out_pcm_interleaved.clear();
        if (!mft_ || opus_packet.empty()) {
            return false;
        }
        std::lock_guard lock(mu_);

        MfPtr<IMFMediaBuffer> in_buf;
        if (FAILED(MFCreateMemoryBuffer(static_cast<DWORD>(opus_packet.size()), in_buf.Put()))) {
            return false;
        }
        BYTE* dst = nullptr;
        if (FAILED(in_buf->Lock(&dst, nullptr, nullptr))) {
            return false;
        }
        std::memcpy(dst, opus_packet.data(), opus_packet.size());
        in_buf->Unlock();
        in_buf->SetCurrentLength(static_cast<DWORD>(opus_packet.size()));

        MfPtr<IMFSample> sample;
        if (FAILED(MFCreateSample(sample.Put()))) {
            return false;
        }
        sample->AddBuffer(in_buf.Get());
        sample->SetSampleTime(pts_hns_);
        pts_hns_ += 50000;

        if (FAILED(mft_->ProcessInput(0, sample.Get(), 0))) {
            return false;
        }

        MFT_OUTPUT_STREAM_INFO si{};
        mft_->GetOutputStreamInfo(0, &si);
        const bool mft_provides = (si.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES) != 0;

        bool got = false;
        for (int i = 0; i < 4; ++i) {
            MFT_OUTPUT_DATA_BUFFER odb{};
            MfPtr<IMFSample> alloc_sample;
            if (!mft_provides) {
                if (FAILED(MFCreateSample(alloc_sample.Put()))) {
                    break;
                }
                MfPtr<IMFMediaBuffer> obuf;
                if (FAILED(MFCreateMemoryBuffer(std::max<DWORD>(si.cbSize, 16384), obuf.Put()))) {
                    break;
                }
                alloc_sample->AddBuffer(obuf.Get());
                odb.pSample = alloc_sample.Get();
            }
            DWORD status = 0;
            const HRESULT hr = mft_->ProcessOutput(0, 1, &odb, &status);
            if (odb.pEvents) {
                odb.pEvents->Release();
            }
            if (FAILED(hr)) {
                if (mft_provides && odb.pSample) {
                    odb.pSample->Release();
                }
                break;
            }
            if (odb.pSample) {
                MfPtr<IMFMediaBuffer> contig;
                if (SUCCEEDED(odb.pSample->ConvertToContiguousBuffer(contig.Put()))) {
                    BYTE* ptr = nullptr;
                    DWORD len = 0;
                    if (SUCCEEDED(contig->Lock(&ptr, nullptr, &len)) && ptr && len >= sizeof(std::int16_t)) {
                        const std::size_t n = len / sizeof(std::int16_t);
                        const std::size_t prev = out_pcm_interleaved.size();
                        out_pcm_interleaved.resize(prev + n);
                        std::memcpy(out_pcm_interleaved.data() + prev, ptr, n * sizeof(std::int16_t));
                        got = true;
                        contig->Unlock();
                    }
                }
                if (mft_provides) {
                    odb.pSample->Release();
                }
            }
        }
        (void)channels_;
        return got;
    }

    void Flush() override {
        std::lock_guard lock(mu_);
        if (mft_) {
            mft_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
        }
    }

    std::string BackendName() const override {
        return "Windows Media Foundation Opus";
    }

private:
    MfPtr<IMFTransform> mft_;
    int channels_ = 2;
    LONGLONG pts_hns_ = 0;
    std::mutex mu_;
};

class NullOpusAudioDecoder final : public OpusAudioDecoder {
public:
    bool Decode(std::span<const std::uint8_t>, std::vector<std::int16_t>& out_pcm_interleaved) override {
        out_pcm_interleaved.clear();
        return false;
    }
    void Flush() override {}
    std::string BackendName() const override {
        return "Unavailable";
    }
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
    if (!EnsureMfStarted()) {
        if (error_out) {
            *error_out = "MFStartup failed.";
        }
        return nullptr;
    }

    const GUID subtype = VideoSubtypeForCodec(codec);
    MFT_REGISTER_TYPE_INFO in_info{MFMediaType_Video, subtype};
    IMFActivate** activates = nullptr;
    UINT32 count = 0;
    const UINT32 flags = MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER;
    if (FAILED(MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER, flags, &in_info, nullptr, &activates, &count)) ||
        count == 0) {
        if (error_out) {
            *error_out = "No Windows Media Foundation video decoder MFT available.";
        }
        return nullptr;
    }

    MfPtr<IMFTransform> chosen;
    for (UINT32 i = 0; i < count; ++i) {
        MfPtr<IMFTransform> candidate;
        if (SUCCEEDED(activates[i]->ActivateObject(IID_PPV_ARGS(candidate.Put())))) {
            MfPtr<IMFMediaType> in_type;
            if (SUCCEEDED(MFCreateMediaType(in_type.Put()))) {
                in_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
                in_type->SetGUID(MF_MT_SUBTYPE, subtype);
                MFSetAttributeSize(in_type.Get(), MF_MT_FRAME_SIZE,
                                   static_cast<UINT32>(std::max(64, width)),
                                   static_cast<UINT32>(std::max(64, height)));
                const UINT32 eff_fps = static_cast<UINT32>(std::clamp(target_fps > 0 ? target_fps : 60, 30, 240));
                MFSetAttributeRatio(in_type.Get(), MF_MT_FRAME_RATE, eff_fps, 1);
                if (SUCCEEDED(candidate->SetInputType(0, in_type.Get(), 0))) {
                    bool out_ok = false;
                    for (DWORD idx = 0;; ++idx) {
                        MfPtr<IMFMediaType> out_type;
                        if (FAILED(candidate->GetOutputAvailableType(0, idx, out_type.Put()))) {
                            break;
                        }
                        GUID sub{};
                        if (SUCCEEDED(out_type->GetGUID(MF_MT_SUBTYPE, &sub)) &&
                            (sub == MFVideoFormat_NV12 || sub == MFVideoFormat_IYUV)) {
                            if (SUCCEEDED(candidate->SetOutputType(0, out_type.Get(), 0))) {
                                out_ok = true;
                                break;
                            }
                        }
                    }
                    if (out_ok) {
                        MfPtr<ICodecAPI> codec_api;
                        if (SUCCEEDED(candidate->QueryInterface(IID_PPV_ARGS(codec_api.Put())))) {
                            VARIANT v{};
                            v.vt = VT_BOOL;
                            v.boolVal = VARIANT_TRUE;
                            codec_api->SetValue(&kLowLatencyModeGuid, &v);
                        }
                        candidate->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
                        candidate->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
                        chosen = std::move(candidate);
                        break;
                    }
                }
            }
        }
    }

    for (UINT32 i = 0; i < count; ++i) {
        activates[i]->Release();
    }
    CoTaskMemFree(activates);

    if (!chosen) {
        if (error_out) {
            *error_out = "Failed to configure Windows Media Foundation video decoder.";
        }
        return nullptr;
    }
    return std::make_unique<WinMfVideoDecoder>(codec, std::move(chosen), width, height);
}

std::unique_ptr<OpusAudioDecoder> OpusAudioDecoder::Create(int sample_rate,
                                                           int channels,
                                                           std::string* error_out) {
    if (!EnsureMfStarted()) {
        if (error_out) {
            *error_out = "MFStartup failed.";
        }
        return std::make_unique<NullOpusAudioDecoder>();
    }

    const int eff_rate = sample_rate > 0 ? sample_rate : 48000;
    const int eff_ch = std::clamp(channels, 1, 2);

    MFT_REGISTER_TYPE_INFO in_info{MFMediaType_Audio, kOpusSubtype};
    IMFActivate** activates = nullptr;
    UINT32 count = 0;
    const UINT32 flags = MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER;
    if (FAILED(MFTEnumEx(MFT_CATEGORY_AUDIO_DECODER, flags, &in_info, nullptr, &activates, &count)) ||
        count == 0) {
        if (error_out) {
            *error_out = "No Windows Media Foundation Opus decoder available (audio muted fallback).";
        }
        return std::make_unique<NullOpusAudioDecoder>();
    }

    MfPtr<IMFTransform> chosen;
    for (UINT32 i = 0; i < count; ++i) {
        MfPtr<IMFTransform> candidate;
        if (SUCCEEDED(activates[i]->ActivateObject(IID_PPV_ARGS(candidate.Put())))) {
            MfPtr<IMFMediaType> in_type;
            if (SUCCEEDED(MFCreateMediaType(in_type.Put()))) {
                in_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
                in_type->SetGUID(MF_MT_SUBTYPE, kOpusSubtype);
                in_type->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, static_cast<UINT32>(eff_rate));
                in_type->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, static_cast<UINT32>(eff_ch));
                if (SUCCEEDED(candidate->SetInputType(0, in_type.Get(), 0))) {
                    for (DWORD idx = 0;; ++idx) {
                        MfPtr<IMFMediaType> out_type;
                        if (FAILED(candidate->GetOutputAvailableType(0, idx, out_type.Put()))) {
                            break;
                        }
                        GUID sub{};
                        UINT32 bps = 0;
                        UINT32 ch = 0;
                        UINT32 sr = 0;
                        if (SUCCEEDED(out_type->GetGUID(MF_MT_SUBTYPE, &sub)) && sub == MFAudioFormat_PCM &&
                            SUCCEEDED(out_type->GetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, &bps)) && bps == 16 &&
                            SUCCEEDED(out_type->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &ch)) &&
                            ch == static_cast<UINT32>(eff_ch) &&
                            SUCCEEDED(out_type->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &sr)) &&
                            sr == static_cast<UINT32>(eff_rate) &&
                            SUCCEEDED(candidate->SetOutputType(0, out_type.Get(), 0))) {
                            candidate->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
                            candidate->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
                            chosen = std::move(candidate);
                            break;
                        }
                    }
                }
            }
        }
        if (chosen) {
            break;
        }
    }

    for (UINT32 i = 0; i < count; ++i) {
        activates[i]->Release();
    }
    CoTaskMemFree(activates);

    if (!chosen) {
        if (error_out) {
            *error_out = "Windows MF Opus decoder could not be configured (audio muted fallback).";
        }
        return std::make_unique<NullOpusAudioDecoder>();
    }
    return std::make_unique<WinMfOpusDecoder>(std::move(chosen), eff_ch);
}

} // namespace den::pal::media
