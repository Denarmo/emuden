// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "den/host/video_capture_win.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <avrt.h>
#include <codecapi.h>
#include <d3d11.h>
#include <d3dcompiler.h>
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
#include <condition_variable>
#include <cstring>
#include <deque>
#include <format>
#include <mutex>
#include <optional>
#include <span>
#include <string_view>
#include <thread>
#include <vector>

#include "den/base/files.h"
#include "den/base/log.h"
#include "den/host/parent_lan_bridge_win.h"
#include "den/streaming/denwave.h"
#include "den/streaming/fec.h"
#include "nvenc_encoder_win.h"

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

std::uint64_t NowSteadyMs() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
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
    bool punch_pending = false;
    std::chrono::steady_clock::time_point punch_deadline{};
    std::chrono::steady_clock::time_point last_punch_sent{};
    std::string external_ip;

    std::mutex stats_mutex;
    VideoPipelineStats stats;

    std::thread capture_thread;
    std::thread sender_thread;
    std::thread ping_thread;

    struct EncodedFrameJob {
        std::vector<std::uint8_t> bitstream;
        bool is_idr = false;
        std::uint16_t latency_tenth_ms = 0;
        std::uint32_t ts_90khz = 0;
    };
    std::mutex sender_mutex;
    std::condition_variable sender_cv;
    std::deque<EncodedFrameJob> sender_queue;
    static constexpr std::size_t kMaxSenderQueue = 2;

    static constexpr std::size_t kRingSize = 4;
    ComPtr<IDXGIFactory1> dxgi_factory;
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
    ComPtr<ID3D11Texture2D> desktop_bgra;
    ComPtr<ID3D11VideoProcessorInputView> desktop_in_view;
    ComPtr<ID3D11Texture2D> compose_bgra;
    ComPtr<ID3D11RenderTargetView> compose_rtv;
    ComPtr<ID3D11VideoProcessorInputView> compose_in_view;
    ComPtr<ID3D11VertexShader> cursor_vs;
    ComPtr<ID3D11PixelShader> cursor_ps;
    ComPtr<ID3D11BlendState> cursor_blend;
    ComPtr<ID3D11SamplerState> cursor_sampler;
    ComPtr<ID3D11RasterizerState> cursor_raster;
    ComPtr<ID3D11Texture2D> cursor_tex;
    ComPtr<ID3D11ShaderResourceView> cursor_srv;
    ComPtr<ID3D11Texture2D> nv12_staging;
    ComPtr<ID3D11Texture2D> bgra_staging;
    ComPtr<ID3D11Texture2D> bgra_scaled;
    ComPtr<ID3D11VideoProcessorOutputView> bgra_scaled_out_view;
    bool ring_is_p010 = false;
    std::size_t last_good_slot = 0;

    struct AsyncInFlightJob {
        std::size_t slot = 0;
        std::chrono::steady_clock::time_point acq_done{};
        std::chrono::steady_clock::time_point submit_time{};
        std::uint32_t ts_90khz = 0;
        bool is_fresh = true;
        bool force_idr = false;
    };
    static constexpr std::size_t kMaxAsyncInFlight = 2;
    std::thread encode_thread;
    std::mutex encode_mutex;
    std::condition_variable encode_cv;
    std::condition_variable slot_free_cv;
    std::deque<AsyncInFlightJob> async_in_flight_queue;
    std::array<bool, kRingSize> slot_in_use{};
    std::atomic<bool> encode_stop{false};
    std::atomic<bool> encoder_needs_reinit{false};

    // Kept across capture-session recycles so RTP/encoder timestamps remain monotonic.
    std::chrono::steady_clock::time_point stream_start{};
    std::uint64_t last_sample_pts = 0;
    bool has_encoded_any = false;

    RECT output_desktop_rect{};
    UINT src_width = 0;
    UINT src_height = 0;
    DXGI_FORMAT src_format = DXGI_FORMAT_B8G8R8A8_UNORM;
    bool has_dxgi_pointer = false;
    bool dxgi_has_shape = false;
    bool dxgi_shape_has_opaque = false;
    bool dxgi_pointer_visible = false;
    int dxgi_pointer_x = 0;
    int dxgi_pointer_y = 0;
    bool cursor_visible = false;
    int cursor_x = 0;
    int cursor_y = 0;
    int cursor_w = 0;
    int cursor_h = 0;
    int cursor_hot_x = 0;
    int cursor_hot_y = 0;
    int uploaded_cursor_w = 0;
    int uploaded_cursor_h = 0;
    int last_cursor_metric_px = 0;
    std::uint64_t last_probe_cache_ms = 0;
    bool has_probe_cache = false;
    bool cached_desktop_non_default = false;
    bool cached_fullscreen_clipped = false;
    bool cached_no_hw_mouse = false;
    int cached_cursor_metric_px = 0;
    RECT cached_probe_rect{};
    HCURSOR last_win32_cursor = nullptr;
    bool last_cursor_from_dxgi = false;
    bool has_fallback_cursor_pos = false;
    int fallback_cursor_screen_x = 0;
    int fallback_cursor_screen_y = 0;
    std::vector<std::uint8_t> dxgi_shape_raw;
    std::vector<std::uint8_t> cursor_bgra;
    bool cursor_shape_dirty = false;
    std::atomic<std::uint64_t> last_mouse_input_ms{0};
    std::atomic<bool> cursor_hidden{false};
    std::mutex observed_cursor_mu;
    ObservedCursorSnapshot observed_cursor{};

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
    NvEncEncoder nvenc;
    std::unique_ptr<streaming::DenWaveEncoder> denwave;
    std::vector<std::uint8_t> encoded_scratch;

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
        nvenc.Shutdown();
        denwave.reset();
        encoded_scratch.clear();
        if (encoder) {
            encoder->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
            encoder->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
        }
        async_events.Reset();
        codec_api.Reset();
        encoder.Reset();
        dxgi_mgr.Reset();
        bgra_scaled_out_view.Reset();
        bgra_scaled.Reset();
        bgra_staging.Reset();
        nv12_staging.Reset();
        ring_is_p010 = false;
        cursor_srv.Reset();
        cursor_tex.Reset();
        cursor_raster.Reset();
        cursor_sampler.Reset();
        cursor_blend.Reset();
        cursor_ps.Reset();
        cursor_vs.Reset();
        compose_in_view.Reset();
        compose_rtv.Reset();
        compose_bgra.Reset();
        desktop_in_view.Reset();
        desktop_bgra.Reset();
        for (std::size_t i = 0; i < kRingSize; ++i) {
            nv12_out_views[i].Reset();
            nv12_ring[i].Reset();
        }
        has_dxgi_pointer = false;
        dxgi_has_shape = false;
        dxgi_pointer_visible = false;
        dxgi_pointer_x = 0;
        dxgi_pointer_y = 0;
        cursor_visible = false;
        cursor_w = 0;
        cursor_h = 0;
        uploaded_cursor_w = 0;
        uploaded_cursor_h = 0;
        last_cursor_metric_px = 0;
        last_win32_cursor = nullptr;
        cursor_shape_dirty = false;
        duplication.Reset();
        target_output.Reset();
        dxgi_factory.Reset();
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
        encode_stop.store(true);
        encode_cv.notify_all();
        sender_cv.notify_all();
        if (capture_thread.joinable()) {
            capture_thread.join();
        }
        encode_stop.store(true);
        encode_cv.notify_all();
        if (encode_thread.joinable()) {
            encode_thread.join();
        }
        sender_cv.notify_all();
        if (sender_thread.joinable()) {
            sender_thread.join();
        }
        if (udp_sock != INVALID_SOCKET) {
            closesocket(udp_sock);
            udp_sock = INVALID_SOCKET;
        }
        if (ping_thread.joinable()) {
            ping_thread.join();
        }
    }

    bool CreateNv12Ring(DXGI_FORMAT fmt) {
        for (std::size_t i = 0; i < kRingSize; ++i) {
            nv12_out_views[i].Reset();
            nv12_ring[i].Reset();
        }
        D3D11_TEXTURE2D_DESC td{};
        td.Width = static_cast<UINT>(params.width);
        td.Height = static_cast<UINT>(params.height);
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = fmt;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_VIDEO_ENCODER;
        for (std::size_t i = 0; i < kRingSize; ++i) {
            if (FAILED(d3d_dev->CreateTexture2D(&td, nullptr, &nv12_ring[i]))) {
                td.BindFlags = D3D11_BIND_RENDER_TARGET;
                if (FAILED(d3d_dev->CreateTexture2D(&td, nullptr, &nv12_ring[i]))) {
                    for (std::size_t j = 0; j < kRingSize; ++j) {
                        nv12_ring[j].Reset();
                    }
                    return false;
                }
            }
        }
        return true;
    }

    bool RecreateRingAsNv12() {
        if (!d3d_dev || !video_dev || !vp_enum) {
            return false;
        }
        if (!CreateNv12Ring(DXGI_FORMAT_NV12)) {
            return false;
        }
        ring_is_p010 = false;
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd{};
        ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        for (std::size_t i = 0; i < kRingSize; ++i) {
            if (FAILED(video_dev->CreateVideoProcessorOutputView(nv12_ring[i].Get(), vp_enum.Get(), &ovd,
                                                                &nv12_out_views[i]))) {
                return false;
            }
        }
        if (!nv12_staging) {
            D3D11_TEXTURE2D_DESC st_desc{};
            st_desc.Width = static_cast<UINT>(params.width);
            st_desc.Height = static_cast<UINT>(params.height);
            st_desc.MipLevels = 1;
            st_desc.ArraySize = 1;
            st_desc.Format = DXGI_FORMAT_NV12;
            st_desc.SampleDesc.Count = 1;
            st_desc.Usage = D3D11_USAGE_STAGING;
            st_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            (void)d3d_dev->CreateTexture2D(&st_desc, nullptr, &nv12_staging);
        }
        return true;
    }

    Status CreateCaptureSurfaces(UINT w, UINT h, DXGI_FORMAT fmt) {
        compose_in_view.Reset();
        compose_rtv.Reset();
        compose_bgra.Reset();
        desktop_in_view.Reset();
        desktop_bgra.Reset();
        bgra_scaled_out_view.Reset();
        bgra_scaled.Reset();
        for (std::size_t i = 0; i < kRingSize; ++i) {
            nv12_out_views[i].Reset();
        }
        vp.Reset();
        vp_enum.Reset();

        D3D11_VIDEO_PROCESSOR_CONTENT_DESC cdesc{};
        cdesc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        cdesc.InputWidth = w;
        cdesc.InputHeight = h;
        cdesc.OutputWidth = static_cast<UINT>(params.width);
        cdesc.OutputHeight = static_cast<UINT>(params.height);
        cdesc.Usage = (params.fps >= 120) ? D3D11_VIDEO_USAGE_OPTIMAL_SPEED
                                          : D3D11_VIDEO_USAGE_OPTIMAL_QUALITY;
        if (FAILED(video_dev->CreateVideoProcessorEnumerator(&cdesc, &vp_enum)) ||
            FAILED(video_dev->CreateVideoProcessor(vp_enum.Get(), 0, &vp))) {
            return Status::Fail("CreateVideoProcessor failed.");
        }

        // Convert full-range sRGB/BT.709 desktop BGRA directly to full-range BT.709 NV12/P010
        // to match BuildArtemisSdp (color_range=1) and preserve crisp text edges.
        video_ctx->VideoProcessorSetStreamAutoProcessingMode(vp.Get(), 0, FALSE);
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE vp_cs{};
        vp_cs.Usage = 0;         // playback
        vp_cs.RGB_Range = 0;     // full range 0..255
        vp_cs.YCbCr_Matrix = 1;  // BT.709
        vp_cs.YCbCr_xvYCC = 0;
        vp_cs.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
        video_ctx->VideoProcessorSetStreamColorSpace(vp.Get(), 0, &vp_cs);
        video_ctx->VideoProcessorSetOutputColorSpace(vp.Get(), &vp_cs);

        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd{};
        ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        if (params.codec == streaming::Codec::DenWave) {
            D3D11_TEXTURE2D_DESC sd{};
            sd.Width = static_cast<UINT>(params.width);
            sd.Height = static_cast<UINT>(params.height);
            sd.MipLevels = 1;
            sd.ArraySize = 1;
            sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            sd.SampleDesc.Count = 1;
            sd.Usage = D3D11_USAGE_DEFAULT;
            sd.BindFlags = D3D11_BIND_RENDER_TARGET;
            if (SUCCEEDED(d3d_dev->CreateTexture2D(&sd, nullptr, &bgra_scaled))) {
                (void)video_dev->CreateVideoProcessorOutputView(
                    bgra_scaled.Get(), vp_enum.Get(), &ovd, &bgra_scaled_out_view);
            }
        } else {
            bool views_ok = true;
            for (std::size_t i = 0; i < kRingSize; ++i) {
                if (!nv12_ring[i] ||
                    FAILED(video_dev->CreateVideoProcessorOutputView(nv12_ring[i].Get(), vp_enum.Get(), &ovd,
                                                                     &nv12_out_views[i]))) {
                    views_ok = false;
                    break;
                }
            }
            if (!views_ok && ring_is_p010) {
                log::Warn("host", "D3D11 VideoProcessor does not accept P010 output; falling back to NV12.");
                views_ok = RecreateRingAsNv12();
            }
            if (!views_ok) {
                return Status::Fail("CreateVideoProcessorOutputView failed.");
            }
        }

        D3D11_TEXTURE2D_DESC bgra_desc{};
        bgra_desc.Width = w;
        bgra_desc.Height = h;
        bgra_desc.MipLevels = 1;
        bgra_desc.ArraySize = 1;
        bgra_desc.Format = fmt;
        bgra_desc.SampleDesc.Count = 1;
        bgra_desc.Usage = D3D11_USAGE_DEFAULT;
        if (SUCCEEDED(d3d_dev->CreateTexture2D(&bgra_desc, nullptr, &desktop_bgra))) {
            D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC divd{};
            divd.FourCC = 0;
            divd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
            (void)video_dev->CreateVideoProcessorInputView(
                desktop_bgra.Get(), vp_enum.Get(), &divd, &desktop_in_view);
            bgra_desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
            if (SUCCEEDED(d3d_dev->CreateTexture2D(&bgra_desc, nullptr, &compose_bgra))) {
                (void)d3d_dev->CreateRenderTargetView(compose_bgra.Get(), nullptr, &compose_rtv);
                D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC civd{};
                civd.FourCC = 0;
                civd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
                (void)video_dev->CreateVideoProcessorInputView(
                    compose_bgra.Get(), vp_enum.Get(), &civd, &compose_in_view);
            }
        }
        src_width = w;
        src_height = h;
        src_format = fmt;
        return {};
    }

    Status InitD3dAndDuplication() {
        DWORD desk_err = 0;
        if (!SyncCaptureThreadToInputDesktop(&desk_err)) {
            log::Warn("host", "Initial SyncCaptureThreadToInputDesktop failed (err={}).", desk_err);
        }
        ComPtr<IDXGIFactory1> factory;
        const HRESULT fac_hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
        if (FAILED(fac_hr)) {
            return Status::Fail(std::format("CreateDXGIFactory1 failed (0x{:08X}).",
                                            static_cast<unsigned>(fac_hr)));
        }

        const std::string want_gdi = ToLower(params.target_gdi_device);
        ComPtr<IDXGIAdapter1> chosen_adapter;
        ComPtr<IDXGIOutput> chosen_output;
        int best_rank = -1;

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
                if (FAILED(out->GetDesc(&od))) {
                    continue;
                }
                const bool attached = (od.AttachedToDesktop != FALSE);
                const bool is_primary =
                    attached && od.DesktopCoordinates.left == 0 && od.DesktopCoordinates.top == 0;
                const std::string gdi = ToLower(WideToUtf8(od.DeviceName));
                int rank = 0;
                if (attached && !want_gdi.empty() && gdi == want_gdi) {
                    rank = 4;
                } else if (is_primary) {
                    rank = 3;
                } else if (attached) {
                    rank = 2;
                } else {
                    rank = 1;
                }
                if (rank > best_rank) {
                    best_rank = rank;
                    chosen_adapter = adp;
                    chosen_output = out;
                }
            }
        }

        if (!chosen_adapter || !chosen_output) {
            return Status::Fail("No active DXGI output available for desktop capture.");
        }

        dxgi_factory = factory;

        const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
        D3D_FEATURE_LEVEL got_level{};
        const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
        const HRESULT d3d_hr = D3D11CreateDevice(
            chosen_adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags, levels, 2,
            D3D11_SDK_VERSION, &d3d_dev, &got_level, &d3d_ctx);
        if (FAILED(d3d_hr)) {
            return Status::Fail(std::format("D3D11CreateDevice failed (0x{:08X}).",
                                            static_cast<unsigned>(d3d_hr)));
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
        const HRESULT dup_hr = target_output->DuplicateOutput(d3d_dev.Get(), &duplication);
        if (FAILED(dup_hr)) {
            return Status::Fail(std::format("IDXGIOutputDuplication failed (0x{:08X}).",
                                            static_cast<unsigned>(dup_hr)));
        }

        DXGI_OUTPUT_DESC out_desc{};
        chosen_output->GetDesc(&out_desc);
        output_desktop_rect = out_desc.DesktopCoordinates;
        if (params.on_capture_rect_changed) {
            params.on_capture_rect_changed(output_desktop_rect.left, output_desktop_rect.top,
                                           output_desktop_rect.right, output_desktop_rect.bottom);
        }
        {
            std::lock_guard lock(stats_mutex);
            stats.capture_gdi = WideToUtf8(out_desc.DeviceName);
        }
        log::Info("host", "Capture initialized on '{}' ({},{} -> {},{}, want='{}').",
                  WideToUtf8(out_desc.DeviceName), output_desktop_rect.left, output_desktop_rect.top,
                  output_desktop_rect.right, output_desktop_rect.bottom, params.target_gdi_device);

        DXGI_OUTDUPL_DESC dd{};
        duplication->GetDesc(&dd);
        const UINT src_w = std::max<UINT>(1, dd.ModeDesc.Width);
        const UINT src_h = std::max<UINT>(1, dd.ModeDesc.Height);
        const DXGI_FORMAT src_fmt =
            dd.ModeDesc.Format != DXGI_FORMAT_UNKNOWN ? dd.ModeDesc.Format : DXGI_FORMAT_B8G8R8A8_UNORM;

        if (params.codec == streaming::Codec::DenWave) {
            ring_is_p010 = false;
            D3D11_TEXTURE2D_DESC st_desc{};
            st_desc.Width = static_cast<UINT>(params.width);
            st_desc.Height = static_cast<UINT>(params.height);
            st_desc.MipLevels = 1;
            st_desc.ArraySize = 1;
            st_desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            st_desc.SampleDesc.Count = 1;
            st_desc.Usage = D3D11_USAGE_STAGING;
            st_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            if (FAILED(d3d_dev->CreateTexture2D(&st_desc, nullptr, &bgra_staging))) {
                return Status::Fail("CreateTexture2D(BGRA staging) failed for DenWave.");
            }
            if (const Status surf_st = CreateCaptureSurfaces(src_w, src_h, src_fmt); !surf_st.ok) {
                return surf_st;
            }
        } else {
            const bool try_p010 = NvEncEncoder::Probe10BitSupport(d3d_dev.Get(), params.codec);
            if (try_p010 && CreateNv12Ring(DXGI_FORMAT_P010)) {
                ring_is_p010 = true;
            } else {
                ring_is_p010 = false;
                if (!CreateNv12Ring(DXGI_FORMAT_NV12)) {
                    return Status::Fail("CreateTexture2D(NV12) failed.");
                }
            }

            D3D11_TEXTURE2D_DESC st_desc{};
            st_desc.Width = static_cast<UINT>(params.width);
            st_desc.Height = static_cast<UINT>(params.height);
            st_desc.MipLevels = 1;
            st_desc.ArraySize = 1;
            st_desc.Format = DXGI_FORMAT_NV12;
            st_desc.SampleDesc.Count = 1;
            st_desc.Usage = D3D11_USAGE_STAGING;
            st_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            (void)d3d_dev->CreateTexture2D(&st_desc, nullptr, &nv12_staging);

            if (const Status surf_st = CreateCaptureSurfaces(src_w, src_h, src_fmt); !surf_st.ok) {
                return surf_st;
            }

            if (FAILED(MFCreateDXGIDeviceManager(&dxgi_reset_token, &dxgi_mgr)) ||
                FAILED(dxgi_mgr->ResetDevice(d3d_dev.Get(), dxgi_reset_token))) {
                return Status::Fail("MFCreateDXGIDeviceManager failed.");
            }
        }

        static constexpr const char kCursorVsSrc[] =
            "struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
            "VSOut main(uint id : SV_VertexID) {\n"
            "    VSOut o;\n"
            "    float2 uv = float2((id & 1u) ? 1.0 : 0.0, (id & 2u) ? 1.0 : 0.0);\n"
            "    o.pos = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, 0.0, 1.0);\n"
            "    o.uv = uv;\n"
            "    return o;\n"
            "}\n";
        static constexpr const char kCursorPsSrc[] =
            "Texture2D cursor_tex : register(t0);\n"
            "SamplerState cursor_samp : register(s0);\n"
            "float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {\n"
            "    return cursor_tex.Sample(cursor_samp, uv);\n"
            "}\n";

        ComPtr<ID3DBlob> vs_blob;
        ComPtr<ID3DBlob> ps_blob;
        if (SUCCEEDED(D3DCompile(kCursorVsSrc, sizeof(kCursorVsSrc) - 1, nullptr, nullptr, nullptr,
                                 "main", "vs_5_0", 0, 0, &vs_blob, nullptr)) &&
            SUCCEEDED(D3DCompile(kCursorPsSrc, sizeof(kCursorPsSrc) - 1, nullptr, nullptr, nullptr,
                                 "main", "ps_5_0", 0, 0, &ps_blob, nullptr))) {
            (void)d3d_dev->CreateVertexShader(
                vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(), nullptr, &cursor_vs);
            (void)d3d_dev->CreatePixelShader(
                ps_blob->GetBufferPointer(), ps_blob->GetBufferSize(), nullptr, &cursor_ps);
        }

        D3D11_BLEND_DESC bdesc{};
        bdesc.RenderTarget[0].BlendEnable = TRUE;
        bdesc.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
        bdesc.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        bdesc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        bdesc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
        bdesc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
        bdesc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        bdesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        (void)d3d_dev->CreateBlendState(&bdesc, &cursor_blend);

        D3D11_SAMPLER_DESC sdesc{};
        sdesc.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
        sdesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
        sdesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
        sdesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sdesc.MaxLOD = D3D11_FLOAT32_MAX;
        (void)d3d_dev->CreateSamplerState(&sdesc, &cursor_sampler);

        D3D11_RASTERIZER_DESC rdesc{};
        rdesc.FillMode = D3D11_FILL_SOLID;
        rdesc.CullMode = D3D11_CULL_NONE;
        rdesc.DepthClipEnable = FALSE;
        (void)d3d_dev->CreateRasterizerState(&rdesc, &cursor_raster);
        return {};
    }

    void UploadCursorBgra(const std::uint8_t* bgra, int w, int h) {
        if (!d3d_dev || !d3d_ctx || !bgra || w <= 0 || h <= 0) {
            return;
        }
        if (!cursor_tex || uploaded_cursor_w != w || uploaded_cursor_h != h) {
            cursor_srv.Reset();
            cursor_tex.Reset();
            D3D11_TEXTURE2D_DESC cd{};
            cd.Width = static_cast<UINT>(w);
            cd.Height = static_cast<UINT>(h);
            cd.MipLevels = 1;
            cd.ArraySize = 1;
            cd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            cd.SampleDesc.Count = 1;
            cd.Usage = D3D11_USAGE_DEFAULT;
            cd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            D3D11_SUBRESOURCE_DATA init{};
            init.pSysMem = bgra;
            init.SysMemPitch = static_cast<UINT>(w * 4);
            if (FAILED(d3d_dev->CreateTexture2D(&cd, &init, &cursor_tex)) ||
                FAILED(d3d_dev->CreateShaderResourceView(cursor_tex.Get(), nullptr, &cursor_srv))) {
                cursor_srv.Reset();
                cursor_tex.Reset();
                uploaded_cursor_w = 0;
                uploaded_cursor_h = 0;
                return;
            }
            uploaded_cursor_w = w;
            uploaded_cursor_h = h;
        } else {
            d3d_ctx->UpdateSubresource(cursor_tex.Get(), 0, nullptr, bgra, static_cast<UINT>(w * 4), 0);
        }
    }

    void AddDarkOutlineOnTransparentXor(std::vector<std::uint8_t>& bgra,
                                        const std::vector<std::uint8_t>& xor_mask,
                                        int w,
                                        int h) {
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                const std::size_t idx = static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x);
                if (bgra[idx * 4 + 3] != 0) {
                    continue;
                }
                bool adj_xor = false;
                for (int dy = -1; dy <= 1 && !adj_xor; ++dy) {
                    const int ny = y + dy;
                    if (ny < 0 || ny >= h) continue;
                    for (int dx = -1; dx <= 1; ++dx) {
                        const int nx = x + dx;
                        if (nx < 0 || nx >= w) continue;
                        if (xor_mask[static_cast<std::size_t>(ny) * static_cast<std::size_t>(w) + static_cast<std::size_t>(nx)] != 0) {
                            adj_xor = true;
                            break;
                        }
                    }
                }
                if (adj_xor) {
                    bgra[idx * 4 + 0] = 0;
                    bgra[idx * 4 + 1] = 0;
                    bgra[idx * 4 + 2] = 0;
                    bgra[idx * 4 + 3] = 220;
                }
            }
        }
    }

    void UpdateDxgiPointerShape(const std::uint8_t* raw, const DXGI_OUTDUPL_POINTER_SHAPE_INFO& info) {
        if (!raw || info.Width == 0 || info.Height == 0) {
            return;
        }
        const int w = static_cast<int>(info.Width);
        const int h = (info.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME)
                          ? static_cast<int>(info.Height / 2)
                          : static_cast<int>(info.Height);
        if (w <= 0 || h <= 0) {
            return;
        }
        cursor_w = w;
        cursor_h = h;
        cursor_hot_x = static_cast<int>(info.HotSpot.x);
        cursor_hot_y = static_cast<int>(info.HotSpot.y);
        cursor_bgra.assign(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4u, 0);

        if (info.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR) {
            for (int y = 0; y < h; ++y) {
                std::memcpy(cursor_bgra.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w) * 4u,
                            raw + static_cast<std::size_t>(y) * info.Pitch,
                            static_cast<std::size_t>(w) * 4u);
            }
        } else if (info.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR) {
            for (int y = 0; y < h; ++y) {
                const std::uint8_t* row = raw + static_cast<std::size_t>(y) * info.Pitch;
                for (int x = 0; x < w; ++x) {
                    const std::uint8_t b = row[x * 4 + 0];
                    const std::uint8_t g = row[x * 4 + 1];
                    const std::uint8_t r = row[x * 4 + 2];
                    const std::uint8_t a = row[x * 4 + 3];
                    std::uint8_t* dst =
                        &cursor_bgra[(static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x)) * 4u];
                    if (a == 0) {
                        dst[0] = b; dst[1] = g; dst[2] = r; dst[3] = 255;
                    } else if (a == 0xFFu && (b | g | r) == 0) {
                        dst[0] = 0; dst[1] = 0; dst[2] = 0; dst[3] = 0;
                    } else if (a == 0xFFu) {
                        dst[0] = static_cast<std::uint8_t>(b ^ 0xFFu);
                        dst[1] = static_cast<std::uint8_t>(g ^ 0xFFu);
                        dst[2] = static_cast<std::uint8_t>(r ^ 0xFFu);
                        dst[3] = 255;
                    } else {
                        dst[0] = b; dst[1] = g; dst[2] = r; dst[3] = a;
                    }
                }
            }
        } else if (info.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME) {
            std::vector<std::uint8_t> xor_pixels(static_cast<std::size_t>(w) * static_cast<std::size_t>(h), 0);
            for (int y = 0; y < h; ++y) {
                const std::uint8_t* and_row = raw + static_cast<std::size_t>(y) * info.Pitch;
                const std::uint8_t* xor_row = raw + static_cast<std::size_t>(y + h) * info.Pitch;
                for (int x = 0; x < w; ++x) {
                    const std::uint8_t bit = static_cast<std::uint8_t>(0x80u >> (x & 7));
                    const bool and_bit = (and_row[x >> 3] & bit) != 0;
                    const bool xor_bit = (xor_row[x >> 3] & bit) != 0;
                    const std::size_t idx =
                        static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x);
                    std::uint8_t* dst = &cursor_bgra[idx * 4u];
                    if (!and_bit && !xor_bit) {
                        dst[0] = 0; dst[1] = 0; dst[2] = 0; dst[3] = 255;
                    } else if (!and_bit && xor_bit) {
                        dst[0] = 255; dst[1] = 255; dst[2] = 255; dst[3] = 255;
                    } else if (and_bit && xor_bit) {
                        dst[0] = 255; dst[1] = 255; dst[2] = 255; dst[3] = 255;
                        xor_pixels[idx] = 1;
                    }
                }
            }
            AddDarkOutlineOnTransparentXor(cursor_bgra, xor_pixels, w, h);
        }
        dxgi_shape_has_opaque = CursorBgraHasVisiblePixels(cursor_bgra);
        last_cursor_from_dxgi = true;
        UploadCursorBgra(cursor_bgra.data(), w, h);
    }

    bool CaptureHCursorToBgra(HCURSOR hc, std::vector<std::uint8_t>& out_bgra, int& out_w, int& out_h, int& out_hx, int& out_hy) {
        HCURSOR copied = CopyIcon(hc);
        HCURSOR draw_hc = copied ? copied : hc;
        ICONINFO ii{};
        if (!GetIconInfo(draw_hc, &ii)) {
            if (copied) DestroyIcon(copied);
            return false;
        }
        out_hx = static_cast<int>(ii.xHotspot);
        out_hy = static_cast<int>(ii.yHotspot);
        int w = 32;
        int h = 32;
        BITMAP bm{};
        if (ii.hbmColor && GetObjectW(ii.hbmColor, sizeof(bm), &bm)) {
            w = static_cast<int>(bm.bmWidth);
            h = static_cast<int>(std::abs(bm.bmHeight));
        } else if (ii.hbmMask && GetObjectW(ii.hbmMask, sizeof(bm), &bm)) {
            w = static_cast<int>(bm.bmWidth);
            h = std::max<int>(1, static_cast<int>(std::abs(bm.bmHeight) / 2));
        }
        if (ii.hbmMask) DeleteObject(ii.hbmMask);
        if (ii.hbmColor) DeleteObject(ii.hbmColor);
        w = std::clamp(w, 1, 128);
        h = std::clamp(h, 1, 128);

        HDC screen_dc = GetDC(nullptr);
        HDC black_dc = CreateCompatibleDC(screen_dc);
        HDC white_dc = CreateCompatibleDC(screen_dc);

        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = w;
        bmi.bmiHeader.biHeight = -h;
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;

        void* black_bits = nullptr;
        void* white_bits = nullptr;
        HBITMAP black_bmp = CreateDIBSection(screen_dc, &bmi, DIB_RGB_COLORS, &black_bits, nullptr, 0);
        HBITMAP white_bmp = CreateDIBSection(screen_dc, &bmi, DIB_RGB_COLORS, &white_bits, nullptr, 0);
        bool ok = false;
        if (black_dc && white_dc && black_bmp && white_bmp && black_bits && white_bits) {
            HGDIOBJ old_b = SelectObject(black_dc, black_bmp);
            HGDIOBJ old_w = SelectObject(white_dc, white_bmp);
            std::memset(black_bits, 0x00, static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4u);
            std::memset(white_bits, 0xFF, static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4u);
            DrawIconEx(black_dc, 0, 0, draw_hc, w, h, 0, nullptr, DI_NORMAL);
            DrawIconEx(white_dc, 0, 0, draw_hc, w, h, 0, nullptr, DI_NORMAL);
            SelectObject(black_dc, old_b);
            SelectObject(white_dc, old_w);

            out_bgra.assign(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4u, 0);
            std::vector<std::uint8_t> xor_pixels(static_cast<std::size_t>(w) * static_cast<std::size_t>(h), 0);
            const auto* bp = static_cast<const std::uint8_t*>(black_bits);
            const auto* wp = static_cast<const std::uint8_t*>(white_bits);
            for (std::size_t i = 0; i < static_cast<std::size_t>(w) * static_cast<std::size_t>(h); ++i) {
                const int bb = bp[i * 4 + 0], gb = bp[i * 4 + 1], rb = bp[i * 4 + 2];
                const int bw = wp[i * 4 + 0], gw = wp[i * 4 + 1], rw = wp[i * 4 + 2];
                std::uint8_t* dst = &out_bgra[i * 4];
                if (bw < bb || gw < gb || rw < rb) {
                    dst[0] = 255; dst[1] = 255; dst[2] = 255; dst[3] = 255;
                    xor_pixels[i] = 1;
                } else {
                    const int diff = std::max({bw - bb, gw - gb, rw - rb});
                    const int a = std::clamp(255 - diff, 0, 255);
                    if (a == 0) {
                        dst[0] = 0; dst[1] = 0; dst[2] = 0; dst[3] = 0;
                    } else if (a == 255) {
                        dst[0] = static_cast<std::uint8_t>(bb);
                        dst[1] = static_cast<std::uint8_t>(gb);
                        dst[2] = static_cast<std::uint8_t>(rb);
                        dst[3] = 255;
                    } else {
                        dst[0] = static_cast<std::uint8_t>(std::clamp((bb * 255) / a, 0, 255));
                        dst[1] = static_cast<std::uint8_t>(std::clamp((gb * 255) / a, 0, 255));
                        dst[2] = static_cast<std::uint8_t>(std::clamp((rb * 255) / a, 0, 255));
                        dst[3] = static_cast<std::uint8_t>(a);
                    }
                }
            }
            AddDarkOutlineOnTransparentXor(out_bgra, xor_pixels, w, h);
            out_w = w;
            out_h = h;
            ok = true;
        }
        if (black_bmp) DeleteObject(black_bmp);
        if (white_bmp) DeleteObject(white_bmp);
        if (black_dc) DeleteDC(black_dc);
        if (white_dc) DeleteDC(white_dc);
        if (screen_dc) ReleaseDC(nullptr, screen_dc);
        if (copied) DestroyIcon(copied);
        return ok;
    }

    void BuildFallbackArrowBgra(std::vector<std::uint8_t>& out_bgra, int& out_w, int& out_h, int& out_hx, int& out_hy) {
        static constexpr const char* kArrow[20] = {
            "X...........",
            "XX..........",
            "X.X.........",
            "X..X........",
            "X...X.......",
            "X....X......",
            "X.....X.....",
            "X......X....",
            "X.......X...",
            "X........X..",
            "X.....XXXXX.",
            "X..X..X.....",
            "X.X.X..X....",
            "XX..X..X....",
            "X....X..X...",
            ".....X..X...",
            "......XX....",
            "............",
            "............",
            "............",
        };
        const int w = 12;
        const int h = 20;
        out_bgra.assign(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4u, 0);
        for (int y = 0; y < h; ++y) {
            bool inside = false;
            int right_edge = -1;
            for (int x = w - 1; x >= 0; --x) {
                if (kArrow[y][x] == 'X') {
                    right_edge = x;
                    break;
                }
            }
            for (int x = 0; x < w; ++x) {
                const char c = kArrow[y][x];
                std::uint8_t* dst =
                    &out_bgra[(static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x)) * 4u];
                if (c == 'X') {
                    dst[0] = 0; dst[1] = 0; dst[2] = 0; dst[3] = 255;
                    inside = (x < right_edge);
                } else if (inside && x < right_edge) {
                    dst[0] = 255; dst[1] = 255; dst[2] = 255; dst[3] = 255;
                }
            }
        }
        out_w = w;
        out_h = h;
        out_hx = 0;
        out_hy = 0;
    }

    static bool IsForegroundFullscreenOrClipped(const RECT& output_rect) {
        RECT clip{};
        if (GetClipCursor(&clip) && clip.right > clip.left && clip.bottom > clip.top) {
            const LONG out_w = output_rect.right - output_rect.left;
            const LONG out_h = output_rect.bottom - output_rect.top;
            const LONG clip_w = clip.right - clip.left;
            const LONG clip_h = clip.bottom - clip.top;
            if (out_w > 0 && out_h > 0 && (clip_w < out_w || clip_h < out_h)) {
                return true;
            }
        }
        HWND fg = GetForegroundWindow();
        if (!fg || IsIconic(fg)) {
            return false;
        }
        const LONG style = GetWindowLongW(fg, GWL_STYLE);
        if ((style & WS_VISIBLE) == 0 || (style & WS_CAPTION) != 0) {
            return false;
        }
        wchar_t cls[64]{};
        if (GetClassNameW(fg, cls, static_cast<int>(std::size(cls))) > 0) {
            if (_wcsicmp(cls, L"Progman") == 0 || _wcsicmp(cls, L"WorkerW") == 0 ||
                _wcsicmp(cls, L"Shell_TrayWnd") == 0 || _wcsicmp(cls, L"Shell_SecondaryTrayWnd") == 0) {
                return false;
            }
        }
        RECT wr{};
        if (!GetWindowRect(fg, &wr)) {
            return false;
        }
        return wr.left <= output_rect.left && wr.top <= output_rect.top &&
               wr.right >= output_rect.right && wr.bottom >= output_rect.bottom;
    }

    static bool QueryDesktopName(HDESK desk, wchar_t* out, std::size_t cap) {
        if (!desk || !out || cap == 0) {
            return false;
        }
        out[0] = L'\0';
        DWORD len = 0;
        return GetUserObjectInformationW(desk, UOI_NAME, out,
                                         static_cast<DWORD>(cap * sizeof(wchar_t)), &len) != FALSE;
    }

    static bool IsThreadDesktopDifferentFromInputDesktop() {
        HDESK input_desk = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
        if (!input_desk) {
            return false;
        }
        wchar_t input_name[64]{};
        wchar_t thread_name[64]{};
        const bool ok_in = QueryDesktopName(input_desk, input_name, std::size(input_name));
        CloseDesktop(input_desk);
        if (!ok_in) {
            return false;
        }
        const bool ok_th = QueryDesktopName(GetThreadDesktop(GetCurrentThreadId()), thread_name,
                                            std::size(thread_name));
        if (!ok_th) {
            return true;
        }
        return _wcsicmp(input_name, thread_name) != 0;
    }

    static bool SyncCaptureThreadToInputDesktop(DWORD* out_err = nullptr) {
        if (out_err) {
            *out_err = 0;
        }
        HDESK desk = OpenInputDesktop(0, FALSE, GENERIC_ALL);
        if (!desk) {
            desk = OpenInputDesktop(0, FALSE,
                                    DESKTOP_READOBJECTS | DESKTOP_WRITEOBJECTS |
                                        DESKTOP_SWITCHDESKTOP | DESKTOP_CREATEWINDOW |
                                        DESKTOP_ENUMERATE);
        }
        if (!desk) {
            desk = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
        }
        if (!desk) {
            if (out_err) {
                *out_err = GetLastError();
            }
            return false;
        }
        const BOOL ok = SetThreadDesktop(desk);
        if (!ok && out_err) {
            *out_err = GetLastError();
        }
        CloseDesktop(desk);
        return ok != FALSE;
    }

    bool RefreshTargetOutput() {
        if (!d3d_dev) {
            return false;
        }
        ComPtr<IDXGIDevice> dxgi_dev;
        ComPtr<IDXGIAdapter> adapter;
        if (FAILED(d3d_dev.As(&dxgi_dev)) || !dxgi_dev ||
            FAILED(dxgi_dev->GetAdapter(&adapter)) || !adapter) {
            return false;
        }
        std::string want_gdi;
        {
            std::lock_guard lock(stats_mutex);
            want_gdi = ToLower(stats.capture_gdi);
        }
        if (want_gdi.empty()) {
            want_gdi = ToLower(params.target_gdi_device);
        }

        ComPtr<IDXGIOutput> chosen;
        int best_rank = -1;
        for (UINT o = 0;; ++o) {
            ComPtr<IDXGIOutput> out;
            if (adapter->EnumOutputs(o, &out) == DXGI_ERROR_NOT_FOUND) {
                break;
            }
            DXGI_OUTPUT_DESC od{};
            if (FAILED(out->GetDesc(&od))) {
                continue;
            }
            const bool attached = (od.AttachedToDesktop != FALSE);
            const bool is_primary =
                attached && od.DesktopCoordinates.left == 0 && od.DesktopCoordinates.top == 0;
            const std::string gdi = ToLower(WideToUtf8(od.DeviceName));
            int rank = 0;
            if (attached && !want_gdi.empty() && gdi == want_gdi) {
                rank = 4;
            } else if (is_primary) {
                rank = 3;
            } else if (attached) {
                rank = 2;
            } else {
                rank = 1;
            }
            if (rank > best_rank) {
                best_rank = rank;
                chosen = out;
            }
        }
        if (!chosen) {
            return false;
        }
        ComPtr<IDXGIOutput1> out1;
        if (FAILED(chosen.As(&out1)) || !out1) {
            return false;
        }
        target_output = out1;
        return true;
    }

    bool TryRecreateDuplication(int& consecutive_failures,
                                bool& out_desk_ok,
                                DWORD& out_desk_err,
                                bool& out_factory_current,
                                HRESULT& out_dupl_hr) {
        out_desk_err = 0;
        out_desk_ok = SyncCaptureThreadToInputDesktop(&out_desk_err);
        out_factory_current = (!dxgi_factory || dxgi_factory->IsCurrent() != FALSE);
        out_dupl_hr = S_OK;
        if (!out_desk_ok || !out_factory_current) {
            ++consecutive_failures;
            duplication.Reset();
            return false;
        }
        if (!target_output && !RefreshTargetOutput()) {
            ++consecutive_failures;
            out_dupl_hr = DXGI_ERROR_NOT_FOUND;
            return false;
        }
        out_dupl_hr = target_output->DuplicateOutput(d3d_dev.Get(), &duplication);
        if (FAILED(out_dupl_hr)) {
            ++consecutive_failures;
            duplication.Reset();
            return false;
        }
        consecutive_failures = 0;
        DXGI_OUTPUT_DESC od{};
        if (SUCCEEDED(target_output->GetDesc(&od))) {
            const bool rect_changed =
                od.DesktopCoordinates.left != output_desktop_rect.left ||
                od.DesktopCoordinates.top != output_desktop_rect.top ||
                od.DesktopCoordinates.right != output_desktop_rect.right ||
                od.DesktopCoordinates.bottom != output_desktop_rect.bottom;
            output_desktop_rect = od.DesktopCoordinates;
            if (rect_changed && params.on_capture_rect_changed) {
                params.on_capture_rect_changed(output_desktop_rect.left, output_desktop_rect.top,
                                               output_desktop_rect.right, output_desktop_rect.bottom);
            }
            std::lock_guard lock(stats_mutex);
            stats.capture_gdi = WideToUtf8(od.DeviceName);
        }
        DXGI_OUTDUPL_DESC new_dd{};
        duplication->GetDesc(&new_dd);
        const UINT new_w = std::max<UINT>(1, new_dd.ModeDesc.Width);
        const UINT new_h = std::max<UINT>(1, new_dd.ModeDesc.Height);
        const DXGI_FORMAT new_fmt =
            new_dd.ModeDesc.Format != DXGI_FORMAT_UNKNOWN ? new_dd.ModeDesc.Format : src_format;
        if (new_w != src_width || new_h != src_height || new_fmt != src_format) {
            (void)CreateCaptureSurfaces(new_w, new_h, new_fmt);
        }
        force_idr_burst.store(2);
        idr_requested.store(true);
        return true;
    }

    static bool IsCaptureInputDesktopNonDefault() {
        HDESK desk = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
        if (!desk) {
            return GetLastError() == ERROR_ACCESS_DENIED;
        }
        wchar_t name[64]{};
        DWORD len = 0;
        const BOOL ok = GetUserObjectInformationW(desk, UOI_NAME, name, sizeof(name), &len);
        CloseDesktop(desk);
        if (!ok) {
            return false;
        }
        return _wcsicmp(name, L"Default") != 0;
    }

    void PollWin32CursorFallback(bool dxgi_updated_this_frame) {
        if (cursor_hidden.load(std::memory_order_relaxed)) {
            cursor_visible = false;
            return;
        }
        CURSORINFO ci{};
        ci.cbSize = sizeof(ci);
        const bool ci_ok = (GetCursorInfo(&ci) != FALSE);
        POINT pt{};
        const bool pt_ok = (GetPhysicalCursorPos(&pt) != FALSE) || (GetCursorPos(&pt) != FALSE);

        ObservedCursorSnapshot obs{};
        {
            std::lock_guard lock(observed_cursor_mu);
            obs = observed_cursor;
        }
        const std::uint64_t now_ms = NowSteadyMs();
        const bool obs_recent = (obs.updated_ms != 0) && (now_ms >= obs.updated_ms) &&
                                ((now_ms - obs.updated_ms) <= 30000ULL);

        RECT rect = output_desktop_rect;
        if (rect.right <= rect.left || rect.bottom <= rect.top) {
            rect = RECT{0, 0, static_cast<LONG>(std::max<UINT>(1, src_width)),
                        static_cast<LONG>(std::max<UINT>(1, src_height))};
        }

        // Cache expensive Win32 desktop/window/metric probes at 10 Hz instead of every 120 Hz frame.
        const bool rect_changed =
            !has_probe_cache || rect.left != cached_probe_rect.left || rect.top != cached_probe_rect.top ||
            rect.right != cached_probe_rect.right || rect.bottom != cached_probe_rect.bottom;
        if (!has_probe_cache || rect_changed || now_ms < last_probe_cache_ms ||
            (now_ms - last_probe_cache_ms) >= 100ULL) {
            cached_desktop_non_default = IsCaptureInputDesktopNonDefault();
            cached_cursor_metric_px = GetSystemMetrics(SM_CXCURSOR);
            cached_no_hw_mouse = (GetSystemMetrics(SM_MOUSEPRESENT) == 0);
            cached_fullscreen_clipped = IsForegroundFullscreenOrClipped(rect);
            cached_probe_rect = rect;
            last_probe_cache_ms = now_ms;
            has_probe_cache = true;
        }

        const bool desktop_non_default =
            cached_desktop_non_default || (obs_recent && obs.non_default_desktop);

        constexpr DWORD kCursorSuppressed = 0x00000002u;
        const bool win32_showing = ci_ok && ((ci.flags & CURSOR_SHOWING) != 0);
        const bool win32_suppressed = ci_ok && ((ci.flags & kCursorSuppressed) != 0);
        const bool has_hcursor = ci_ok && (ci.hCursor != nullptr);

        if (cached_cursor_metric_px != last_cursor_metric_px) {
            last_cursor_metric_px = cached_cursor_metric_px;
            last_win32_cursor = nullptr;
        }

        POINT pos{};
        if (obs_recent && obs.pos_valid && (desktop_non_default || !pt_ok)) {
            pos.x = obs.x;
            pos.y = obs.y;
            fallback_cursor_screen_x = pos.x;
            fallback_cursor_screen_y = pos.y;
            has_fallback_cursor_pos = true;
        } else if (pt_ok) {
            pos = pt;
            fallback_cursor_screen_x = pos.x;
            fallback_cursor_screen_y = pos.y;
            has_fallback_cursor_pos = true;
        } else if (ci_ok) {
            pos = ci.ptScreenPos;
            fallback_cursor_screen_x = pos.x;
            fallback_cursor_screen_y = pos.y;
            has_fallback_cursor_pos = true;
        } else if (has_fallback_cursor_pos) {
            pos.x = fallback_cursor_screen_x;
            pos.y = fallback_cursor_screen_y;
        } else {
            pos.x = rect.left + (rect.right - rect.left) / 2;
            pos.y = rect.top + (rect.bottom - rect.top) / 2;
        }

        const bool on_output =
            pos.x >= rect.left && pos.x < rect.right &&
            pos.y >= rect.top && pos.y < rect.bottom;

        const std::uint64_t last_mouse_ms = last_mouse_input_ms.load(std::memory_order_relaxed);
        const bool recent_mouse = (last_mouse_ms != 0) && (now_ms >= last_mouse_ms) &&
                                  ((now_ms - last_mouse_ms) <= 15000ULL);
        const bool secure_or_nondefault = desktop_non_default || !ci_ok;
        const bool fullscreen_clipped = !secure_or_nondefault && cached_fullscreen_clipped;

        CursorVisibilityInput ev{};
        ev.has_dxgi_pointer = has_dxgi_pointer;
        ev.dxgi_pointer_visible = dxgi_pointer_visible;
        ev.dxgi_has_shape = dxgi_has_shape;
        ev.dxgi_shape_has_opaque = dxgi_shape_has_opaque;
        ev.ci_ok = ci_ok;
        ev.win32_showing = win32_showing || (obs_recent && obs.non_default_desktop && obs.win32_showing);
        ev.win32_suppressed = win32_suppressed;
        ev.has_hcursor = has_hcursor || (obs_recent && obs.non_default_desktop && obs.has_hcursor);
        ev.secure_or_nondefault_desktop = secure_or_nondefault;
        ev.foreground_fullscreen_or_clipped = fullscreen_clipped;
        ev.no_hw_mouse = cached_no_hw_mouse;
        ev.always_show_if_no_mouse = params.always_show_cursor_if_no_mouse;
        ev.has_recent_mouse_activity = recent_mouse;
        ev.on_output = on_output;

        const CursorVisibilityResult dec = EvaluateHostCursorVisibility(ev);
        if (!dec.visible) {
            cursor_visible = false;
            return;
        }

        if (dec.use_dxgi_shape) {
            if (dxgi_updated_this_frame) {
                cursor_x = dxgi_pointer_x;
                cursor_y = dxgi_pointer_y;
            } else {
                cursor_x = static_cast<int>(pos.x - rect.left) - cursor_hot_x;
                cursor_y = static_cast<int>(pos.y - rect.top) - cursor_hot_y;
            }
            last_cursor_from_dxgi = true;
            cursor_visible = (cursor_w > 0);
            return;
        }

        HCURSOR eff_cursor = nullptr;
        if (ci_ok && ci.hCursor != nullptr) {
            eff_cursor = ci.hCursor;
        } else if (dec.allow_fallback_arrow) {
            eff_cursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
        }

        const bool need_reload =
            (cursor_w <= 0) || last_cursor_from_dxgi ||
            (eff_cursor != nullptr && eff_cursor != last_win32_cursor);
        if (need_reload) {
            std::vector<std::uint8_t> tmp;
            int w = 0, h = 0, hx = 0, hy = 0;
            bool loaded = false;
            if (eff_cursor != nullptr && CaptureHCursorToBgra(eff_cursor, tmp, w, h, hx, hy) &&
                (!dec.allow_fallback_arrow || CursorBgraHasVisiblePixels(tmp))) {
                loaded = true;
            } else if (dec.allow_fallback_arrow) {
                HCURSOR arrow = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
                if (arrow != nullptr && arrow != eff_cursor &&
                    CaptureHCursorToBgra(arrow, tmp, w, h, hx, hy) &&
                    CursorBgraHasVisiblePixels(tmp)) {
                    loaded = true;
                }
            }
            if (loaded) {
                cursor_bgra = std::move(tmp);
                cursor_w = w;
                cursor_h = h;
                cursor_hot_x = hx;
                cursor_hot_y = hy;
                UploadCursorBgra(cursor_bgra.data(), w, h);
                last_win32_cursor = eff_cursor;
                last_cursor_from_dxgi = false;
                cursor_shape_dirty = true;
            } else if (dec.allow_fallback_arrow) {
                BuildFallbackArrowBgra(cursor_bgra, cursor_w, cursor_h, cursor_hot_x, cursor_hot_y);
                UploadCursorBgra(cursor_bgra.data(), cursor_w, cursor_h);
                last_win32_cursor = eff_cursor;
                last_cursor_from_dxgi = false;
                cursor_shape_dirty = true;
            }
        }

        cursor_visible = (cursor_w > 0);
        cursor_x = static_cast<int>(pos.x - rect.left) - cursor_hot_x;
        cursor_y = static_cast<int>(pos.y - rect.top) - cursor_hot_y;
    }

    void DrawCursorOverlayGpu() {
        if (!cursor_visible || !cursor_srv || cursor_w <= 0 || cursor_h <= 0 ||
            !compose_rtv || !cursor_vs || !cursor_ps || !cursor_blend || !cursor_sampler || !cursor_raster) {
            return;
        }
        ID3D11RenderTargetView* rtv = compose_rtv.Get();
        d3d_ctx->OMSetRenderTargets(1, &rtv, nullptr);
        const float blend_factor[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        d3d_ctx->OMSetBlendState(cursor_blend.Get(), blend_factor, 0xFFFFFFFFu);
        d3d_ctx->RSSetState(cursor_raster.Get());
        D3D11_VIEWPORT vp_rect{};
        vp_rect.TopLeftX = static_cast<float>(cursor_x);
        vp_rect.TopLeftY = static_cast<float>(cursor_y);
        vp_rect.Width = static_cast<float>(cursor_w);
        vp_rect.Height = static_cast<float>(cursor_h);
        vp_rect.MinDepth = 0.0f;
        vp_rect.MaxDepth = 1.0f;
        d3d_ctx->RSSetViewports(1, &vp_rect);
        d3d_ctx->IASetInputLayout(nullptr);
        d3d_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        d3d_ctx->VSSetShader(cursor_vs.Get(), nullptr, 0);
        d3d_ctx->PSSetShader(cursor_ps.Get(), nullptr, 0);
        ID3D11ShaderResourceView* srv = cursor_srv.Get();
        d3d_ctx->PSSetShaderResources(0, 1, &srv);
        ID3D11SamplerState* samp = cursor_sampler.Get();
        d3d_ctx->PSSetSamplers(0, 1, &samp);
        d3d_ctx->Draw(4, 0);

        ID3D11ShaderResourceView* null_srv = nullptr;
        d3d_ctx->PSSetShaderResources(0, 1, &null_srv);
        ID3D11RenderTargetView* null_rtv = nullptr;
        d3d_ctx->OMSetRenderTargets(1, &null_rtv, nullptr);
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
        auto set_bt709_full = [](IMFMediaType* mt) {
            mt->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
            mt->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
            mt->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
            mt->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_0_255);
        };
        auto clear_color_tags = [](IMFMediaType* mt) {
            mt->DeleteItem(MF_MT_VIDEO_PRIMARIES);
            mt->DeleteItem(MF_MT_YUV_MATRIX);
            mt->DeleteItem(MF_MT_TRANSFER_FUNCTION);
            mt->DeleteItem(MF_MT_VIDEO_NOMINAL_RANGE);
        };
        if (!params.hdr) {
            set_bt709_full(out_type.Get());
        }
        bool set_profile = false;
        if (codec == streaming::Codec::H264) {
            out_type->SetUINT32(MF_MT_MPEG2_PROFILE, 100u);
            set_profile = true;
        } else if (codec == streaming::Codec::Hevc) {
            out_type->SetUINT32(MF_MT_MPEG2_PROFILE, params.hdr ? 2u : 1u);
            set_profile = true;
        }
        HRESULT out_hr = mft->SetOutputType(0, out_type.Get(), 0);
        if (FAILED(out_hr) && !params.hdr) {
            clear_color_tags(out_type.Get());
            out_hr = mft->SetOutputType(0, out_type.Get(), 0);
        }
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
        if (!params.hdr) {
            set_bt709_full(in_type.Get());
        }
        HRESULT in_hr = mft->SetInputType(0, in_type.Get(), 0);
        if (FAILED(in_hr) && !params.hdr) {
            clear_color_tags(in_type.Get());
            in_hr = mft->SetInputType(0, in_type.Get(), 0);
        }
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
            v.ulVal = static_cast<ULONG>(static_cast<double>(bitrate_bps) * 1.35);
            codec_api->SetValue(&CODECAPI_AVEncCommonMaxBitRate, &v);

            // 12-frame leaky-bucket VBV lets complex motion and scene cuts keep crisp detail
            // without adding buffering delay (0 B-frames and low-latency mode stay active).
            const std::uint64_t vbv_bytes =
                (static_cast<std::uint64_t>(bitrate_bps) * 12ULL) /
                (8ULL * static_cast<std::uint64_t>(std::max(30, params.fps)));
            const ULONG buf_bytes = std::clamp<ULONG>(static_cast<ULONG>(vbv_bytes),
                                                      512u * 1024u, 3u * 1024u * 1024u);
            v.ulVal = buf_bytes;
            codec_api->SetValue(&CODECAPI_AVEncCommonBufferSize, &v);

            const int max_qvs = params.fps >= 120 ? 65 : 75;
            v.ulVal = static_cast<ULONG>(std::clamp(params.quality_vs_speed, 0, max_qvs));
            codec_api->SetValue(&CODECAPI_AVEncCommonQualityVsSpeed, &v);

            v.ulVal = static_cast<ULONG>(std::max(30, params.fps)) * 10u;
            codec_api->SetValue(&CODECAPI_AVEncMPVGOPSize, &v);
        }

        encoder->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
        encoder->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
        return true;
    }

    Status InitEncoder() {
        if (params.codec == streaming::Codec::DenWave) {
            auto dw = std::make_unique<streaming::DenWaveEncoder>();
            streaming::DenWaveConfig cfg;
            cfg.width = params.width;
            cfg.height = params.height;
            cfg.fps = std::max(30, params.fps);
            cfg.target_bitrate_kbps = params.bitrate_kbps;
            if (!dw->Init(cfg)) {
                return Status::Fail("DenWaveEncoder::Init failed.");
            }
            denwave = std::move(dw);
            active_codec = streaming::Codec::DenWave;
            uses_d3d_input = true;
            std::lock_guard lock(stats_mutex);
            stats.active_codec = streaming::ToString(active_codec);
            stats.encoder_backend = "denwave-444";
            stats.uses_d3d_input = true;
            stats.bitrate_kbps = params.bitrate_kbps;
            stats.fec_percentage = params.fec_percentage;
            stats.last_error.clear();
            return {};
        }

        // Prefer direct NVENC (10-bit P010 + Spatial/Temporal AQ + Intra-Refresh + ULL)
        // when running on an NVIDIA GPU, falling back cleanly to Media Foundation MFT.
        {
            std::array<ID3D11Texture2D*, kRingSize> ring_ptrs{};
            for (std::size_t i = 0; i < kRingSize; ++i) {
                ring_ptrs[i] = nv12_ring[i].Get();
            }
            NvEncConfig nv_cfg;
            nv_cfg.width = params.width;
            nv_cfg.height = params.height;
            nv_cfg.fps = params.fps;
            nv_cfg.codec = params.codec;
            nv_cfg.bitrate_kbps = params.bitrate_kbps;
            nv_cfg.hdr = params.hdr;
            nv_cfg.allow_10bit = ring_is_p010;
            const Status nv_st = nvenc.Init(d3d_dev.Get(), nv_cfg, ring_is_p010, ring_ptrs);
            if (nv_st.ok) {
                active_codec = nvenc.ActiveCodec();
                uses_d3d_input = true;
                std::lock_guard lock(stats_mutex);
                stats.active_codec = streaming::ToString(active_codec);
                stats.encoder_backend = nvenc.BackendLabel();
                stats.uses_d3d_input = true;
                stats.bitrate_kbps = params.bitrate_kbps;
                stats.fec_percentage = params.fec_percentage;
                stats.last_error.clear();
                return {};
            }
            log::Info("host", "Direct NVENC unavailable ({}); falling back to Media Foundation MFT.", nv_st.error);
            if (ring_is_p010 && !RecreateRingAsNv12()) {
                return Status::Fail("Failed recreating NV12 ring for MFT fallback.");
            }
        }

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
                stats.encoder_backend = "mft-" + stats.active_codec;
                stats.uses_d3d_input = uses_d3d_input;
                stats.bitrate_kbps = params.bitrate_kbps;
                stats.fec_percentage = params.fec_percentage;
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
                    stats.encoder_backend = "mft-h264-sw";
                    stats.uses_d3d_input = uses_d3d_input;
                    stats.bitrate_kbps = params.bitrate_kbps;
                    stats.fec_percentage = params.fec_percentage;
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

        const std::size_t est_parity = fec_pct > 0 ? ((total_data_shards * fec_pct + 99u) / 100u) : 0u;
        const std::size_t est_total_pkts = total_data_shards + est_parity;
        const bool pace_burst = est_total_pkts > 32u;
        std::chrono::microseconds paced_total{0};
        auto pace_if_needed = [&](std::size_t sent_so_far) {
            if (!pace_burst || (sent_so_far & 15u) != 0 || paced_total >= std::chrono::microseconds(1200)) {
                return;
            }
            const auto p0 = std::chrono::steady_clock::now();
            const auto target = p0 + std::chrono::microseconds(40);
            while (std::chrono::steady_clock::now() < target) {
                YieldProcessor();
            }
            paced_total += std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - p0);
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
                pace_if_needed(static_cast<std::size_t>(sent_count));
            }

            {
                std::lock_guard lock(stats_mutex);
                stats.packets_sent += k;
                if (b + 1 == block_count) {
                    stats.frames_encoded++;
                }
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
                        pace_if_needed(static_cast<std::size_t>(sent_count));
                    }
                    if (!parity.empty()) {
                        std::lock_guard lock(stats_mutex);
                        stats.packets_sent += parity.size();
                    }
                }
            }
        }
    }

    void EnqueueEncodedFrame(std::span<const std::uint8_t> bitstream,
                             bool is_idr,
                             std::uint16_t latency_tenth_ms,
                             std::uint32_t ts_90khz) {
        if (bitstream.empty()) {
            return;
        }
        bool has_dst = false;
        {
            std::lock_guard lock(endpoint_mutex);
            has_dst = has_client_addr;
        }
        if (!has_dst) {
            return;
        }
        EncodedFrameJob job;
        job.bitstream.assign(bitstream.begin(), bitstream.end());
        job.is_idr = is_idr;
        job.latency_tenth_ms = latency_tenth_ms;
        job.ts_90khz = ts_90khz;
        std::uint64_t dropped = 0;
        {
            std::lock_guard lock(sender_mutex);
            // Bound latency to kMaxSenderQueue; drop oldest non-IDR when full, never drop an IDR.
            while (sender_queue.size() >= kMaxSenderQueue) {
                auto it = std::find_if(sender_queue.begin(), sender_queue.end(),
                                       [](const EncodedFrameJob& j) { return !j.is_idr; });
                if (it != sender_queue.end()) {
                    sender_queue.erase(it);
                    ++dropped;
                } else {
                    break;
                }
            }
            sender_queue.push_back(std::move(job));
        }
        if (dropped > 0) {
            // Evicting a non-IDR breaks the receiver's reference chain (infinite GOP); force IDR.
            idr_requested.store(true);
            std::lock_guard lock(stats_mutex);
            stats.sender_queue_dropped += dropped;
        }
        sender_cv.notify_one();
    }

    void RunSenderThread() {
        DWORD mmcss_task = 0;
        HANDLE avrt_handle = AvSetMmThreadCharacteristicsW(L"Capture", &mmcss_task);
        while (true) {
            EncodedFrameJob job;
            {
                std::unique_lock lock(sender_mutex);
                sender_cv.wait(lock, [&] { return stop.load() || !sender_queue.empty(); });
                if (stop.load() && sender_queue.empty()) {
                    break;
                }
                job = std::move(sender_queue.front());
                sender_queue.pop_front();
            }
            PacketizeAndSendFrame(job.bitstream, job.is_idr, job.latency_tenth_ms, job.ts_90khz);
        }
        if (avrt_handle) {
            AvRevertMmThreadCharacteristics(avrt_handle);
        }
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
            EnqueueEncodedFrame(bytes, is_idr, latency_tenth_ms, ts_90khz);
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
            for (int wait = 0; wait < 80 && async_need_input <= 0 && !stop.load(); ++wait) {
                if (wait < 8) {
                    SwitchToThread();
                } else {
                    std::this_thread::sleep_for(std::chrono::microseconds(250));
                }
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
            v.ulVal = static_cast<ULONG>(static_cast<double>(new_br) * 1350.0);
            codec_api->SetValue(&CODECAPI_AVEncCommonMaxBitRate, &v);
            std::lock_guard lock(stats_mutex);
            stats.bitrate_kbps = new_br;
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
        for (int wait = 0; wait < 48 && !stop.load(); ++wait) {
            bool emitted = false;
            if (!DrainAsyncEvents(latency_tenth_ms, ts_90khz, emitted)) {
                return false;
            }
            if (emitted) {
                break;
            }
            if (wait < 8) {
                SwitchToThread();
            } else {
                std::this_thread::sleep_for(std::chrono::microseconds(250));
            }
        }
        return true;
    }

    bool EncodeAndEnqueueFrame(std::size_t slot,
                               std::uint64_t sample_time_100ns,
                               std::uint64_t duration_100ns,
                               std::uint16_t latency_tenth_ms,
                               std::uint32_t ts_90khz) {
        if (denwave) {
            if (!bgra_staging) {
                return false;
            }
            const bool want_idr = idr_requested.exchange(false) || (force_idr_burst.load() > 0);
            if (want_idr && force_idr_burst.load() > 0) {
                force_idr_burst.fetch_sub(1);
            }
            const int new_br = requested_bitrate_kbps.exchange(0);
            if (new_br > 0) {
                denwave->SetTargetBitrateKbps(new_br);
                std::lock_guard lock(stats_mutex);
                stats.bitrate_kbps = new_br;
            }
            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (FAILED(d3d_ctx->Map(bgra_staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
                return false;
            }
            streaming::DenWaveFrameStats dw_stats{};
            const bool ok = denwave->EncodeFrame(
                static_cast<const std::uint8_t*>(mapped.pData), static_cast<int>(mapped.RowPitch),
                streaming::DenWavePixelOrder::Bgra, want_idr, encoded_scratch, &dw_stats);
            d3d_ctx->Unmap(bgra_staging.Get(), 0);
            if (!ok || encoded_scratch.empty()) {
                return false;
            }
            EnqueueEncodedFrame(encoded_scratch, dw_stats.is_keyframe, latency_tenth_ms, ts_90khz);
            return true;
        }

        if (nvenc.Active()) {
            const bool want_idr = idr_requested.exchange(false) || (force_idr_burst.load() > 0);
            if (want_idr && force_idr_burst.load() > 0) {
                force_idr_burst.fetch_sub(1);
            }
            const int new_br = requested_bitrate_kbps.exchange(0);
            if (new_br > 0 && nvenc.SetBitrateKbps(new_br)) {
                std::lock_guard lock(stats_mutex);
                stats.bitrate_kbps = new_br;
            }
            bool is_idr = false;
            if (!nvenc.EncodeSlot(slot, sample_time_100ns, duration_100ns, want_idr, encoded_scratch, is_idr) ||
                encoded_scratch.empty()) {
                return false;
            }
            EnqueueEncodedFrame(encoded_scratch, is_idr, latency_tenth_ms, ts_90khz);
            return true;
        }

        return SubmitNv12SampleToMft(slot, sample_time_100ns, duration_100ns, latency_tenth_ms, ts_90khz);
    }

    void RunPingThread() {
        static constexpr char kPunch[] = "EMUDEN_PUNCH_V1";
        std::array<char, 256> buf{};
        while (!stop.load()) {
            {
                sockaddr_in target{};
                bool do_punch = false;
                const auto now = std::chrono::steady_clock::now();
                {
                    std::lock_guard lock(endpoint_mutex);
                    if (punch_pending && has_client_addr && now < punch_deadline &&
                        now - last_punch_sent >= std::chrono::milliseconds(90)) {
                        target = client_addr;
                        last_punch_sent = now;
                        do_punch = true;
                    }
                }
                if (do_punch && udp_sock != INVALID_SOCKET) {
                    sendto(udp_sock, kPunch, static_cast<int>(sizeof(kPunch) - 1), 0,
                           reinterpret_cast<const sockaddr*>(&target), sizeof(target));
                }
            }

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
                const bool is_punch =
                    (n == static_cast<int>(sizeof(kPunch) - 1) && std::memcmp(buf.data(), kPunch, sizeof(kPunch) - 1) == 0);
                bool changed = false;
                {
                    std::lock_guard lock(endpoint_mutex);
                    if (!has_client_addr || client_addr.sin_addr.s_addr != from.sin_addr.s_addr ||
                        client_addr.sin_port != from.sin_port) {
                        changed = true;
                    }
                    client_addr = from;
                    has_client_addr = true;
                    if (!is_punch) {
                        punch_pending = false;
                    }
                }
                if (is_punch) {
                    sendto(udp_sock, kPunch, static_cast<int>(sizeof(kPunch) - 1), 0,
                           reinterpret_cast<const sockaddr*>(&from), flen);
                } else {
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
    }

    void RunEncodeThread() {
        DWORD mmcss_task = 0;
        HANDLE avrt_handle = AvSetMmThreadCharacteristicsW(L"Capture", &mmcss_task);
        if (!avrt_handle) {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
        }
        while (true) {
            AsyncInFlightJob job{};
            {
                std::unique_lock lock(encode_mutex);
                encode_cv.wait(lock, [&] {
                    return encode_stop.load() || !async_in_flight_queue.empty();
                });
                if (async_in_flight_queue.empty() && encode_stop.load()) {
                    break;
                }
                job = async_in_flight_queue.front();
                async_in_flight_queue.pop_front();
            }

            bool is_idr = false;
            bool timed_out = false;
            const std::uint32_t timeout_ms = stop.load() ? 100u : 1000u;
            const bool ok = nvenc.WaitAndReadSlotAsync(job.slot, job.force_idr, timeout_ms,
                                                       encoded_scratch, is_idr, &timed_out);
            const auto done_time = std::chrono::steady_clock::now();
            const double enc_ms =
                std::chrono::duration<double, std::milli>(done_time - job.submit_time).count();
            const auto total_us =
                std::chrono::duration_cast<std::chrono::microseconds>(done_time - job.acq_done).count();
            const std::uint16_t tenth_ms =
                static_cast<std::uint16_t>(std::clamp<long long>(total_us / 100, 1, 500));

            {
                std::lock_guard lock(stats_mutex);
                stats.avg_encode_ms = stats.avg_encode_ms <= 0.0
                                          ? enc_ms
                                          : (stats.avg_encode_ms * 0.85 + enc_ms * 0.15);
                if (!ok || encoded_scratch.empty()) {
                    stats.encode_failed++;
                    stats.last_nvenc_status = nvenc.LastErrorStatus();
                }
            }
            if (!ok || encoded_scratch.empty()) {
                // Dropping a frame advances NVENC's DPB without advancing RTP frame_index; force an
                // immediate IDR burst so the guest never freezes on broken infinite-GOP references.
                force_idr_burst.store(2);
                idr_requested.store(true);
                if (timed_out && !stop.load()) {
                    log::Warn("host", "Async NVENC encode timed out; flagging encoder session for recycle.");
                    encoder_needs_reinit.store(true, std::memory_order_release);
                }
            } else {
                EnqueueEncodedFrame(encoded_scratch, is_idr, tenth_ms, job.ts_90khz);
                if (!job.is_fresh) {
                    std::lock_guard lock(stats_mutex);
                    stats.duplicate_frames_encoded++;
                }
            }
            {
                std::lock_guard lock(encode_mutex);
                if (job.slot < kRingSize) {
                    slot_in_use[job.slot] = false;
                }
            }
            slot_free_cv.notify_one();
        }
        if (avrt_handle) {
            AvRevertMmThreadCharacteristics(avrt_handle);
        }
    }

    bool RunCaptureSession(int& consecutive_init_failures) {
        // Attach this brand-new thread to the active input desktop before COM/MF/D3D11/NVENC so
        // SetThreadDesktop succeeds cleanly (no owned windows or hooks yet).
        DWORD init_desk_err = 0;
        if (!SyncCaptureThreadToInputDesktop(&init_desk_err)) {
            log::Warn("host", "Capture session initial SetThreadDesktop failed (err={}).", init_desk_err);
        }
        timeBeginPeriod(1);
        DWORD mmcss_task = 0;
        HANDLE avrt_handle = AvSetMmThreadCharacteristicsW(L"Capture", &mmcss_task);
        if (!avrt_handle) {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
        }
        const HRESULT com_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        MFStartup(MF_VERSION, MFSTARTUP_LITE);

        const auto cleanup = [&] {
            encode_stop.store(true);
            encode_cv.notify_all();
            if (encode_thread.joinable()) {
                encode_thread.join();
            }
            {
                std::lock_guard lock(encode_mutex);
                async_in_flight_queue.clear();
                slot_in_use.fill(false);
            }
            slot_free_cv.notify_all();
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

        const Status d3d_st = InitD3dAndDuplication();
        if (!d3d_st.ok) {
            ++consecutive_init_failures;
            if (consecutive_init_failures == 1 || (consecutive_init_failures % 5) == 0) {
                log::Warn("host", "Capture D3D/DXGI init failed (attempt {}): {}",
                          consecutive_init_failures, d3d_st.error);
            }
            if (consecutive_init_failures > 10) {
                std::lock_guard lock(stats_mutex);
                stats.last_error = d3d_st.error;
            }
            cleanup();
            return !stop.load();
        }
        if (const Status enc_st = InitEncoder(); !enc_st.ok) {
            ++consecutive_init_failures;
            log::Warn("host", "Capture encoder init failed (attempt {}): {}",
                      consecutive_init_failures, enc_st.error);
            if (consecutive_init_failures > 10) {
                std::lock_guard lock(stats_mutex);
                stats.last_error = enc_st.error;
            }
            cleanup();
            return !stop.load();
        }
        consecutive_init_failures = 0;
        {
            std::lock_guard lock(stats_mutex);
            stats.last_error.clear();
        }

        const bool use_async_nvenc_events = nvenc.Active() && nvenc.AsyncEnabled();
        {
            std::lock_guard lock(encode_mutex);
            async_in_flight_queue.clear();
            slot_in_use.fill(false);
        }
        encode_stop.store(false);
        encoder_needs_reinit.store(false, std::memory_order_release);
        if (use_async_nvenc_events) {
            encode_thread = std::thread(&Impl::RunEncodeThread, this);
        }

        const int target_fps = std::max(30, params.fps);
        const std::uint64_t frame_dur_100ns = 10000000ULL / static_cast<std::uint64_t>(target_fps);
        // Keep a sparse heartbeat when the desktop is completely idle so late joiners and
        // static screens stay alive without wasting bitrate re-encoding stale game frames.
        const auto idle_keepalive = std::chrono::milliseconds(100);
        auto last_encode_time = std::chrono::steady_clock::now() - idle_keepalive;
        CaptureRatePacer pacer;
        pacer.Reset(target_fps, 0);
        bool has_converted_frame = false;
        bool has_desktop_frame = false;
        bool deferred_fresh_frame = false;
        bool in_flight_full_last = false;
        auto deferred_acq_time = std::chrono::steady_clock::now();
        bool prev_cursor_visible = false;
        int prev_cursor_x = 0;
        int prev_cursor_y = 0;
        auto fps_window_start = std::chrono::steady_clock::now();
        std::uint64_t prev_encoded_frames = 0;
        std::uint64_t prev_unique_frames = 0;
        {
            std::lock_guard lock(stats_mutex);
            prev_encoded_frames = stats.frames_encoded;
            prev_unique_frames = stats.unique_frames_captured;
        }

        auto update_fps_window = [&] {
            const auto now = std::chrono::steady_clock::now();
            if (now - fps_window_start >= std::chrono::seconds(1)) {
                const double dt = std::chrono::duration<double>(now - fps_window_start).count();
                std::lock_guard lock(stats_mutex);
                const std::uint64_t enc_delta = stats.frames_encoded - prev_encoded_frames;
                const std::uint64_t uniq_delta = stats.unique_frames_captured - prev_unique_frames;
                stats.encoded_fps = static_cast<double>(enc_delta) / dt;
                stats.unique_fps = static_cast<double>(uniq_delta) / dt;
                stats.cursor_visible = cursor_visible;
                stats.cursor_x = cursor_x;
                stats.cursor_y = cursor_y;
                prev_encoded_frames = stats.frames_encoded;
                prev_unique_frames = stats.unique_frames_captured;
                fps_window_start = now;
            }
        };

        auto elapsed_us_since_start = [&](std::chrono::steady_clock::time_point tp) -> std::uint64_t {
            if (tp <= stream_start) {
                return 0;
            }
            return static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(tp - stream_start).count());
        };

        auto convert_desktop_to_slot = [&](std::size_t write_slot,
                                           ID3D11Texture2D* direct_src_tex) -> bool {
            const bool need_cursor_compose = cursor_visible && cursor_srv && cursor_w > 0 && cursor_h > 0 &&
                                             compose_bgra && compose_rtv && compose_in_view;
            if (!need_cursor_compose && desktop_bgra && desktop_in_view && nv12_out_views[write_slot]) {
                // Skip the extra compose_bgra copy when no cursor is visible (active game fast path).
                D3D11_VIDEO_PROCESSOR_STREAM stream{};
                stream.Enable = TRUE;
                stream.pInputSurface = desktop_in_view.Get();
                video_ctx->VideoProcessorBlt(vp.Get(), nv12_out_views[write_slot].Get(), 0, 1, &stream);
                if (!nvenc.Active()) {
                    d3d_ctx->Flush();
                }
                last_good_slot = write_slot;
                has_converted_frame = true;
                return true;
            }
            if (desktop_bgra && compose_bgra && compose_in_view && nv12_out_views[write_slot]) {
                d3d_ctx->CopyResource(compose_bgra.Get(), desktop_bgra.Get());
                DrawCursorOverlayGpu();
                D3D11_VIDEO_PROCESSOR_STREAM stream{};
                stream.Enable = TRUE;
                stream.pInputSurface = compose_in_view.Get();
                video_ctx->VideoProcessorBlt(vp.Get(), nv12_out_views[write_slot].Get(), 0, 1, &stream);
                if (!nvenc.Active()) {
                    d3d_ctx->Flush();
                }
                last_good_slot = write_slot;
                has_converted_frame = true;
                return true;
            }
            if (direct_src_tex && nv12_out_views[write_slot]) {
                D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd{};
                ivd.FourCC = 0;
                ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
                ComPtr<ID3D11VideoProcessorInputView> in_view;
                if (SUCCEEDED(video_dev->CreateVideoProcessorInputView(
                        direct_src_tex, vp_enum.Get(), &ivd, &in_view))) {
                    D3D11_VIDEO_PROCESSOR_STREAM stream{};
                    stream.Enable = TRUE;
                    stream.pInputSurface = in_view.Get();
                    video_ctx->VideoProcessorBlt(vp.Get(), nv12_out_views[write_slot].Get(), 0, 1, &stream);
                    if (!nvenc.Active()) {
                        d3d_ctx->Flush();
                    }
                    last_good_slot = write_slot;
                    has_converted_frame = true;
                    return true;
                }
            }
            return false;
        };

        int dupl_recreate_failures = 0;
        std::uint64_t last_desk_check_ms = 0;
        auto reset_duplication_state = [&] {
            has_desktop_frame = false;
            has_converted_frame = false;
            deferred_fresh_frame = false;
            in_flight_full_last = false;
            has_dxgi_pointer = false;
            dxgi_has_shape = false;
            dxgi_shape_has_opaque = false;
            dxgi_pointer_visible = false;
            last_win32_cursor = nullptr;
            last_cursor_from_dxgi = false;
            cursor_w = 0;
            cursor_h = 0;
            has_probe_cache = false;
            duplication.Reset();
        };

        bool needs_reinit = false;
        auto try_recover_or_recycle = [&](HRESULT acr_hr) -> bool {
            bool desk_ok = true;
            DWORD desk_err = 0;
            bool factory_current = true;
            HRESULT dupl_hr = S_OK;
            if (TryRecreateDuplication(dupl_recreate_failures, desk_ok, desk_err, factory_current, dupl_hr)) {
                return false;
            }
            const CaptureRecoveryCheck chk{
                desk_ok, factory_current, dupl_recreate_failures, static_cast<std::uint32_t>(acr_hr)};
            if (ShouldRecycleCaptureSession(chk)) {
                log::Warn("host",
                          "Recycling capture session (acr=0x{:08X}, desk_ok={}, desk_err={}, "
                          "factory_current={}, dupl_hr=0x{:08X}, fails={}).",
                          static_cast<unsigned>(acr_hr), desk_ok, desk_err, factory_current,
                          static_cast<unsigned>(dupl_hr), dupl_recreate_failures);
                needs_reinit = true;
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(40));
            return false;
        };

        while (!stop.load()) {
            if (encoder_needs_reinit.exchange(false, std::memory_order_acq_rel)) {
                log::Warn("host", "Recycling capture/NVENC session after async encoder timeout.");
                needs_reinit = true;
                break;
            }
            if (!duplication) {
                if (try_recover_or_recycle(S_OK)) {
                    break;
                }
                update_fps_window();
                continue;
            }
            ComPtr<IDXGIResource> res;
            DXGI_OUTDUPL_FRAME_INFO fi{};
            // Wait long enough for a full 120 Hz frame (avoid spurious 8 ms timeouts on 8.33 ms vsync)
            // or wake quickly when a deferred frame is waiting on the token bucket.
            const bool urgent_idr_pre = idr_requested.load() || (force_idr_burst.load() > 0);
            const UINT acq_ms = !has_converted_frame
                                    ? 50u
                                    : ((deferred_fresh_frame || urgent_idr_pre)
                                           ? std::clamp<UINT>(
                                                 pacer.WaitMsUntilReady(elapsed_us_since_start(
                                                     std::chrono::steady_clock::now())),
                                                 1u, 4u)
                                           : 20u);
            const HRESULT acr = duplication->AcquireNextFrame(acq_ms, &fi, &res);
            const auto acq_done = std::chrono::steady_clock::now();
            if (acr == DXGI_ERROR_ACCESS_LOST) {
                reset_duplication_state();
                if (try_recover_or_recycle(acr)) {
                    break;
                }
                update_fps_window();
                continue;
            }
            if (FAILED(acr)) {
                if (ShouldRecycleCaptureSession(
                        {true, true, 0, static_cast<std::uint32_t>(acr)})) {
                    log::Warn("host", "AcquireNextFrame fatal HRESULT=0x{:08X}; recycling capture session.",
                              static_cast<unsigned>(acr));
                    needs_reinit = true;
                    break;
                }
                const std::uint64_t now_desk_ms = NowSteadyMs();
                if (now_desk_ms < last_desk_check_ms || (now_desk_ms - last_desk_check_ms) >= 100ULL) {
                    last_desk_check_ms = now_desk_ms;
                    if (IsThreadDesktopDifferentFromInputDesktop() ||
                        (dxgi_factory && dxgi_factory->IsCurrent() == FALSE)) {
                        reset_duplication_state();
                        if (try_recover_or_recycle(acr)) {
                            break;
                        }
                        update_fps_window();
                        continue;
                    }
                }
            }
            bool desktop_dirty = false;
            bool dxgi_mouse = false;
            std::uint64_t accum_dropped = 0;
            ComPtr<ID3D11Texture2D> direct_src_tex;
            if (SUCCEEDED(acr)) {
                if (fi.AccumulatedFrames > 1) {
                    accum_dropped = static_cast<std::uint64_t>(fi.AccumulatedFrames - 1);
                }
                if (fi.LastPresentTime.QuadPart != 0 || !has_desktop_frame) {
                    if (SUCCEEDED(res.As(&direct_src_tex)) && desktop_bgra) {
                        d3d_ctx->CopyResource(desktop_bgra.Get(), direct_src_tex.Get());
                        has_desktop_frame = true;
                        desktop_dirty = true;
                    } else if (direct_src_tex) {
                        has_desktop_frame = true;
                        desktop_dirty = true;
                    }
                }
                if (fi.LastMouseUpdateTime.QuadPart != 0) {
                    dxgi_mouse = true;
                    has_dxgi_pointer = true;
                    dxgi_pointer_visible = (fi.PointerPosition.Visible != FALSE);
                    dxgi_pointer_x = fi.PointerPosition.Position.x;
                    dxgi_pointer_y = fi.PointerPosition.Position.y;
                    cursor_visible = dxgi_pointer_visible && !cursor_hidden.load(std::memory_order_relaxed);
                    cursor_x = dxgi_pointer_x;
                    cursor_y = dxgi_pointer_y;
                    if (fi.PointerShapeBufferSize > 0) {
                        dxgi_shape_raw.resize(fi.PointerShapeBufferSize);
                        UINT req_sz = fi.PointerShapeBufferSize;
                        DXGI_OUTDUPL_POINTER_SHAPE_INFO shape_info{};
                        if (SUCCEEDED(duplication->GetFramePointerShape(
                                req_sz, dxgi_shape_raw.data(), &req_sz, &shape_info))) {
                            UpdateDxgiPointerShape(dxgi_shape_raw.data(), shape_info);
                            dxgi_has_shape = true;
                            cursor_shape_dirty = true;
                        }
                    }
                }
                duplication->ReleaseFrame();
            }

            PollWin32CursorFallback(dxgi_mouse);
            const bool cursor_changed =
                cursor_shape_dirty || (cursor_visible != prev_cursor_visible) ||
                (cursor_visible && (cursor_x != prev_cursor_x || cursor_y != prev_cursor_y));
            const bool fresh_update = desktop_dirty || cursor_changed || !has_converted_frame;

            if (has_desktop_frame && fresh_update) {
                if (denwave) {
                    const bool need_cursor_compose = cursor_visible && cursor_srv && cursor_w > 0 && cursor_h > 0 &&
                                                     compose_bgra && compose_rtv;
                    ID3D11Texture2D* src_tex = desktop_bgra.Get();
                    ID3D11VideoProcessorInputView* src_view = desktop_in_view.Get();
                    if (need_cursor_compose && desktop_bgra) {
                        d3d_ctx->CopyResource(compose_bgra.Get(), desktop_bgra.Get());
                        DrawCursorOverlayGpu();
                        src_tex = compose_bgra.Get();
                        src_view = compose_in_view.Get();
                    }
                    if (bgra_staging && src_tex) {
                        if (src_width == static_cast<UINT>(params.width) &&
                            src_height == static_cast<UINT>(params.height) &&
                            src_format == DXGI_FORMAT_B8G8R8A8_UNORM) {
                            // 1:1 native 4:4:4 BGRA capture with zero chroma subsampling or scaling pass.
                            d3d_ctx->CopyResource(bgra_staging.Get(), src_tex);
                            d3d_ctx->Flush();
                            has_converted_frame = true;
                        } else if (bgra_scaled && bgra_scaled_out_view && src_view && vp) {
                            D3D11_VIDEO_PROCESSOR_STREAM stream{};
                            stream.Enable = TRUE;
                            stream.pInputSurface = src_view;
                            video_ctx->VideoProcessorBlt(vp.Get(), bgra_scaled_out_view.Get(), 0, 1, &stream);
                            d3d_ctx->CopyResource(bgra_staging.Get(), bgra_scaled.Get());
                            d3d_ctx->Flush();
                            has_converted_frame = true;
                        }
                    }
                }
                if (deferred_fresh_frame && desktop_dirty) {
                    std::lock_guard lock(stats_mutex);
                    if (in_flight_full_last) {
                        stats.encode_overwritten_dropped++;
                    } else {
                        stats.too_soon_dropped++;
                    }
                }
                deferred_fresh_frame = true;
                deferred_acq_time = acq_done;
                prev_cursor_visible = cursor_visible;
                prev_cursor_x = cursor_x;
                prev_cursor_y = cursor_y;
                cursor_shape_dirty = false;
                {
                    std::lock_guard lock(stats_mutex);
                    if (desktop_dirty) {
                        stats.unique_frames_captured++;
                    }
                    stats.accumulated_frames_dropped += accum_dropped;
                    stats.cursor_visible = cursor_visible;
                    stats.cursor_x = cursor_x;
                    stats.cursor_y = cursor_y;
                }
            } else if (accum_dropped > 0) {
                std::lock_guard lock(stats_mutex);
                stats.accumulated_frames_dropped += accum_dropped;
            }

            bool ready_for_client = false;
            {
                std::lock_guard lock(endpoint_mutex);
                ready_for_client = has_client_addr;
            }

            const bool urgent_idr = idr_requested.load() || (force_idr_burst.load() > 0);
            const auto since_last_enc = acq_done - last_encode_time;
            const bool need_keepalive = !deferred_fresh_frame && (since_last_enc >= idle_keepalive);
            const std::uint64_t acq_us = elapsed_us_since_start(acq_done);
            const bool can_attempt_fresh =
                deferred_fresh_frame && (urgent_idr || pacer.WaitMsUntilReady(acq_us) == 0u);
            const bool should_encode = has_desktop_frame && ready_for_client &&
                                       (urgent_idr || can_attempt_fresh || (need_keepalive && has_converted_frame));

            if (deferred_fresh_frame && !urgent_idr && !can_attempt_fresh) {
                in_flight_full_last = false;
            }

            if (should_encode) {
                const bool was_fresh = deferred_fresh_frame;
                const auto src_acq_time = was_fresh ? deferred_acq_time : acq_done;
                const auto enc_start = std::chrono::steady_clock::now();
                const std::uint64_t now_100ns = static_cast<std::uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(enc_start - stream_start).count() / 100);
                const std::uint64_t sample_pts = has_encoded_any ? std::max(now_100ns, last_sample_pts + 1ULL) : 0ULL;
                const std::uint64_t real_dur_100ns =
                    has_encoded_any
                        ? std::clamp<std::uint64_t>(sample_pts - last_sample_pts, frame_dur_100ns, 1000000ULL)
                        : frame_dur_100ns;
                const std::uint32_t ts90 = static_cast<std::uint32_t>((sample_pts * 9ULL) / 1000ULL);

                if (use_async_nvenc_events) {
                    std::size_t write_slot = kRingSize;
                    bool have_slot = false;
                    {
                        std::unique_lock lock(encode_mutex);
                        if (async_in_flight_queue.size() >= kMaxAsyncInFlight) {
                            slot_free_cv.wait_for(lock, std::chrono::milliseconds(2), [&] {
                                return stop.load() || async_in_flight_queue.size() < kMaxAsyncInFlight;
                            });
                        }
                        if (!stop.load() && async_in_flight_queue.size() < kMaxAsyncInFlight) {
                            for (std::size_t off = 1; off <= kRingSize; ++off) {
                                const std::size_t cand = (last_good_slot + off) % kRingSize;
                                if (!slot_in_use[cand]) {
                                    write_slot = cand;
                                    have_slot = true;
                                    break;
                                }
                            }
                        }
                    }

                    if (!have_slot) {
                        in_flight_full_last = true;
                        std::lock_guard lock(stats_mutex);
                        stats.encode_slot_busy_dropped++;
                    } else if (convert_desktop_to_slot(write_slot, direct_src_tex.Get())) {
                        if (was_fresh && !urgent_idr) {
                            (void)pacer.TryConsume(acq_us);
                        }
                        const bool want_idr = idr_requested.exchange(false) || (force_idr_burst.load() > 0);
                        if (want_idr && force_idr_burst.load() > 0) {
                            force_idr_burst.fetch_sub(1);
                        }
                        const int new_br = requested_bitrate_kbps.exchange(0);
                        if (new_br > 0 && nvenc.SetBitrateKbps(new_br)) {
                            std::lock_guard lock(stats_mutex);
                            stats.bitrate_kbps = new_br;
                        }
                        const auto submit_time = std::chrono::steady_clock::now();
                        const bool submitted =
                            nvenc.SubmitSlotAsync(write_slot, sample_pts, real_dur_100ns, want_idr);
                        const auto submit_done = std::chrono::steady_clock::now();
                        const double cap_ms =
                            std::chrono::duration<double, std::milli>(submit_done - src_acq_time).count();
                        {
                            std::lock_guard lock(stats_mutex);
                            stats.avg_capture_ms = stats.avg_capture_ms <= 0.0
                                                       ? cap_ms
                                                       : (stats.avg_capture_ms * 0.85 + cap_ms * 0.15);
                            if (!submitted) {
                                stats.encode_failed++;
                                stats.last_nvenc_status = nvenc.LastErrorStatus();
                                force_idr_burst.store(2);
                                idr_requested.store(true);
                            }
                        }
                        if (submitted) {
                            {
                                std::lock_guard lock(encode_mutex);
                                slot_in_use[write_slot] = true;
                                async_in_flight_queue.push_back(AsyncInFlightJob{
                                    write_slot, src_acq_time, submit_time, ts90, was_fresh, want_idr});
                            }
                            encode_cv.notify_one();
                            deferred_fresh_frame = false;
                            in_flight_full_last = false;
                            last_sample_pts = sample_pts;
                            last_encode_time = enc_start;
                            has_encoded_any = true;
                        }
                    }
                } else {
                    const std::size_t write_slot = has_converted_frame ? ((last_good_slot + 1) % kRingSize) : 0;
                    const bool conv_ok = denwave ? has_converted_frame
                                                 : convert_desktop_to_slot(write_slot, direct_src_tex.Get());
                    if (conv_ok) {
                        if (was_fresh && !urgent_idr) {
                            (void)pacer.TryConsume(acq_us);
                        }
                        const auto elapsed_us =
                            std::chrono::duration_cast<std::chrono::microseconds>(enc_start - src_acq_time).count();
                        const std::uint16_t tenth_ms =
                            static_cast<std::uint16_t>(std::clamp<long long>(elapsed_us / 100, 1, 500));
                        const auto sync_start = std::chrono::steady_clock::now();
                        const bool enc_ok =
                            EncodeAndEnqueueFrame(last_good_slot, sample_pts, real_dur_100ns, tenth_ms, ts90);
                        const double enc_ms =
                            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - sync_start)
                                .count();
                        {
                            std::lock_guard lock(stats_mutex);
                            stats.avg_encode_ms = stats.avg_encode_ms <= 0.0
                                                      ? enc_ms
                                                      : (stats.avg_encode_ms * 0.85 + enc_ms * 0.15);
                            if (!enc_ok) {
                                stats.encode_failed++;
                                stats.last_nvenc_status = nvenc.LastErrorStatus();
                                force_idr_burst.store(2);
                                idr_requested.store(true);
                            }
                        }
                        if (enc_ok) {
                            deferred_fresh_frame = false;
                            in_flight_full_last = false;
                            last_sample_pts = sample_pts;
                            last_encode_time = enc_start;
                            has_encoded_any = true;
                            if (!was_fresh) {
                                std::lock_guard lock(stats_mutex);
                                stats.duplicate_frames_encoded++;
                            }
                        }
                    }
                }
            }

            update_fps_window();
        }

        cleanup();
        return needs_reinit && !stop.load();
    }

    void RunCaptureSupervisor() {
        stream_start = std::chrono::steady_clock::now();
        last_sample_pts = 0;
        has_encoded_any = false;
        int consecutive_init_failures = 0;

        while (!stop.load()) {
            bool needs_reinit = false;
            std::thread session_worker([&] {
                needs_reinit = RunCaptureSession(consecutive_init_failures);
            });
            session_worker.join();
            if (!needs_reinit || stop.load()) {
                break;
            }
            const int sleep_ms = std::clamp(120 + consecutive_init_failures * 40, 120, 350);
            for (int slept = 0; slept < sleep_ms && !stop.load(); slept += 20) {
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            if (stop.load()) {
                break;
            }
            if (params.on_capture_recovery) {
                const std::string next_gdi = params.on_capture_recovery();
                params.target_gdi_device = next_gdi;
                log::Info("host", "Capture recovery target_gdi='{}'.", next_gdi);
            }
            force_idr_burst.store(3);
            idr_requested.store(true);
        }
    }
};

bool ShouldRecycleCaptureSession(const CaptureRecoveryCheck& c) {
    if (!c.set_desktop_ok || !c.factory_is_current || c.consecutive_dupl_failures >= 3) {
        return true;
    }
    switch (c.last_acquire_hr) {
    case 0x887A0001u: // DXGI_ERROR_INVALID_CALL
    case 0x887A0005u: // DXGI_ERROR_DEVICE_REMOVED
    case 0x887A0007u: // DXGI_ERROR_DEVICE_RESET
    case 0x887A0028u: // DXGI_ERROR_SESSION_DISCONNECTED
        return true;
    default:
        return false;
    }
}

VideoCapturePipeline::VideoCapturePipeline() = default;

VideoCapturePipeline::~VideoCapturePipeline() {
    Stop();
}

Status VideoCapturePipeline::ReservePort(std::uint16_t bind_port, std::string_view client_ip, bool probe_stun) {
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

    if (probe_stun) {
        if (auto stun = ProbeStunOnWinSocket(static_cast<std::uintptr_t>(s), 350); stun && stun->ok) {
            impl->external_ip = stun->mapped.ip_string;
            external_port_.store(stun->mapped.port);
        }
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
        if (params.always_show_cursor_if_no_mouse) {
            impl_->last_mouse_input_ms.store(NowSteadyMs(), std::memory_order_relaxed);
        }
        impl_->force_idr_burst.store(2);
        impl_->idr_requested.store(true);
        running_.store(true);
        impl_->sender_thread = std::thread(&Impl::RunSenderThread, impl_.get());
        impl_->capture_thread = std::thread(&Impl::RunCaptureSupervisor, impl_.get());
        return {};
    }

    const Status st = ReservePort(params.video_bind_port, params.client_ip);
    if (!st.ok) {
        return st;
    }
    impl_->params = params;
    if (params.always_show_cursor_if_no_mouse) {
        impl_->last_mouse_input_ms.store(NowSteadyMs(), std::memory_order_relaxed);
    }
    running_.store(true);
    impl_->sender_thread = std::thread(&Impl::RunSenderThread, impl_.get());
    impl_->capture_thread = std::thread(&Impl::RunCaptureSupervisor, impl_.get());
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
    external_port_.store(0);
}

std::string VideoCapturePipeline::ExternalIp() const {
    if (!impl_) {
        return {};
    }
    std::lock_guard lock(impl_->endpoint_mutex);
    return impl_->external_ip;
}

void VideoCapturePipeline::RequestIdr() {
    if (impl_) {
        impl_->idr_requested.store(true);
    }
}

void VideoCapturePipeline::NotifyMouseActivity() {
    if (impl_) {
        impl_->last_mouse_input_ms.store(NowSteadyMs(), std::memory_order_relaxed);
    }
}

void VideoCapturePipeline::SetCursorHidden(bool hidden) {
    if (!impl_) {
        return;
    }
    impl_->cursor_hidden.store(hidden, std::memory_order_relaxed);
    if (hidden) {
        impl_->last_mouse_input_ms.store(0, std::memory_order_relaxed);
    }
}

void VideoCapturePipeline::UpdateObservedInputCursor(const ObservedCursorSnapshot& obs) {
    if (impl_) {
        impl_->last_mouse_input_ms.store(NowSteadyMs(), std::memory_order_relaxed);
        std::lock_guard lock(impl_->observed_cursor_mu);
        impl_->observed_cursor = obs;
    }
}

bool CursorBgraHasVisiblePixels(std::span<const std::uint8_t> bgra) {
    for (std::size_t i = 3; i < bgra.size(); i += 4) {
        if (bgra[i] != 0) {
            return true;
        }
    }
    return false;
}

CursorVisibilityResult EvaluateHostCursorVisibility(const CursorVisibilityInput& in) {
    if (!in.on_output || in.hide_cursor) {
        return {};
    }

    if (in.foreground_fullscreen_or_clipped && !in.secure_or_nondefault_desktop) {
        // Inside an active fullscreen/clipped game, honor explicit hiding unless Win32/DXGI shows a cursor.
        if (in.ci_ok && !in.has_hcursor) {
            return {};
        }
        if (in.has_dxgi_pointer && !in.dxgi_pointer_visible && !in.win32_showing) {
            return {};
        }
        if ((in.has_dxgi_pointer && in.dxgi_pointer_visible) || in.win32_showing) {
            const bool use_dxgi =
                in.has_dxgi_pointer && in.dxgi_pointer_visible && in.dxgi_has_shape && in.dxgi_shape_has_opaque;
            return {true, use_dxgi, !in.has_hcursor};
        }
        return {};
    }

    // Desktop, windowed app, or UAC secure desktop: never let a prior game's hidden/suppressed cursor
    // hide the mouse permanently when Win32 shows it, UAC is up, or the guest moved the cursor.
    const bool desktop_fallback_show =
        in.win32_showing || in.secure_or_nondefault_desktop || in.has_recent_mouse_activity ||
        ((in.no_hw_mouse || in.win32_suppressed) && in.always_show_if_no_mouse);
    const bool dxgi_showing =
        in.has_dxgi_pointer && in.dxgi_pointer_visible && in.dxgi_shape_has_opaque &&
        (!in.ci_ok || in.has_hcursor || in.win32_suppressed);
    if (!desktop_fallback_show && !dxgi_showing) {
        return {};
    }

    const bool use_dxgi =
        in.has_dxgi_pointer && in.dxgi_pointer_visible && in.dxgi_has_shape && in.dxgi_shape_has_opaque;
    return {true, use_dxgi, !use_dxgi};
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
        const auto now = std::chrono::steady_clock::now();
        {
            std::lock_guard lock(impl_->endpoint_mutex);
            impl_->client_addr = ca;
            impl_->has_client_addr = true;
            impl_->punch_pending = true;
            impl_->punch_deadline = now + std::chrono::seconds(5);
            impl_->last_punch_sent = now;
        }
        if (impl_->udp_sock != INVALID_SOCKET) {
            static constexpr char kPunch[] = "EMUDEN_PUNCH_V1";
            sendto(impl_->udp_sock, kPunch, static_cast<int>(sizeof(kPunch) - 1), 0,
                   reinterpret_cast<const sockaddr*>(&ca), sizeof(ca));
        }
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
