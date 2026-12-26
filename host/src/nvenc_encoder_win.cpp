// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#ifdef _WIN32

#include "nvenc_encoder_win.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <format>
#include <mutex>
#include <vector>

#include "nvEncodeAPI.h"

#include "den/base/log.h"

namespace den::host {

namespace {

using PfnNvEncodeAPIGetMaxSupportedVersion = NVENCSTATUS(NVENCAPI*)(uint32_t*);
using PfnNvEncodeAPICreateInstance = NVENCSTATUS(NVENCAPI*)(NV_ENCODE_API_FUNCTION_LIST*);

bool GuidEquals(const GUID& a, const GUID& b) {
    return std::memcmp(&a, &b, sizeof(GUID)) == 0;
}

GUID CodecToNvGuid(streaming::Codec c) {
    switch (c) {
    case streaming::Codec::Av1:
        return NV_ENC_CODEC_AV1_GUID;
    case streaming::Codec::Hevc:
        return NV_ENC_CODEC_HEVC_GUID;
    case streaming::Codec::H264:
    case streaming::Codec::Auto:
    default:
        return NV_ENC_CODEC_H264_GUID;
    }
}

struct NvEncLibrary {
    HMODULE dll = nullptr;
    NV_ENCODE_API_FUNCTION_LIST fn{};

    ~NvEncLibrary() {
        if (dll) {
            FreeLibrary(dll);
            dll = nullptr;
        }
    }

    bool Load(std::string& out_err) {
        dll = LoadLibraryW(L"nvEncodeAPI64.dll");
        if (!dll) {
            out_err = "nvEncodeAPI64.dll not found";
            return false;
        }
        auto get_max_ver = reinterpret_cast<PfnNvEncodeAPIGetMaxSupportedVersion>(
            GetProcAddress(dll, "NvEncodeAPIGetMaxSupportedVersion"));
        auto create_inst = reinterpret_cast<PfnNvEncodeAPICreateInstance>(
            GetProcAddress(dll, "NvEncodeAPICreateInstance"));
        if (!get_max_ver || !create_inst) {
            out_err = "nvEncodeAPI64.dll missing entry points";
            return false;
        }
        uint32_t max_ver = 0;
        if (get_max_ver(&max_ver) != NV_ENC_SUCCESS) {
            out_err = "NvEncodeAPIGetMaxSupportedVersion failed";
            return false;
        }
        const uint32_t max_major = max_ver >> 4;
        const uint32_t max_minor = max_ver & 0xFu;
        if (max_major < NVENCAPI_MAJOR_VERSION ||
            (max_major == NVENCAPI_MAJOR_VERSION && max_minor < NVENCAPI_MINOR_VERSION)) {
            out_err = std::format("Driver NVENC {}.{} < required {}.{}", max_major, max_minor,
                                  NVENCAPI_MAJOR_VERSION, NVENCAPI_MINOR_VERSION);
            return false;
        }
        std::memset(&fn, 0, sizeof(fn));
        fn.version = NV_ENCODE_API_FUNCTION_LIST_VER;
        const NVENCSTATUS st = create_inst(&fn);
        if (st != NV_ENC_SUCCESS || !fn.nvEncOpenEncodeSessionEx) {
            out_err = std::format("NvEncodeAPICreateInstance failed ({})", static_cast<int>(st));
            return false;
        }
        return true;
    }
};

int QueryCap(const NV_ENCODE_API_FUNCTION_LIST& fn, void* enc, const GUID& codec_guid, NV_ENC_CAPS cap) {
    if (!fn.nvEncGetEncodeCaps) {
        return 0;
    }
    NV_ENC_CAPS_PARAM p{};
    p.version = NV_ENC_CAPS_PARAM_VER;
    p.capsToQuery = cap;
    int val = 0;
    if (fn.nvEncGetEncodeCaps(enc, codec_guid, &p, &val) != NV_ENC_SUCCESS) {
        return 0;
    }
    return val;
}

bool SupportsEncodeGuid(const NV_ENCODE_API_FUNCTION_LIST& fn, void* enc, const GUID& want) {
    uint32_t count = 0;
    if (fn.nvEncGetEncodeGUIDCount(enc, &count) != NV_ENC_SUCCESS || count == 0) {
        return false;
    }
    std::vector<GUID> guids(count);
    uint32_t got = 0;
    if (fn.nvEncGetEncodeGUIDs(enc, guids.data(), count, &got) != NV_ENC_SUCCESS) {
        return false;
    }
    for (uint32_t i = 0; i < got; ++i) {
        if (GuidEquals(guids[i], want)) {
            return true;
        }
    }
    return false;
}

std::vector<streaming::Codec> CodecCandidates(streaming::Codec requested) {
    if (requested == streaming::Codec::Auto) {
        return {streaming::Codec::Av1, streaming::Codec::Hevc, streaming::Codec::H264};
    }
    return {requested};
}

} // namespace

struct NvEncEncoder::Impl {
    NvEncLibrary lib;
    void* session = nullptr;
    std::mutex api_mutex;
    NV_ENC_INITIALIZE_PARAMS init_params{};
    NV_ENC_CONFIG enc_config{};
    std::vector<NV_ENC_REGISTERED_PTR> registered_ring;
    std::vector<NV_ENC_INPUT_PTR> mapped_ring;
    std::vector<NV_ENC_OUTPUT_PTR> bitstream_ring;
    std::vector<void*> completion_events;
    NV_ENC_BUFFER_FORMAT buffer_fmt = NV_ENC_BUFFER_FORMAT_NV12;
    NvEncConfig cfg{};
    streaming::Codec active_codec = streaming::Codec::H264;
    bool uses_10bit = false;
    bool async_mode = false;
    bool active = false;
    uint32_t frame_idx = 0;
    std::atomic<int> last_error_status{0};
    std::uint64_t error_log_count = 0;
    std::chrono::steady_clock::time_point last_error_log_time{};

    ~Impl() {
        Close();
    }

    void LogErrorLocked(const char* op, NVENCSTATUS st) {
        last_error_status.store(static_cast<int>(st), std::memory_order_relaxed);
        ++error_log_count;
        const auto now = std::chrono::steady_clock::now();
        if (error_log_count <= 5 ||
            now - last_error_log_time >= std::chrono::seconds(2)) {
            last_error_log_time = now;
            const char* err_str = (session && lib.fn.nvEncGetLastErrorString)
                                      ? lib.fn.nvEncGetLastErrorString(session)
                                      : nullptr;
            log::Warn("host", "NVENC {} failed (status={}: {}).", op, static_cast<int>(st),
                      err_str ? err_str : "");
        }
    }

    void Close() {
        std::lock_guard lock(api_mutex);
        if (session) {
            if (lib.fn.nvEncUnmapInputResource) {
                for (NV_ENC_INPUT_PTR& m : mapped_ring) {
                    if (m) {
                        lib.fn.nvEncUnmapInputResource(session, m);
                        m = nullptr;
                    }
                }
            }
            mapped_ring.clear();
            for (void*& h : completion_events) {
                if (h) {
                    if (lib.fn.nvEncUnregisterAsyncEvent) {
                        NV_ENC_EVENT_PARAMS ev{};
                        ev.version = NV_ENC_EVENT_PARAMS_VER;
                        ev.completionEvent = h;
                        lib.fn.nvEncUnregisterAsyncEvent(session, &ev);
                    }
                    CloseHandle(static_cast<HANDLE>(h));
                    h = nullptr;
                }
            }
            completion_events.clear();
            if (lib.fn.nvEncDestroyBitstreamBuffer) {
                for (NV_ENC_OUTPUT_PTR& bs : bitstream_ring) {
                    if (bs) {
                        lib.fn.nvEncDestroyBitstreamBuffer(session, bs);
                        bs = nullptr;
                    }
                }
            }
            bitstream_ring.clear();
            if (lib.fn.nvEncUnregisterResource) {
                for (NV_ENC_REGISTERED_PTR reg : registered_ring) {
                    if (reg) {
                        lib.fn.nvEncUnregisterResource(session, reg);
                    }
                }
            }
            registered_ring.clear();
            if (lib.fn.nvEncDestroyEncoder) {
                lib.fn.nvEncDestroyEncoder(session);
            }
            session = nullptr;
        }
        async_mode = false;
        active = false;
    }

    void ApplyBitrateToConfig(int kbps) {
        const uint32_t avg_bps = static_cast<uint32_t>(std::clamp(kbps, 1000, 250000)) * 1000u;
        const uint32_t max_bps = static_cast<uint32_t>(static_cast<double>(avg_bps) * 1.35);
        const uint64_t vbv_bits =
            (static_cast<uint64_t>(avg_bps) * 12ULL) / static_cast<uint64_t>(std::max(30, cfg.fps));
        const uint32_t clamped_vbv = std::clamp<uint32_t>(
            static_cast<uint32_t>(vbv_bits), 4u * 1024u * 1024u, 24u * 1024u * 1024u);

        enc_config.rcParams.rateControlMode = NV_ENC_PARAMS_RC_VBR;
        enc_config.rcParams.averageBitRate = avg_bps;
        enc_config.rcParams.maxBitRate = max_bps;
        enc_config.rcParams.vbvBufferSize = clamped_vbv;
        enc_config.rcParams.vbvInitialDelay = clamped_vbv;
    }
};

NvEncEncoder::NvEncEncoder() = default;
NvEncEncoder::~NvEncEncoder() = default;

bool NvEncEncoder::Probe10BitSupport(ID3D11Device* device, streaming::Codec requested_codec) {
    if (!device || requested_codec == streaming::Codec::H264 || requested_codec == streaming::Codec::DenWave) {
        return false;
    }
    NvEncLibrary lib;
    std::string err;
    if (!lib.Load(err)) {
        return false;
    }
    NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS open_p{};
    open_p.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
    open_p.deviceType = NV_ENC_DEVICE_TYPE_DIRECTX;
    open_p.device = device;
    open_p.apiVersion = NVENCAPI_VERSION;
    void* sess = nullptr;
    if (lib.fn.nvEncOpenEncodeSessionEx(&open_p, &sess) != NV_ENC_SUCCESS || !sess) {
        return false;
    }
    bool supported = false;
    for (const streaming::Codec c : CodecCandidates(requested_codec)) {
        if (c == streaming::Codec::H264) {
            continue;
        }
        const GUID g = CodecToNvGuid(c);
        if (SupportsEncodeGuid(lib.fn, sess, g)) {
            supported = QueryCap(lib.fn, sess, g, NV_ENC_CAPS_SUPPORT_10BIT_ENCODE) != 0;
            break;
        }
    }
    lib.fn.nvEncDestroyEncoder(sess);
    return supported;
}

Status NvEncEncoder::Init(ID3D11Device* device,
                          const NvEncConfig& cfg,
                          bool input_is_10bit,
                          std::span<ID3D11Texture2D* const> input_ring) {
    Shutdown();
    if (!device || input_ring.empty()) {
        return Status::Fail("NVENC requires a valid D3D11 device and texture ring.");
    }

    auto impl = std::make_unique<Impl>();
    impl->cfg = cfg;
    std::string load_err;
    if (!impl->lib.Load(load_err)) {
        return Status::Fail(load_err);
    }

    NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS open_p{};
    open_p.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
    open_p.deviceType = NV_ENC_DEVICE_TYPE_DIRECTX;
    open_p.device = device;
    open_p.apiVersion = NVENCAPI_VERSION;
    const NVENCSTATUS open_st = impl->lib.fn.nvEncOpenEncodeSessionEx(&open_p, &impl->session);
    if (open_st != NV_ENC_SUCCESS || !impl->session) {
        return Status::Fail(std::format("nvEncOpenEncodeSessionEx failed ({})", static_cast<int>(open_st)));
    }

    bool found_codec = false;
    GUID encode_guid{};
    for (const streaming::Codec c : CodecCandidates(cfg.codec)) {
        const GUID g = CodecToNvGuid(c);
        if (SupportsEncodeGuid(impl->lib.fn, impl->session, g)) {
            impl->active_codec = c;
            encode_guid = g;
            found_codec = true;
            break;
        }
    }
    if (!found_codec) {
        return Status::Fail("Requested codec is not supported by NVENC on this GPU.");
    }

    const bool cap_10bit =
        (impl->active_codec == streaming::Codec::Av1 || impl->active_codec == streaming::Codec::Hevc) &&
        QueryCap(impl->lib.fn, impl->session, encode_guid, NV_ENC_CAPS_SUPPORT_10BIT_ENCODE) != 0;
    const bool use_10bit = cfg.allow_10bit && cap_10bit && input_is_10bit;
    if (input_is_10bit && !use_10bit) {
        return Status::Fail("D3D11 ring is P010 but selected NVENC codec does not accept 10-bit input.");
    }
    impl->uses_10bit = use_10bit;
    impl->buffer_fmt = use_10bit ? NV_ENC_BUFFER_FORMAT_YUV420_10BIT : NV_ENC_BUFFER_FORMAT_NV12;

    const bool cap_temp_aq =
        QueryCap(impl->lib.fn, impl->session, encode_guid, NV_ENC_CAPS_SUPPORT_TEMPORAL_AQ) != 0;
    const bool cap_ir =
        QueryCap(impl->lib.fn, impl->session, encode_guid, NV_ENC_CAPS_SUPPORT_INTRA_REFRESH) != 0;
    const bool cap_async =
        QueryCap(impl->lib.fn, impl->session, encode_guid, NV_ENC_CAPS_ASYNC_ENCODE_SUPPORT) != 0 &&
        impl->lib.fn.nvEncRegisterAsyncEvent != nullptr &&
        impl->lib.fn.nvEncUnregisterAsyncEvent != nullptr;

    // P2 single-pass ULL without Spatial AQ or Intra-Refresh minimizes per-frame latency at 120 fps.
    const bool high_fps = (cfg.fps >= 120);
    const GUID preset_guid = high_fps ? NV_ENC_PRESET_P2_GUID : NV_ENC_PRESET_P5_GUID;
    const bool want_multipass = !high_fps;
    const bool want_temp_aq = !high_fps && cap_temp_aq;
    const bool want_ir = !high_fps && cap_ir;
    const NV_ENC_TUNING_INFO tuning = NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY;

    auto configure_and_init = [&](bool try_multipass, bool try_temp_aq, bool try_ir,
                                  bool try_async) -> NVENCSTATUS {
        NV_ENC_PRESET_CONFIG preset_cfg{};
        preset_cfg.version = NV_ENC_PRESET_CONFIG_VER;
        preset_cfg.presetCfg.version = NV_ENC_CONFIG_VER;
        const NVENCSTATUS p_st = impl->lib.fn.nvEncGetEncodePresetConfigEx(
            impl->session, encode_guid, preset_guid, tuning, &preset_cfg);
        if (p_st != NV_ENC_SUCCESS) {
            return p_st;
        }

        impl->enc_config = preset_cfg.presetCfg;
        impl->enc_config.version = NV_ENC_CONFIG_VER;
        impl->enc_config.gopLength = NVENC_INFINITE_GOPLENGTH;
        impl->enc_config.frameIntervalP = 1; // IPPP (0 B-frames)

        impl->ApplyBitrateToConfig(cfg.bitrate_kbps);
        impl->enc_config.rcParams.multiPass =
            try_multipass ? NV_ENC_TWO_PASS_QUARTER_RESOLUTION : NV_ENC_MULTI_PASS_DISABLED;
        impl->enc_config.rcParams.enableAQ = high_fps ? 0 : 1;
        impl->enc_config.rcParams.aqStrength = high_fps ? 0 : 8;
        impl->enc_config.rcParams.enableTemporalAQ = try_temp_aq ? 1 : 0;
        impl->enc_config.rcParams.enableLookahead = 0;
        impl->enc_config.rcParams.zeroReorderDelay = 1;
        impl->enc_config.rcParams.lowDelayKeyFrameScale = 2;

        const uint32_t ir_period = static_cast<uint32_t>(std::max(30, cfg.fps)) * 5u;
        const uint32_t ir_cnt = static_cast<uint32_t>(std::clamp(cfg.fps / 2, 15, 60));

        if (impl->active_codec == streaming::Codec::Av1) {
            impl->enc_config.profileGUID = NV_ENC_AV1_PROFILE_MAIN_GUID;
            auto& av1 = impl->enc_config.encodeCodecConfig.av1Config;
            av1.outputAnnexBFormat = 0;
            av1.chromaFormatIDC = 1;
            av1.inputBitDepth = use_10bit ? NV_ENC_BIT_DEPTH_10 : NV_ENC_BIT_DEPTH_8;
            av1.outputBitDepth = use_10bit ? NV_ENC_BIT_DEPTH_10 : NV_ENC_BIT_DEPTH_8;
            av1.idrPeriod = NVENC_INFINITE_GOPLENGTH;
            av1.repeatSeqHdr = 1;
            av1.enableIntraRefresh = try_ir ? 1 : 0;
            av1.intraRefreshPeriod = try_ir ? ir_period : 0;
            av1.intraRefreshCnt = try_ir ? ir_cnt : 0;
            av1.colorPrimaries =
                cfg.hdr ? NV_ENC_VUI_COLOR_PRIMARIES_BT2020 : NV_ENC_VUI_COLOR_PRIMARIES_BT709;
            av1.transferCharacteristics = cfg.hdr ? NV_ENC_VUI_TRANSFER_CHARACTERISTIC_SMPTE2084
                                                  : NV_ENC_VUI_TRANSFER_CHARACTERISTIC_BT709;
            av1.matrixCoefficients =
                cfg.hdr ? NV_ENC_VUI_MATRIX_COEFFS_BT2020_NCL : NV_ENC_VUI_MATRIX_COEFFS_BT709;
            av1.colorRange = cfg.hdr ? 0u : 1u; // Full range for SDR BT.709
        } else if (impl->active_codec == streaming::Codec::Hevc) {
            impl->enc_config.profileGUID =
                use_10bit ? NV_ENC_HEVC_PROFILE_MAIN10_GUID : NV_ENC_HEVC_PROFILE_MAIN_GUID;
            auto& hevc = impl->enc_config.encodeCodecConfig.hevcConfig;
            hevc.chromaFormatIDC = 1;
            hevc.inputBitDepth = use_10bit ? NV_ENC_BIT_DEPTH_10 : NV_ENC_BIT_DEPTH_8;
            hevc.outputBitDepth = use_10bit ? NV_ENC_BIT_DEPTH_10 : NV_ENC_BIT_DEPTH_8;
            hevc.idrPeriod = NVENC_INFINITE_GOPLENGTH;
            hevc.repeatSPSPPS = 1;
            hevc.enableIntraRefresh = try_ir ? 1 : 0;
            hevc.intraRefreshPeriod = try_ir ? ir_period : 0;
            hevc.intraRefreshCnt = try_ir ? ir_cnt : 0;
            hevc.hevcVUIParameters.videoSignalTypePresentFlag = 1;
            hevc.hevcVUIParameters.videoFormat = NV_ENC_VUI_VIDEO_FORMAT_UNSPECIFIED;
            hevc.hevcVUIParameters.videoFullRangeFlag = cfg.hdr ? 0u : 1u;
            hevc.hevcVUIParameters.colourDescriptionPresentFlag = 1;
            hevc.hevcVUIParameters.colourPrimaries =
                cfg.hdr ? NV_ENC_VUI_COLOR_PRIMARIES_BT2020 : NV_ENC_VUI_COLOR_PRIMARIES_BT709;
            hevc.hevcVUIParameters.transferCharacteristics =
                cfg.hdr ? NV_ENC_VUI_TRANSFER_CHARACTERISTIC_SMPTE2084
                        : NV_ENC_VUI_TRANSFER_CHARACTERISTIC_BT709;
            hevc.hevcVUIParameters.colourMatrix =
                cfg.hdr ? NV_ENC_VUI_MATRIX_COEFFS_BT2020_NCL : NV_ENC_VUI_MATRIX_COEFFS_BT709;
        } else {
            impl->enc_config.profileGUID = NV_ENC_H264_PROFILE_HIGH_GUID;
            auto& h264 = impl->enc_config.encodeCodecConfig.h264Config;
            h264.chromaFormatIDC = 1;
            h264.idrPeriod = NVENC_INFINITE_GOPLENGTH;
            h264.repeatSPSPPS = 1;
            h264.enableIntraRefresh = try_ir ? 1 : 0;
            h264.intraRefreshPeriod = try_ir ? ir_period : 0;
            h264.intraRefreshCnt = try_ir ? ir_cnt : 0;
            h264.h264VUIParameters.videoSignalTypePresentFlag = 1;
            h264.h264VUIParameters.videoFormat = NV_ENC_VUI_VIDEO_FORMAT_UNSPECIFIED;
            h264.h264VUIParameters.videoFullRangeFlag = 1;
            h264.h264VUIParameters.colourDescriptionPresentFlag = 1;
            h264.h264VUIParameters.colourPrimaries = NV_ENC_VUI_COLOR_PRIMARIES_BT709;
            h264.h264VUIParameters.transferCharacteristics = NV_ENC_VUI_TRANSFER_CHARACTERISTIC_BT709;
            h264.h264VUIParameters.colourMatrix = NV_ENC_VUI_MATRIX_COEFFS_BT709;
        }

        std::memset(&impl->init_params, 0, sizeof(impl->init_params));
        impl->init_params.version = NV_ENC_INITIALIZE_PARAMS_VER;
        impl->init_params.encodeGUID = encode_guid;
        impl->init_params.presetGUID = preset_guid;
        impl->init_params.tuningInfo = tuning;
        impl->init_params.encodeWidth = static_cast<uint32_t>(cfg.width);
        impl->init_params.encodeHeight = static_cast<uint32_t>(cfg.height);
        impl->init_params.darWidth = static_cast<uint32_t>(cfg.width);
        impl->init_params.darHeight = static_cast<uint32_t>(cfg.height);
        impl->init_params.frameRateNum = static_cast<uint32_t>(std::max(30, cfg.fps));
        impl->init_params.frameRateDen = 1;
        impl->init_params.enableEncodeAsync = try_async ? 1u : 0u;
        impl->init_params.enablePTD = 1;
        impl->init_params.encodeConfig = &impl->enc_config;

        return impl->lib.fn.nvEncInitializeEncoder(impl->session, &impl->init_params);
    };

    bool used_async = cap_async;
    NVENCSTATUS init_st = configure_and_init(want_multipass, want_temp_aq, want_ir, used_async);
    if (init_st != NV_ENC_SUCCESS && used_async) {
        used_async = false;
        init_st = configure_and_init(want_multipass, want_temp_aq, want_ir, false);
    }
    if (init_st != NV_ENC_SUCCESS && want_temp_aq) {
        init_st = configure_and_init(want_multipass, false, want_ir, used_async);
    }
    if (init_st != NV_ENC_SUCCESS && want_ir) {
        init_st = configure_and_init(want_multipass, false, false, used_async);
    }
    if (init_st != NV_ENC_SUCCESS && want_multipass) {
        init_st = configure_and_init(false, false, false, used_async);
    }
    if (init_st != NV_ENC_SUCCESS) {
        const char* last_err = impl->lib.fn.nvEncGetLastErrorString
                                   ? impl->lib.fn.nvEncGetLastErrorString(impl->session)
                                   : nullptr;
        return Status::Fail(std::format("nvEncInitializeEncoder failed ({}: {})",
                                        static_cast<int>(init_st), last_err ? last_err : ""));
    }
    impl->async_mode = used_async;

    impl->bitstream_ring.resize(input_ring.size(), nullptr);
    impl->mapped_ring.resize(input_ring.size(), nullptr);
    for (std::size_t i = 0; i < input_ring.size(); ++i) {
        NV_ENC_CREATE_BITSTREAM_BUFFER bs_p{};
        bs_p.version = NV_ENC_CREATE_BITSTREAM_BUFFER_VER;
        const NVENCSTATUS bs_st = impl->lib.fn.nvEncCreateBitstreamBuffer(impl->session, &bs_p);
        if (bs_st != NV_ENC_SUCCESS || !bs_p.bitstreamBuffer) {
            return Status::Fail(
                std::format("nvEncCreateBitstreamBuffer[{}] failed ({})", i, static_cast<int>(bs_st)));
        }
        impl->bitstream_ring[i] = bs_p.bitstreamBuffer;
    }

    if (impl->async_mode) {
        impl->completion_events.reserve(input_ring.size());
        for (std::size_t i = 0; i < input_ring.size(); ++i) {
            HANDLE ev_handle = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (!ev_handle) {
                return Status::Fail(std::format("CreateEventW[{}] failed ({})", i, GetLastError()));
            }
            NV_ENC_EVENT_PARAMS ev_p{};
            ev_p.version = NV_ENC_EVENT_PARAMS_VER;
            ev_p.completionEvent = ev_handle;
            const NVENCSTATUS reg_st = impl->lib.fn.nvEncRegisterAsyncEvent(impl->session, &ev_p);
            if (reg_st != NV_ENC_SUCCESS) {
                CloseHandle(ev_handle);
                return Status::Fail(
                    std::format("nvEncRegisterAsyncEvent[{}] failed ({})", i, static_cast<int>(reg_st)));
            }
            impl->completion_events.push_back(ev_handle);
        }
    }

    impl->registered_ring.resize(input_ring.size(), nullptr);
    for (std::size_t i = 0; i < input_ring.size(); ++i) {
        if (!input_ring[i]) {
            return Status::Fail("Null D3D11 texture in NVENC input ring.");
        }
        NV_ENC_REGISTER_RESOURCE rr{};
        rr.version = NV_ENC_REGISTER_RESOURCE_VER;
        rr.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_DIRECTX;
        rr.width = static_cast<uint32_t>(cfg.width);
        rr.height = static_cast<uint32_t>(cfg.height);
        rr.pitch = 0;
        rr.subResourceIndex = 0;
        rr.resourceToRegister = input_ring[i];
        rr.bufferFormat = impl->buffer_fmt;
        rr.bufferUsage = NV_ENC_INPUT_IMAGE;
        const NVENCSTATUS rr_st = impl->lib.fn.nvEncRegisterResource(impl->session, &rr);
        if (rr_st != NV_ENC_SUCCESS || !rr.registeredResource) {
            return Status::Fail(std::format("nvEncRegisterResource[{}] failed ({})", i, static_cast<int>(rr_st)));
        }
        impl->registered_ring[i] = rr.registeredResource;
    }

    impl->active = true;
    impl_ = std::move(impl);
    const unsigned aq = impl_->enc_config.rcParams.enableAQ;
    const unsigned taq = impl_->enc_config.rcParams.enableTemporalAQ;
    const unsigned ir = impl_->active_codec == streaming::Codec::Av1
                            ? static_cast<unsigned>(impl_->enc_config.encodeCodecConfig.av1Config.enableIntraRefresh)
                            : (impl_->active_codec == streaming::Codec::Hevc
                                   ? static_cast<unsigned>(impl_->enc_config.encodeCodecConfig.hevcConfig.enableIntraRefresh)
                                   : static_cast<unsigned>(impl_->enc_config.encodeCodecConfig.h264Config.enableIntraRefresh));
    log::Info("host", "Direct NVENC initialized ({}, {}x{}@{}, {} kbps, AQ={}, TempAQ={}, IR={}, async={}).",
              BackendLabel(), cfg.width, cfg.height, cfg.fps, cfg.bitrate_kbps, aq, taq, ir,
              impl_->async_mode ? 1 : 0);
    return {};
}

bool NvEncEncoder::SubmitSlotAsync(std::size_t slot,
                                   std::uint64_t timestamp_100ns,
                                   std::uint64_t duration_100ns,
                                   bool force_idr) {
    if (!impl_ || !impl_->active || !impl_->async_mode) {
        return false;
    }
    std::lock_guard lock(impl_->api_mutex);
    if (slot >= impl_->registered_ring.size() || slot >= impl_->bitstream_ring.size() ||
        slot >= impl_->completion_events.size() || slot >= impl_->mapped_ring.size()) {
        return false;
    }
    if (impl_->mapped_ring[slot]) {
        impl_->lib.fn.nvEncUnmapInputResource(impl_->session, impl_->mapped_ring[slot]);
        impl_->mapped_ring[slot] = nullptr;
    }

    NV_ENC_MAP_INPUT_RESOURCE mr{};
    mr.version = NV_ENC_MAP_INPUT_RESOURCE_VER;
    mr.registeredResource = impl_->registered_ring[slot];
    const NVENCSTATUS map_st = impl_->lib.fn.nvEncMapInputResource(impl_->session, &mr);
    if (map_st != NV_ENC_SUCCESS || !mr.mappedResource) {
        impl_->LogErrorLocked("nvEncMapInputResource(async)", map_st);
        return false;
    }
    impl_->mapped_ring[slot] = mr.mappedResource;

    ResetEvent(static_cast<HANDLE>(impl_->completion_events[slot]));

    NV_ENC_PIC_PARAMS pic{};
    pic.version = NV_ENC_PIC_PARAMS_VER;
    pic.inputWidth = static_cast<uint32_t>(impl_->cfg.width);
    pic.inputHeight = static_cast<uint32_t>(impl_->cfg.height);
    pic.inputPitch = 0; // Derived from D3D11 surface by NVENC
    pic.inputBuffer = mr.mappedResource;
    pic.outputBitstream = impl_->bitstream_ring[slot];
    pic.completionEvent = impl_->completion_events[slot];
    pic.bufferFmt = mr.mappedBufferFmt;
    pic.pictureStruct = NV_ENC_PIC_STRUCT_FRAME;
    pic.frameIdx = impl_->frame_idx++;
    pic.inputTimeStamp = timestamp_100ns;
    pic.inputDuration = duration_100ns;
    if (force_idr) {
        pic.encodePicFlags = NV_ENC_PIC_FLAG_FORCEIDR | NV_ENC_PIC_FLAG_OUTPUT_SPSPPS;
    }

    const NVENCSTATUS enc_st = impl_->lib.fn.nvEncEncodePicture(impl_->session, &pic);
    if (enc_st != NV_ENC_SUCCESS) {
        impl_->LogErrorLocked("nvEncEncodePicture(async)", enc_st);
        impl_->lib.fn.nvEncUnmapInputResource(impl_->session, mr.mappedResource);
        impl_->mapped_ring[slot] = nullptr;
        return false;
    }
    return true;
}

bool NvEncEncoder::WaitAndReadSlotAsync(std::size_t slot,
                                        bool force_idr_hint,
                                        std::uint32_t timeout_ms,
                                        std::vector<std::uint8_t>& out_bitstream,
                                        bool& out_is_idr,
                                        bool* out_timed_out) {
    out_bitstream.clear();
    out_is_idr = false;
    if (out_timed_out) {
        *out_timed_out = false;
    }
    if (!impl_ || !impl_->active || !impl_->async_mode || slot >= impl_->completion_events.size() ||
        slot >= impl_->bitstream_ring.size() || slot >= impl_->mapped_ring.size()) {
        return false;
    }

    HANDLE ev = static_cast<HANDLE>(impl_->completion_events[slot]);
    const DWORD wr = WaitForSingleObject(ev, timeout_ms);

    std::lock_guard lock(impl_->api_mutex);
    if (wr != WAIT_OBJECT_0) {
        if (out_timed_out) {
            *out_timed_out = (wr == WAIT_TIMEOUT);
        }
        impl_->LogErrorLocked(wr == WAIT_TIMEOUT ? "WaitForSingleObject(timeout)" : "WaitForSingleObject",
                              NV_ENC_ERR_GENERIC);
        // Do not unmap mapped_ring[slot] while the async encode may still be in flight on the GPU;
        // destroying the encoder session during recycle releases it safely.
        return false;
    }

    bool ok = false;
    NV_ENC_LOCK_BITSTREAM lb{};
    lb.version = NV_ENC_LOCK_BITSTREAM_VER;
    lb.outputBitstream = impl_->bitstream_ring[slot];
    const NVENCSTATUS lb_st = impl_->lib.fn.nvEncLockBitstream(impl_->session, &lb);
    if (lb_st == NV_ENC_SUCCESS) {
        if (lb.bitstreamBufferPtr && lb.bitstreamSizeInBytes > 0) {
            const auto* bytes = static_cast<const std::uint8_t*>(lb.bitstreamBufferPtr);
            out_bitstream.assign(bytes, bytes + lb.bitstreamSizeInBytes);
            out_is_idr = force_idr_hint || (lb.pictureType == NV_ENC_PIC_TYPE_IDR) ||
                         (lb.pictureType == NV_ENC_PIC_TYPE_I);
            ok = true;
        }
        impl_->lib.fn.nvEncUnlockBitstream(impl_->session, impl_->bitstream_ring[slot]);
    } else {
        impl_->LogErrorLocked("nvEncLockBitstream(async)", lb_st);
    }

    if (impl_->mapped_ring[slot]) {
        impl_->lib.fn.nvEncUnmapInputResource(impl_->session, impl_->mapped_ring[slot]);
        impl_->mapped_ring[slot] = nullptr;
    }
    return ok;
}

bool NvEncEncoder::EncodeSlot(std::size_t slot,
                              std::uint64_t timestamp_100ns,
                              std::uint64_t duration_100ns,
                              bool force_idr,
                              std::vector<std::uint8_t>& out_bitstream,
                              bool& out_is_idr) {
    out_bitstream.clear();
    out_is_idr = false;
    if (!impl_ || !impl_->active || slot >= impl_->registered_ring.size()) {
        return false;
    }
    if (impl_->async_mode) {
        if (!SubmitSlotAsync(slot, timestamp_100ns, duration_100ns, force_idr)) {
            return false;
        }
        return WaitAndReadSlotAsync(slot, force_idr, 500, out_bitstream, out_is_idr);
    }

    std::lock_guard lock(impl_->api_mutex);
    NV_ENC_MAP_INPUT_RESOURCE mr{};
    mr.version = NV_ENC_MAP_INPUT_RESOURCE_VER;
    mr.registeredResource = impl_->registered_ring[slot];
    const NVENCSTATUS map_st = impl_->lib.fn.nvEncMapInputResource(impl_->session, &mr);
    if (map_st != NV_ENC_SUCCESS || !mr.mappedResource) {
        impl_->LogErrorLocked("nvEncMapInputResource", map_st);
        return false;
    }

    NV_ENC_PIC_PARAMS pic{};
    pic.version = NV_ENC_PIC_PARAMS_VER;
    pic.inputWidth = static_cast<uint32_t>(impl_->cfg.width);
    pic.inputHeight = static_cast<uint32_t>(impl_->cfg.height);
    pic.inputPitch = 0; // Derived from D3D11 surface by NVENC
    pic.inputBuffer = mr.mappedResource;
    pic.outputBitstream = impl_->bitstream_ring[slot];
    pic.bufferFmt = mr.mappedBufferFmt;
    pic.pictureStruct = NV_ENC_PIC_STRUCT_FRAME;
    pic.frameIdx = impl_->frame_idx++;
    pic.inputTimeStamp = timestamp_100ns;
    pic.inputDuration = duration_100ns;
    if (force_idr) {
        pic.encodePicFlags = NV_ENC_PIC_FLAG_FORCEIDR | NV_ENC_PIC_FLAG_OUTPUT_SPSPPS;
    }

    const NVENCSTATUS enc_st = impl_->lib.fn.nvEncEncodePicture(impl_->session, &pic);
    bool ok = false;
    if (enc_st == NV_ENC_SUCCESS) {
        NV_ENC_LOCK_BITSTREAM lb{};
        lb.version = NV_ENC_LOCK_BITSTREAM_VER;
        lb.outputBitstream = impl_->bitstream_ring[slot];
        const NVENCSTATUS lb_st = impl_->lib.fn.nvEncLockBitstream(impl_->session, &lb);
        if (lb_st == NV_ENC_SUCCESS) {
            if (lb.bitstreamBufferPtr && lb.bitstreamSizeInBytes > 0) {
                const auto* bytes = static_cast<const std::uint8_t*>(lb.bitstreamBufferPtr);
                out_bitstream.assign(bytes, bytes + lb.bitstreamSizeInBytes);
                out_is_idr = force_idr || (lb.pictureType == NV_ENC_PIC_TYPE_IDR) ||
                             (lb.pictureType == NV_ENC_PIC_TYPE_I);
                ok = true;
            }
            impl_->lib.fn.nvEncUnlockBitstream(impl_->session, impl_->bitstream_ring[slot]);
        } else {
            impl_->LogErrorLocked("nvEncLockBitstream", lb_st);
        }
    } else {
        impl_->LogErrorLocked("nvEncEncodePicture", enc_st);
    }
    impl_->lib.fn.nvEncUnmapInputResource(impl_->session, mr.mappedResource);
    return ok;
}

bool NvEncEncoder::SetBitrateKbps(int kbps) {
    if (!impl_ || !impl_->active || !impl_->lib.fn.nvEncReconfigureEncoder) {
        return false;
    }
    std::lock_guard lock(impl_->api_mutex);
    impl_->cfg.bitrate_kbps = std::clamp(kbps, 1000, 250000);
    impl_->ApplyBitrateToConfig(impl_->cfg.bitrate_kbps);
    NV_ENC_RECONFIGURE_PARAMS rec{};
    rec.version = NV_ENC_RECONFIGURE_PARAMS_VER;
    rec.reInitEncodeParams = impl_->init_params;
    rec.reInitEncodeParams.encodeConfig = &impl_->enc_config;
    const NVENCSTATUS st = impl_->lib.fn.nvEncReconfigureEncoder(impl_->session, &rec);
    if (st != NV_ENC_SUCCESS) {
        impl_->LogErrorLocked("nvEncReconfigureEncoder", st);
        return false;
    }
    return true;
}

void NvEncEncoder::Shutdown() {
    impl_.reset();
}

bool NvEncEncoder::Active() const {
    return impl_ && impl_->active;
}

bool NvEncEncoder::AsyncEnabled() const {
    return impl_ && impl_->active && impl_->async_mode;
}

int NvEncEncoder::LastErrorStatus() const {
    return impl_ ? impl_->last_error_status.load(std::memory_order_relaxed) : 0;
}

bool NvEncEncoder::Uses10Bit() const {
    return impl_ && impl_->uses_10bit;
}

streaming::Codec NvEncEncoder::ActiveCodec() const {
    return impl_ ? impl_->active_codec : streaming::Codec::H264;
}

std::string NvEncEncoder::BackendLabel() const {
    if (!impl_) {
        return {};
    }
    return streaming::ToString(impl_->active_codec) + (impl_->uses_10bit ? "-nvenc-10b" : "-nvenc");
}

} // namespace den::host

#endif // _WIN32
