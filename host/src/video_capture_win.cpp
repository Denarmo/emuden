// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "den/host/video_capture_win.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <avrt.h>
#include <codecapi.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfobjects.h>
#include <mftransform.h>
#include <mmsystem.h>
#include <strmif.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <format>
#include <mutex>
#include <span>
#include <string_view>
#include <thread>
#include <vector>

#include "den/base/files.h"
#include "den/base/log.h"
#include "den/streaming/fec.h"

namespace den::host {

using Microsoft::WRL::ComPtr;

namespace {

std::string WideToUtf8(const wchar_t* s) {
    if (!s || !*s) {
        return {};
    }
    const int n = WideCharToMultiByte(CP_UTF8, 0, s, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) {
        return {};
    }
    std::string out(static_cast<std::size_t>(n - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, s, -1, out.data(), n, nullptr, nullptr);
    return out;
}

GUID CodecToSubtype(streaming::Codec c) {
    switch (c) {
    case streaming::Codec::Av1:
        return MFVideoFormat_AV1;
    case streaming::Codec::Hevc:
        return MFVideoFormat_HEVC;
    case streaming::Codec::H264:
    case streaming::Codec::Auto:
    default:
        return MFVideoFormat_H264;
    }
}

void WriteLe16(std::uint8_t* p, std::uint16_t v) {
    p[0] = static_cast<std::uint8_t>(v & 0xFFu);
    p[1] = static_cast<std::uint8_t>((v >> 8) & 0xFFu);
}

void WriteLe32(std::uint8_t* p, std::uint32_t v) {
    p[0] = static_cast<std::uint8_t>(v & 0xFFu);
    p[1] = static_cast<std::uint8_t>((v >> 8) & 0xFFu);
    p[2] = static_cast<std::uint8_t>((v >> 16) & 0xFFu);
    p[3] = static_cast<std::uint8_t>((v >> 24) & 0xFFu);
}

void WriteBe16(std::uint8_t* p, std::uint16_t v) {
    p[0] = static_cast<std::uint8_t>((v >> 8) & 0xFFu);
    p[1] = static_cast<std::uint8_t>(v & 0xFFu);
}

void WriteBe32(std::uint8_t* p, std::uint32_t v) {
    p[0] = static_cast<std::uint8_t>((v >> 24) & 0xFFu);
    p[1] = static_cast<std::uint8_t>((v >> 16) & 0xFFu);
    p[2] = static_cast<std::uint8_t>((v >> 8) & 0xFFu);
    p[3] = static_cast<std::uint8_t>(v & 0xFFu);
}

bool ContainsKeyframeNal(streaming::Codec codec, std::span<const std::uint8_t> data) {
    if (codec == streaming::Codec::Av1) {
        // AV1 frame OBUs: first key frame starts right after IDR request or OBU seq header (type 1)
        std::size_t i = 0;
        while (i + 2 < data.size()) {
            const std::uint8_t header = data[i];
            const std::uint8_t obu_type = (header >> 3) & 0x0Fu;
            if (obu_type == 1) { // OBU_SEQUENCE_HEADER
                return true;
            }
            const bool has_ext = (header & 0x04u) != 0;
            const bool has_size = (header & 0x02u) != 0;
            ++i;
            if (has_ext) {
                ++i;
            }
            if (!has_size || i >= data.size()) {
                break;
            }
            std::size_t sz = 0;
            unsigned shift = 0;
            while (i < data.size()) {
                const std::uint8_t b = data[i++];
                sz |= static_cast<std::size_t>(b & 0x7Fu) << shift;
                if ((b & 0x80u) == 0) {
                    break;
                }
                shift += 7;
            }
            i += sz;
        }
        return false;
    }

    for (std::size_t i = 0; i + 4 < data.size(); ++i) {
        if (data[i] == 0 && data[i + 1] == 0) {
            std::size_t sc = 0;
            if (data[i + 2] == 1) {
                sc = 3;
            } else if (data[i + 2] == 0 && i + 4 < data.size() && data[i + 3] == 1) {
                sc = 4;
            }
            if (sc > 0 && i + sc < data.size()) {
                const std::uint8_t b = data[i + sc];
                if (codec == streaming::Codec::H264) {
                    const std::uint8_t nal = b & 0x1Fu;
                    if (nal == 5 || nal == 7) {
                        return true;
                    }
                } else if (codec == streaming::Codec::Hevc) {
                    const std::uint8_t nal = (b >> 1) & 0x3Fu;
                    if (nal >= 16 && nal <= 21 || nal == 32) {
                        return true;
                    }
                }
                i += sc;
            }
        }
    }
    return false;
}

} // namespace

struct VideoCapturePipeline::Impl {
    VideoStreamParams params;
    SOCKET udp_sock = INVALID_SOCKET;
    std::atomic<bool> stop{false};
    std::atomic<bool> idr_requested{true};
    std::atomic<int> force_idr_burst{2};
    std::atomic<int> requested_bitrate_kbps{0};

    std::mutex endpoint_mutex;
    sockaddr_in client_addr{};
    bool has_client_addr = false;

    std::mutex stats_mutex;
    VideoPipelineStats stats;

    std::thread capture_thread;
    std::thread ping_thread;

    static constexpr std::size_t kRingSize = 4;
    ComPtr<ID3D11Device> d3d_dev;
    ComPtr<ID3D11DeviceContext> d3d_ctx;
    ComPtr<ID3D11VideoDevice> video_dev;
    ComPtr<ID3D11VideoContext> video_ctx;
    ComPtr<ID3D11VideoProcessorEnumerator> vp_enum;
    ComPtr<ID3D11VideoProcessor> vp;
    ComPtr<IDXGIOutput1> target_output;
    ComPtr<IDXGIOutputDuplication> duplication;
    std::array<ComPtr<ID3D11Texture2D>, kRingSize> nv12_ring;
    std::array<ComPtr<ID3D11VideoProcessorOutputView>, kRingSize> nv12_out_views;
    ComPtr<ID3D11Texture2D> nv12_staging;
    std::size_t last_good_slot = 0;

    ComPtr<IMFDXGIDeviceManager> dxgi_mgr;
    UINT dxgi_reset_token = 0;
    ComPtr<IMFTransform> encoder;
    ComPtr<ICodecAPI> codec_api;
    ComPtr<IMFMediaEventGenerator> async_events;
    bool is_async_mft = false;
    bool uses_d3d_input = false;
    bool mft_caller_alloc = false;
    int async_need_input = 0;
    streaming::Codec active_codec = streaming::Codec::H264;

    std::uint32_t frame_index = 1;
    std::uint16_t rtp_seq = 1;
    std::uint32_t stream_pkt_idx = 0;

    ~Impl() {
        StopAll();
    }

    void SetError(std::string msg) {
        log::Error("host", "{}", msg);
        std::lock_guard lock(stats_mutex);
        stats.last_error = std::move(msg);
    }

    void ReleaseMediaResources() {
        if (encoder) {
            encoder->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
            encoder->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
        }
        async_events.Reset();
        codec_api.Reset();
        encoder.Reset();
        dxgi_mgr.Reset();
        nv12_staging.Reset();
        for (std::size_t i = 0; i < kRingSize; ++i) {
            nv12_out_views[i].Reset();
            nv12_ring[i].Reset();
        }
        duplication.Reset();
        target_output.Reset();
        vp.Reset();
        vp_enum.Reset();
        video_ctx.Reset();
        video_dev.Reset();
        d3d_ctx.Reset();
        d3d_dev.Reset();
        async_need_input = 0;
        mft_caller_alloc = false;
    }

    void StopAll() {
        stop.store(true);
        if (udp_sock != INVALID_SOCKET) {
            closesocket(udp_sock);
            udp_sock = INVALID_SOCKET;
        }
        if (ping_thread.joinable()) {
            ping_thread.join();
        }
        if (capture_thread.joinable()) {
            capture_thread.join();
        }
    }

    Status InitD3dAndDuplication() {
        ComPtr<IDXGIFactory1> factory;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
            return Status::Fail("CreateDXGIFactory1 failed.");
        }

        ComPtr<IDXGIAdapter1> chosen_adapter;
        ComPtr<IDXGIOutput> chosen_output;
        const std::string want_gdi = ToLower(params.target_gdi_device);

        for (UINT a = 0;; ++a) {
            ComPtr<IDXGIAdapter1> adp;
            if (factory->EnumAdapters1(a, &adp) == DXGI_ERROR_NOT_FOUND) {
                break;
            }
            for (UINT o = 0;; ++o) {
                ComPtr<IDXGIOutput> out;
                if (adp->EnumOutputs(o, &out) == DXGI_ERROR_NOT_FOUND) {
                    break;
                }
                DXGI_OUTPUT_DESC od{};
                out->GetDesc(&od);
                const std::string gdi = ToLower(WideToUtf8(od.DeviceName));
                if (!chosen_adapter) {
                    chosen_adapter = adp;
                    chosen_output = out;
                }
                if (!want_gdi.empty() && gdi == want_gdi) {
                    chosen_adapter = adp;
                    chosen_output = out;
                    break;
                }
            }
            if (!want_gdi.empty() && chosen_output) {
                DXGI_OUTPUT_DESC od{};
                chosen_output->GetDesc(&od);
                if (ToLower(WideToUtf8(od.DeviceName)) == want_gdi) {
                    break;
                }
            }
        }

        if (!chosen_adapter || !chosen_output) {
            return Status::Fail("No active DXGI output available for desktop capture.");
        }

        const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
        D3D_FEATURE_LEVEL got_level{};
        const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
        if (FAILED(D3D11CreateDevice(chosen_adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags, levels, 2,
                                     D3D11_SDK_VERSION, &d3d_dev, &got_level, &d3d_ctx))) {
            return Status::Fail("D3D11CreateDevice failed for host capture.");
        }

        ComPtr<ID3D10Multithread> mt;
        if (SUCCEEDED(d3d_dev.As(&mt))) {
            mt->SetMultithreadProtected(TRUE);
        }
        ComPtr<IDXGIDevice> dxgi_dev;
        if (SUCCEEDED(d3d_dev.As(&dxgi_dev))) {
            dxgi_dev->SetGPUThreadPriority(7);
        }

        if (FAILED(d3d_dev.As(&video_dev)) || FAILED(d3d_ctx.As(&video_ctx))) {
            return Status::Fail("ID3D11VideoDevice/Context unavailable.");
        }

        if (FAILED(chosen_output.As(&target_output))) {
            return Status::Fail("IDXGIOutput1 unavailable.");
        }
        if (FAILED(target_output->DuplicateOutput(d3d_dev.Get(), &duplication))) {
            return Status::Fail("IDXGIOutputDuplication failed.");
        }

        DXGI_OUTDUPL_DESC dd{};
        duplication->GetDesc(&dd);
        const UINT src_w = std::max<UINT>(1, dd.ModeDesc.Width);
        const UINT src_h = std::max<UINT>(1, dd.ModeDesc.Height);

        D3D11_TEXTURE2D_DESC td{};
        td.Width = static_cast<UINT>(params.width);
        td.Height = static_cast<UINT>(params.height);
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_NV12;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_VIDEO_ENCODER;
        for (std::size_t i = 0; i < kRingSize; ++i) {
            if (FAILED(d3d_dev->CreateTexture2D(&td, nullptr, &nv12_ring[i]))) {
                td.BindFlags = D3D11_BIND_RENDER_TARGET;
                if (FAILED(d3d_dev->CreateTexture2D(&td, nullptr, &nv12_ring[i]))) {
                    return Status::Fail("CreateTexture2D(NV12) failed.");
                }
            }
        }

        D3D11_TEXTURE2D_DESC st_desc = td;
        st_desc.Usage = D3D11_USAGE_STAGING;
        st_desc.BindFlags = 0;
        st_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        (void)d3d_dev->CreateTexture2D(&st_desc, nullptr, &nv12_staging);

        D3D11_VIDEO_PROCESSOR_CONTENT_DESC cdesc{};
        cdesc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        cdesc.InputWidth = src_w;
        cdesc.InputHeight = src_h;
        cdesc.OutputWidth = td.Width;
        cdesc.OutputHeight = td.Height;
        cdesc.Usage = D3D11_VIDEO_USAGE_OPTIMAL_QUALITY;
        if (FAILED(video_dev->CreateVideoProcessorEnumerator(&cdesc, &vp_enum)) ||
            FAILED(video_dev->CreateVideoProcessor(vp_enum.Get(), 0, &vp))) {
            return Status::Fail("CreateVideoProcessor failed.");
        }

        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd{};
        ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        for (std::size_t i = 0; i < kRingSize; ++i) {
            if (FAILED(video_dev->CreateVideoProcessorOutputView(nv12_ring[i].Get(), vp_enum.Get(), &ovd,
                                                                &nv12_out_views[i]))) {
                return Status::Fail("CreateVideoProcessorOutputView failed.");
            }
        }

        if (FAILED(MFCreateDXGIDeviceManager(&dxgi_reset_token, &dxgi_mgr)) ||
            FAILED(dxgi_mgr->ResetDevice(d3d_dev.Get(), dxgi_reset_token))) {
            return Status::Fail("MFCreateDXGIDeviceManager failed.");
        }
        return {};
    }

    bool TryConfigureMft(IMFActivate* act, streaming::Codec codec, std::string& out_diag) {
        ComPtr<IMFTransform> mft;
        const HRESULT act_hr = act->ActivateObject(IID_PPV_ARGS(&mft));
        if (FAILED(act_hr)) {
            out_diag = std::format("ActivateObject=0x{:08X}", static_cast<unsigned>(act_hr));
            return false;
        }
        is_async_mft = false;
        async_events.Reset();
        async_need_input = 0;
        mft_caller_alloc = false;

        ComPtr<IMFAttributes> attrs;
        if (SUCCEEDED(mft->GetAttributes(&attrs))) {
            if (MFGetAttributeUINT32(attrs.Get(), MF_TRANSFORM_ASYNC, FALSE) == TRUE) {
                attrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
                is_async_mft = true;
                mft.As(&async_events);
            }
        }

        const HRESULT d3d_hr = mft->ProcessMessage(
            MFT_MESSAGE_SET_D3D_MANAGER, reinterpret_cast<ULONG_PTR>(dxgi_mgr.Get()));
        uses_d3d_input = SUCCEEDED(d3d_hr);

        const UINT32 bitrate_bps = static_cast<UINT32>(std::clamp(params.bitrate_kbps, 1000, 250000)) * 1000u;
        ComPtr<IMFMediaType> out_type;
        MFCreateMediaType(&out_type);
        out_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        out_type->SetGUID(MF_MT_SUBTYPE, CodecToSubtype(codec));
        out_type->SetUINT32(MF_MT_AVG_BITRATE, bitrate_bps);
        MFSetAttributeSize(out_type.Get(), MF_MT_FRAME_SIZE, static_cast<UINT32>(params.width),
                           static_cast<UINT32>(params.height));
        MFSetAttributeRatio(out_type.Get(), MF_MT_FRAME_RATE, static_cast<UINT32>(params.fps), 1);
        MFSetAttributeRatio(out_type.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        out_type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        bool set_profile = false;
        if (codec == streaming::Codec::H264) {
            out_type->SetUINT32(MF_MT_MPEG2_PROFILE, 100u);
            set_profile = true;
        } else if (codec == streaming::Codec::Hevc) {
            out_type->SetUINT32(MF_MT_MPEG2_PROFILE, params.hdr ? 2u : 1u);
            set_profile = true;
        }
        HRESULT out_hr = mft->SetOutputType(0, out_type.Get(), 0);
        if (FAILED(out_hr) && set_profile) {
            out_type->DeleteItem(MF_MT_MPEG2_PROFILE);
            out_hr = mft->SetOutputType(0, out_type.Get(), 0);
        }
        if (FAILED(out_hr)) {
            out_diag = std::format("SetOutputType=0x{:08X}", static_cast<unsigned>(out_hr));
            act->ShutdownObject();
            return false;
        }

        ComPtr<IMFMediaType> in_type;
        MFCreateMediaType(&in_type);
        in_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        in_type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
        MFSetAttributeSize(in_type.Get(), MF_MT_FRAME_SIZE, static_cast<UINT32>(params.width),
                           static_cast<UINT32>(params.height));
        MFSetAttributeRatio(in_type.Get(), MF_MT_FRAME_RATE, static_cast<UINT32>(params.fps), 1);
        MFSetAttributeRatio(in_type.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        in_type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        const HRESULT in_hr = mft->SetInputType(0, in_type.Get(), 0);
        if (FAILED(in_hr)) {
            out_diag = std::format("SetInputType=0x{:08X}", static_cast<unsigned>(in_hr));
            act->ShutdownObject();
            return false;
        }

        MFT_OUTPUT_STREAM_INFO osi{};
        if (SUCCEEDED(mft->GetOutputStreamInfo(0, &osi))) {
            mft_caller_alloc = (osi.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES |
                                              MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) == 0;
        }

        encoder = mft;
        active_codec = codec;
        encoder.As(&codec_api);
        if (codec_api) {
            VARIANT v{};
            v.vt = VT_BOOL;
            v.boolVal = VARIANT_TRUE;
            codec_api->SetValue(&CODECAPI_AVLowLatencyMode, &v);

            v.vt = VT_UI4;
            v.ulVal = 0;
            codec_api->SetValue(&CODECAPI_AVEncMPVDefaultBPictureCount, &v);

            v.ulVal = eAVEncCommonRateControlMode_PeakConstrainedVBR;
            codec_api->SetValue(&CODECAPI_AVEncCommonRateControlMode, &v);

            v.ulVal = bitrate_bps;
            codec_api->SetValue(&CODECAPI_AVEncCommonMeanBitRate, &v);
            v.ulVal = static_cast<ULONG>(static_cast<double>(bitrate_bps) * 1.15);
            codec_api->SetValue(&CODECAPI_AVEncCommonMaxBitRate, &v);

            const ULONG buf_bytes = std::clamp<ULONG>(bitrate_bps / 8u, 2u * 1024u * 1024u, 16u * 1024u * 1024u);
            v.ulVal = buf_bytes;
            codec_api->SetValue(&CODECAPI_AVEncCommonBufferSize, &v);

            v.ulVal = 70;
            codec_api->SetValue(&CODECAPI_AVEncCommonQualityVsSpeed, &v);

            v.ulVal = static_cast<ULONG>(std::max(30, params.fps)) * 5u;
            codec_api->SetValue(&CODECAPI_AVEncMPVGOPSize, &v);
        }

        encoder->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
        encoder->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
        return true;
    }

    Status InitEncoder() {
        std::vector<streaming::Codec> order;
        if (params.codec == streaming::Codec::Auto) {
            order = {streaming::Codec::Av1, streaming::Codec::Hevc, streaming::Codec::H264};
        } else {
            order = {params.codec};
        }

        std::string last_diag;
        for (const streaming::Codec c : order) {
            MFT_REGISTER_TYPE_INFO out_info{MFMediaType_Video, CodecToSubtype(c)};
            IMFActivate** acts = nullptr;
            UINT32 count = 0;
            if (FAILED(MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER,
                                 MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER,
                                 nullptr, &out_info, &acts, &count))) {
                continue;
            }
            bool ok = false;
            for (UINT32 i = 0; i < count && !ok; ++i) {
                if (acts[i] && TryConfigureMft(acts[i], c, last_diag)) {
                    ok = true;
                }
            }
            for (UINT32 i = 0; i < count; ++i) {
                if (acts[i]) {
                    acts[i]->Release();
                }
            }
            CoTaskMemFree(acts);
            if (ok) {
                std::lock_guard lock(stats_mutex);
                stats.active_codec = streaming::ToString(active_codec);
                stats.last_error.clear();
                return {};
            }
        }

        if (params.codec == streaming::Codec::H264 || params.codec == streaming::Codec::Auto) {
            // Software MFT fallback (e.g., H264 MSFT) when requested codec is H264 or Auto.
            MFT_REGISTER_TYPE_INFO out_info{MFMediaType_Video, MFVideoFormat_H264};
            IMFActivate** acts = nullptr;
            UINT32 count = 0;
            if (SUCCEEDED(MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER,
                                    MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_ASYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER,
                                    nullptr, &out_info, &acts, &count))) {
                bool ok = false;
                for (UINT32 i = 0; i < count && !ok; ++i) {
                    if (acts[i] && TryConfigureMft(acts[i], streaming::Codec::H264, last_diag)) {
                        ok = true;
                    }
                }
                for (UINT32 i = 0; i < count; ++i) {
                    if (acts[i]) {
                        acts[i]->Release();
                    }
                }
                CoTaskMemFree(acts);
                if (ok) {
                    std::lock_guard lock(stats_mutex);
                    stats.active_codec = "h264-sw";
                    stats.last_error.clear();
                    return {};
                }
            }
        }
        return Status::Fail(last_diag.empty()
                                ? std::format("No MFT encoder available for {}.", streaming::ToString(params.codec))
                                : std::format("Encoder init failed for {}: {}", streaming::ToString(params.codec),
                                              last_diag));
    }

    void PacketizeAndSendFrame(std::span<const std::uint8_t> bitstream,
                               bool is_idr,
                               std::uint16_t latency_tenth_ms,
                               std::uint32_t ts_90khz) {
        sockaddr_in dst{};
        {
            std::lock_guard lock(endpoint_mutex);
            if (!has_client_addr) {
                return;
            }
            dst = client_addr;
        }
        if (bitstream.empty()) {
            return;
        }

        // Prepend 8-byte Moonlight FRAME_HEADER (header_type = 0x01, matched by ParseApolloFrameHeader).
        std::vector<std::uint8_t> payload(8 + bitstream.size(), 0);
        payload[0] = 0x01u;
        WriteLe16(payload.data() + 1, latency_tenth_ms);
        payload[3] = is_idr ? 2u : 1u;
        WriteLe16(payload.data() + 6, 0);
        std::memcpy(payload.data() + 8, bitstream.data(), bitstream.size());

        const std::size_t max_chunk = static_cast<std::size_t>(std::clamp(params.packet_size, 512, 1392));
        const std::size_t total_data_shards = std::max<std::size_t>(1, (payload.size() + max_chunk - 1) / max_chunk);
        const std::uint16_t last_len = static_cast<std::uint16_t>(
            payload.size() - (total_data_shards - 1) * max_chunk);
        WriteLe16(payload.data() + 4, last_len);

        // ApolloVideoDepacketizer supports up to 4 FEC blocks of up to 64 data shards each.
        constexpr std::size_t kMaxShardsPerBlock = 64;
        const std::size_t block_count = std::min<std::size_t>(4, (total_data_shards + kMaxShardsPerBlock - 1) / kMaxShardsPerBlock);
        const std::size_t shards_per_block = (total_data_shards + block_count - 1) / block_count;

        const std::uint32_t f_idx = frame_index++;
        const std::uint8_t fec_pct = static_cast<std::uint8_t>(std::clamp(params.fec_percentage, 0, 50));

        auto stamp_header = [&](std::uint8_t* pkt,
                                std::size_t rtp_seq_val,
                                std::uint32_t spi,
                                std::uint8_t flags,
                                std::uint8_t block_idx,
                                std::uint8_t b_count,
                                std::uint16_t shard_idx,
                                std::uint16_t d_shards) {
            pkt[0] = 0x90u; // RTP v2 + extension bit -> 16-byte RTP header
            pkt[1] = 0x00u;
            WriteBe16(pkt + 2, static_cast<std::uint16_t>(rtp_seq_val & 0xFFFFu));
            WriteBe32(pkt + 4, ts_90khz);
            std::uint8_t* nv = pkt + 16;
            WriteLe32(nv + 0, spi);
            WriteLe32(nv + 4, f_idx);
            nv[8] = flags;
            nv[9] = 0x00u;
            nv[10] = 0x00u;
            nv[11] = static_cast<std::uint8_t>((block_idx << 4) | ((b_count - 1) << 6));
            const std::uint32_t fec_info = (static_cast<std::uint32_t>(shard_idx) << 12) |
                                           (static_cast<std::uint32_t>(d_shards) << 22) |
                                           (static_cast<std::uint32_t>(fec_pct) << 4);
            WriteLe32(nv + 12, fec_info);
        };

        std::uint64_t sent_count = 0;
        std::size_t global_shard = 0;
        for (std::size_t b = 0; b < block_count; ++b) {
            const std::size_t start_shard = b * shards_per_block;
            const std::size_t end_shard = std::min(total_data_shards, start_shard + shards_per_block);
            const std::size_t k = end_shard - start_shard;
            const std::size_t block_payload_max = (k == 1) ? (payload.size() - start_shard * max_chunk) : max_chunk;
            const std::size_t uniform_pkt_size = 32 + block_payload_max;

            std::vector<std::vector<std::uint8_t>> data_pkts(k, std::vector<std::uint8_t>(uniform_pkt_size, 0));
            for (std::size_t s = 0; s < k; ++s) {
                const std::size_t g = start_shard + s;
                const std::size_t p_off = g * max_chunk;
                const std::size_t p_len = std::min(max_chunk, payload.size() - p_off);
                std::memcpy(data_pkts[s].data() + 32, payload.data() + p_off, p_len);

                std::uint8_t flags = 0x01u; // CONTAINS_PIC_DATA
                if (g == 0) {
                    flags |= 0x04u; // SOF
                }
                if (g + 1 == total_data_shards) {
                    flags |= 0x02u; // EOF
                }
                const std::uint32_t spi = (stream_pkt_idx++) << 8;
                stamp_header(data_pkts[s].data(), rtp_seq++, spi, flags, static_cast<std::uint8_t>(b),
                             static_cast<std::uint8_t>(block_count), static_cast<std::uint16_t>(s),
                             static_cast<std::uint16_t>(k));
                sendto(udp_sock, reinterpret_cast<const char*>(data_pkts[s].data()),
                       static_cast<int>(data_pkts[s].size()), 0,
                       reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
                ++sent_count;
                ++global_shard;
            }

            if (fec_pct > 0 && k > 0) {
                const std::size_t m = std::min<std::size_t>((k * fec_pct + 99u) / 100u, 255u - k);
                if (m > 0) {
                    std::vector<std::vector<std::uint8_t>> parity = streaming::EncodeNanoRsParity(data_pkts, m);
                    for (std::size_t r = 0; r < parity.size(); ++r) {
                        const std::uint32_t spi = (stream_pkt_idx++) << 8;
                        stamp_header(parity[r].data(), rtp_seq++, spi, 0x00u, static_cast<std::uint8_t>(b),
                                     static_cast<std::uint8_t>(block_count), static_cast<std::uint16_t>(k + r),
                                     static_cast<std::uint16_t>(k));
                        sendto(udp_sock, reinterpret_cast<const char*>(parity[r].data()),
                               static_cast<int>(parity[r].size()), 0,
                               reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
                        ++sent_count;
                    }
                }
            }
        }

        std::lock_guard lock(stats_mutex);
        stats.frames_encoded++;
        stats.packets_sent += sent_count;
    }

    bool ProcessMftOutputSample(IMFSample* sample, std::uint16_t latency_tenth_ms, std::uint32_t ts_90khz) {
        if (!sample) {
            return false;
        }
        ComPtr<IMFMediaBuffer> out_buf;
        if (FAILED(sample->ConvertToContiguousBuffer(&out_buf))) {
            return false;
        }
        BYTE* ptr = nullptr;
        DWORD len = 0;
        bool emitted = false;
        if (SUCCEEDED(out_buf->Lock(&ptr, nullptr, &len)) && ptr && len > 0) {
            UINT32 clean_point = 0;
            const bool is_cp =
                SUCCEEDED(sample->GetUINT32(MFSampleExtension_CleanPoint, &clean_point)) && clean_point != 0;
            const std::span<const std::uint8_t> bytes(ptr, len);
            const bool is_idr = is_cp || ContainsKeyframeNal(active_codec, bytes);
            PacketizeAndSendFrame(bytes, is_idr, latency_tenth_ms, ts_90khz);
            out_buf->Unlock();
            emitted = true;
        }
        return emitted;
    }

    bool PullOneMftOutput(std::uint16_t latency_tenth_ms, std::uint32_t ts_90khz, bool& out_emitted) {
        out_emitted = false;
        while (!stop.load()) {
            ComPtr<IMFSample> caller_sample;
            if (mft_caller_alloc) {
                MFT_OUTPUT_STREAM_INFO osi{};
                if (FAILED(encoder->GetOutputStreamInfo(0, &osi))) {
                    return false;
                }
                MFCreateSample(&caller_sample);
                ComPtr<IMFMediaBuffer> buf;
                MFCreateMemoryBuffer(std::max<DWORD>(osi.cbSize, 1024u * 1024u), &buf);
                caller_sample->AddBuffer(buf.Get());
            }
            MFT_OUTPUT_DATA_BUFFER odb{};
            odb.dwStreamID = 0;
            odb.pSample = caller_sample.Get();
            DWORD status = 0;
            const HRESULT hr = encoder->ProcessOutput(0, 1, &odb, &status);
            if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
                if (odb.pEvents) {
                    odb.pEvents->Release();
                }
                ComPtr<IMFMediaType> nt;
                if (SUCCEEDED(encoder->GetOutputAvailableType(0, 0, &nt))) {
                    encoder->SetOutputType(0, nt.Get(), 0);
                }
                continue;
            }
            if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
                if (odb.pEvents) {
                    odb.pEvents->Release();
                }
                return true;
            }
            if (FAILED(hr) || !odb.pSample) {
                if (odb.pEvents) {
                    odb.pEvents->Release();
                }
                return false;
            }
            if (ProcessMftOutputSample(odb.pSample, latency_tenth_ms, ts_90khz)) {
                out_emitted = true;
            }
            if (!mft_caller_alloc) {
                odb.pSample->Release();
            }
            if (odb.pEvents) {
                odb.pEvents->Release();
            }
            return true;
        }
        return false;
    }

    bool DrainAsyncEvents(std::uint16_t latency_tenth_ms, std::uint32_t ts_90khz, bool& out_emitted) {
        out_emitted = false;
        if (!async_events) {
            return false;
        }
        while (!stop.load()) {
            ComPtr<IMFMediaEvent> ev;
            const HRESULT hr = async_events->GetEvent(MF_EVENT_FLAG_NO_WAIT, &ev);
            if (hr == MF_E_NO_EVENTS_AVAILABLE) {
                return true;
            }
            if (FAILED(hr) || !ev) {
                return false;
            }
            MediaEventType mt = MEUnknown;
            ev->GetType(&mt);
            if (mt == METransformNeedInput) {
                ++async_need_input;
            } else if (mt == METransformHaveOutput) {
                bool emitted_one = false;
                if (PullOneMftOutput(latency_tenth_ms, ts_90khz, emitted_one) && emitted_one) {
                    out_emitted = true;
                }
            } else if (mt == MEError) {
                HRESULT ev_hr = E_FAIL;
                ev->GetStatus(&ev_hr);
                SetError(std::format("MFT async MEError=0x{:08X}", static_cast<unsigned>(ev_hr)));
                return false;
            }
        }
        return true;
    }

    void DrainOutputSync(std::uint16_t latency_tenth_ms, std::uint32_t ts_90khz) {
        while (!stop.load()) {
            bool emitted = false;
            if (!PullOneMftOutput(latency_tenth_ms, ts_90khz, emitted) || !emitted) {
                break;
            }
        }
    }

    bool CopySlotToStagingMemory(std::size_t slot, IMFMediaBuffer* buf, DWORD nv12_sz) {
        if (!nv12_staging || slot >= kRingSize || !nv12_ring[slot]) {
            return false;
        }
        d3d_ctx->CopyResource(nv12_staging.Get(), nv12_ring[slot].Get());
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(d3d_ctx->Map(nv12_staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
            return false;
        }
        BYTE* dst = nullptr;
        DWORD max_len = 0;
        const bool locked = SUCCEEDED(buf->Lock(&dst, &max_len, nullptr)) && dst && max_len >= nv12_sz;
        if (locked) {
            const UINT w = static_cast<UINT>(params.width);
            const UINT h = static_cast<UINT>(params.height);
            const UINT uv_h = h / 2u;
            const auto* src = static_cast<const BYTE*>(mapped.pData);
            for (UINT y = 0; y < h; ++y) {
                std::memcpy(dst + static_cast<std::size_t>(y) * w,
                            src + static_cast<std::size_t>(y) * mapped.RowPitch, w);
            }
            BYTE* uv_dst = dst + static_cast<std::size_t>(w) * h;
            const BYTE* uv_src = src + static_cast<std::size_t>(mapped.RowPitch) * h;
            for (UINT y = 0; y < uv_h; ++y) {
                std::memcpy(uv_dst + static_cast<std::size_t>(y) * w,
                            uv_src + static_cast<std::size_t>(y) * mapped.RowPitch, w);
            }
            buf->Unlock();
            buf->SetCurrentLength(nv12_sz);
        }
        d3d_ctx->Unmap(nv12_staging.Get(), 0);
        return locked;
    }

    bool SubmitNv12SampleToMft(std::size_t slot,
                              std::uint64_t sample_time_100ns,
                              std::uint64_t duration_100ns,
                              std::uint16_t latency_tenth_ms,
                              std::uint32_t ts_90khz) {
        if (is_async_mft) {
            bool dummy_emitted = false;
            if (!DrainAsyncEvents(latency_tenth_ms, ts_90khz, dummy_emitted)) {
                return false;
            }
            for (int wait = 0; wait < 20 && async_need_input <= 0 && !stop.load(); ++wait) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                if (!DrainAsyncEvents(latency_tenth_ms, ts_90khz, dummy_emitted)) {
                    return false;
                }
            }
            if (async_need_input <= 0) {
                return false;
            }
        }

        const bool want_idr = idr_requested.exchange(false) || (force_idr_burst.load() > 0);
        if (want_idr && force_idr_burst.load() > 0) {
            force_idr_burst.fetch_sub(1);
        }
        if (want_idr && codec_api) {
            VARIANT v{};
            v.vt = VT_UI4;
            v.ulVal = 1;
            codec_api->SetValue(&CODECAPI_AVEncVideoForceKeyFrame, &v);
        }

        const int new_br = requested_bitrate_kbps.exchange(0);
        if (new_br > 0 && codec_api) {
            VARIANT v{};
            v.vt = VT_UI4;
            v.ulVal = static_cast<ULONG>(new_br) * 1000u;
            codec_api->SetValue(&CODECAPI_AVEncCommonMeanBitRate, &v);
            v.ulVal = static_cast<ULONG>(static_cast<double>(new_br) * 1150.0);
            codec_api->SetValue(&CODECAPI_AVEncCommonMaxBitRate, &v);
        }

        ComPtr<IMFSample> sample;
        MFCreateSample(&sample);
        ComPtr<IMFMediaBuffer> buf;
        if (uses_d3d_input) {
            if (slot >= kRingSize || !nv12_ring[slot] ||
                FAILED(MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D), nv12_ring[slot].Get(), 0, FALSE, &buf))) {
                return false;
            }
        } else {
            const DWORD nv12_sz =
                static_cast<DWORD>(static_cast<std::size_t>(params.width) * static_cast<std::size_t>(params.height) * 3 / 2);
            if (FAILED(MFCreateMemoryBuffer(nv12_sz, &buf)) || !CopySlotToStagingMemory(slot, buf.Get(), nv12_sz)) {
                return false;
            }
        }
        sample->AddBuffer(buf.Get());
        sample->SetSampleTime(static_cast<LONGLONG>(sample_time_100ns));
        sample->SetSampleDuration(static_cast<LONGLONG>(duration_100ns));

        const HRESULT in_hr = encoder->ProcessInput(0, sample.Get(), 0);
        if (FAILED(in_hr)) {
            SetError(std::format("MFT ProcessInput failed=0x{:08X}", static_cast<unsigned>(in_hr)));
            return false;
        }

        if (!is_async_mft) {
            DrainOutputSync(latency_tenth_ms, ts_90khz);
            return true;
        }

        --async_need_input;
        for (int wait = 0; wait < 12 && !stop.load(); ++wait) {
            bool emitted = false;
            if (!DrainAsyncEvents(latency_tenth_ms, ts_90khz, emitted)) {
                return false;
            }
            if (emitted) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return true;
    }

    void RunPingThread() {
        std::array<char, 256> buf{};
        while (!stop.load()) {
            fd_set fds;
            FD_ZERO(&fds);
            FD_SET(udp_sock, &fds);
            timeval tv{0, 100000};
            if (select(0, &fds, nullptr, nullptr, &tv) <= 0) {
                continue;
            }
            sockaddr_in from{};
            int flen = sizeof(from);
            const int n = recvfrom(udp_sock, buf.data(), static_cast<int>(buf.size()), 0,
                                   reinterpret_cast<sockaddr*>(&from), &flen);
            if (n > 0) {
                bool changed = false;
                {
                    std::lock_guard lock(endpoint_mutex);
                    if (!has_client_addr || client_addr.sin_addr.s_addr != from.sin_addr.s_addr ||
                        client_addr.sin_port != from.sin_port) {
                        changed = true;
                    }
                    client_addr = from;
                    has_client_addr = true;
                }
                {
                    std::lock_guard lock(stats_mutex);
                    stats.client_ping_received = true;
                }
                if (changed) {
                    force_idr_burst.store(2);
                    idr_requested.store(true);
                }
            }
        }
    }

    void RunCaptureLoop() {
        timeBeginPeriod(1);
        DWORD mmcss_task = 0;
        HANDLE avrt_handle = AvSetMmThreadCharacteristicsW(L"Games", &mmcss_task);
        const HRESULT com_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        MFStartup(MF_VERSION, MFSTARTUP_LITE);

        const auto fail_exit = [&] {
            ReleaseMediaResources();
            if (avrt_handle) {
                AvRevertMmThreadCharacteristics(avrt_handle);
            }
            timeEndPeriod(1);
            MFShutdown();
            if (com_hr == S_OK || com_hr == S_FALSE) {
                CoUninitialize();
            }
        };

        Status d3d_st = Status::Fail("D3D11 init failed.");
        for (int attempt = 0; attempt < 3 && !stop.load(); ++attempt) {
            d3d_st = InitD3dAndDuplication();
            if (d3d_st.ok) {
                break;
            }
            ReleaseMediaResources();
            if (attempt + 1 < 3 && !stop.load()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(150));
            }
        }
        if (!d3d_st.ok) {
            SetError(d3d_st.error);
            fail_exit();
            return;
        }
        if (const Status enc_st = InitEncoder(); !enc_st.ok) {
            SetError(enc_st.error);
            fail_exit();
            return;
        }

        const std::uint64_t frame_dur_100ns = 10000000ULL / static_cast<std::uint64_t>(std::max(30, params.fps));
        const auto frame_interval = std::chrono::microseconds(1000000 / std::max(30, params.fps));
        auto next_tick = std::chrono::steady_clock::now();
        std::uint64_t sample_pts = 0;
        bool has_converted_frame = false;
        auto fps_window_start = next_tick;
        std::uint64_t prev_encoded_frames = 0;

        while (!stop.load()) {
            const auto t0 = std::chrono::steady_clock::now();
            ComPtr<IDXGIResource> res;
            DXGI_OUTDUPL_FRAME_INFO fi{};
            const UINT acq_ms = has_converted_frame ? 8u : 50u;
            const HRESULT acr = duplication->AcquireNextFrame(acq_ms, &fi, &res);
            if (acr == DXGI_ERROR_ACCESS_LOST) {
                duplication.Reset();
                if (FAILED(target_output->DuplicateOutput(d3d_dev.Get(), &duplication))) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(50));
                }
                idr_requested.store(true);
                continue;
            }
            if (SUCCEEDED(acr)) {
                ComPtr<ID3D11Texture2D> src_tex;
                if (SUCCEEDED(res.As(&src_tex))) {
                    const std::size_t write_slot = has_converted_frame ? ((last_good_slot + 1) % kRingSize) : 0;
                    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd{};
                    ivd.FourCC = 0;
                    ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
                    ComPtr<ID3D11VideoProcessorInputView> in_view;
                    if (SUCCEEDED(video_dev->CreateVideoProcessorInputView(src_tex.Get(), vp_enum.Get(), &ivd, &in_view)) &&
                        nv12_out_views[write_slot]) {
                        D3D11_VIDEO_PROCESSOR_STREAM stream{};
                        stream.Enable = TRUE;
                        stream.pInputSurface = in_view.Get();
                        video_ctx->VideoProcessorBlt(vp.Get(), nv12_out_views[write_slot].Get(), 0, 1, &stream);
                        d3d_ctx->Flush();
                        last_good_slot = write_slot;
                        has_converted_frame = true;
                    }
                }
                duplication->ReleaseFrame();
            }

            bool ready_for_client = false;
            {
                std::lock_guard lock(endpoint_mutex);
                ready_for_client = has_client_addr;
            }

            if (has_converted_frame && ready_for_client) {
                const auto enc_start = std::chrono::steady_clock::now();
                const auto elapsed_us =
                    std::chrono::duration_cast<std::chrono::microseconds>(enc_start - t0).count();
                const std::uint16_t tenth_ms = static_cast<std::uint16_t>(std::clamp<long long>(elapsed_us / 100, 1, 500));
                const std::uint32_t ts90 = static_cast<std::uint32_t>((sample_pts * 9ULL) / 1000ULL);
                if (SubmitNv12SampleToMft(last_good_slot, sample_pts, frame_dur_100ns, tenth_ms, ts90)) {
                    sample_pts += frame_dur_100ns;
                }
            }

            const auto now = std::chrono::steady_clock::now();
            if (now - fps_window_start >= std::chrono::seconds(1)) {
                const double dt = std::chrono::duration<double>(now - fps_window_start).count();
                std::lock_guard lock(stats_mutex);
                const std::uint64_t delta = stats.frames_encoded - prev_encoded_frames;
                stats.encoded_fps = static_cast<double>(delta) / dt;
                prev_encoded_frames = stats.frames_encoded;
                fps_window_start = now;
            }

            next_tick += frame_interval;
            if (next_tick > now) {
                std::this_thread::sleep_until(next_tick);
            } else {
                next_tick = now;
            }
        }

        fail_exit();
    }
};

VideoCapturePipeline::VideoCapturePipeline() = default;

VideoCapturePipeline::~VideoCapturePipeline() {
    Stop();
}

Status VideoCapturePipeline::ReservePort(std::uint16_t bind_port, std::string_view client_ip) {
    Stop();
    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);

    auto impl = std::make_unique<Impl>();
    impl->params.video_bind_port = bind_port;
    impl->params.client_ip = std::string(client_ip);

    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) {
        return Status::Fail("Failed creating UDP socket for video stream.");
    }
    int sndbuf = 4 * 1024 * 1024;
    setsockopt(s, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&sndbuf), sizeof(sndbuf));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(bind_port);
    if (bind(s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
        closesocket(s);
        return Status::Fail("Failed binding UDP video stream socket.");
    }
    sockaddr_in bound{};
    int len = sizeof(bound);
    if (getsockname(s, reinterpret_cast<sockaddr*>(&bound), &len) == 0) {
        bound_port_.store(ntohs(bound.sin_port));
    }

    if (!client_ip.empty()) {
        sockaddr_in ca{};
        ca.sin_family = AF_INET;
        ca.sin_port = htons(47998);
        const std::string ip_s(client_ip);
        if (inet_pton(AF_INET, ip_s.c_str(), &ca.sin_addr) == 1) {
            impl->client_addr = ca;
        }
    }

    impl->udp_sock = s;
    impl_ = std::move(impl);
    running_.store(false);
    impl_->ping_thread = std::thread(&Impl::RunPingThread, impl_.get());
    return {};
}

Status VideoCapturePipeline::Start(const VideoStreamParams& params) {
    if (impl_ && impl_->udp_sock != INVALID_SOCKET && !running_.load()) {
        impl_->params = params;
        impl_->force_idr_burst.store(2);
        impl_->idr_requested.store(true);
        running_.store(true);
        impl_->capture_thread = std::thread(&Impl::RunCaptureLoop, impl_.get());
        return {};
    }

    const Status st = ReservePort(params.video_bind_port, params.client_ip);
    if (!st.ok) {
        return st;
    }
    impl_->params = params;
    running_.store(true);
    impl_->capture_thread = std::thread(&Impl::RunCaptureLoop, impl_.get());
    return {};
}

void VideoCapturePipeline::Stop() {
    if (!impl_) {
        return;
    }
    impl_->StopAll();
    impl_.reset();
    running_.store(false);
    bound_port_.store(0);
}

void VideoCapturePipeline::RequestIdr() {
    if (impl_) {
        impl_->idr_requested.store(true);
    }
}

void VideoCapturePipeline::SetTargetBitrateKbps(int kbps) {
    if (impl_ && kbps >= 1000) {
        impl_->requested_bitrate_kbps.store(kbps);
    }
}

void VideoCapturePipeline::SetClientEndpoint(std::string_view ip, std::uint16_t port) {
    if (!impl_ || ip.empty() || port == 0) {
        return;
    }
    sockaddr_in ca{};
    ca.sin_family = AF_INET;
    ca.sin_port = htons(port);
    const std::string ip_s(ip);
    if (inet_pton(AF_INET, ip_s.c_str(), &ca.sin_addr) == 1) {
        std::lock_guard lock(impl_->endpoint_mutex);
        impl_->client_addr = ca;
        impl_->has_client_addr = true;
    }
}

VideoPipelineStats VideoCapturePipeline::Stats() const {
    if (!impl_) {
        return {};
    }
    std::lock_guard lock(impl_->stats_mutex);
    return impl_->stats;
}

} // namespace den::host
