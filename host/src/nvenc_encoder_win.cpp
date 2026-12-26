// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#ifdef _WIN32

#include "nvenc_encoder_win.h"

#include <windows.h>

#include <algorithm>
#include <cstring>
#include <format>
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
    NV_ENC_INITIALIZE_PARAMS init_params{};
    NV_ENC_CONFIG enc_config{};
    std::vector<NV_ENC_REGISTERED_PTR> registered_ring;
    NV_ENC_OUTPUT_PTR bitstream_buf = nullptr;
    NV_ENC_BUFFER_FORMAT buffer_fmt = NV_ENC_BUFFER_FORMAT_NV12;
    NvEncConfig cfg{};
    streaming::Codec active_codec = streaming::Codec::H264;
    bool uses_10bit = false;
    bool active = false;
    uint32_t frame_idx = 0;

    ~Impl() {
        Close();
    }

    void Close() {
        if (session) {
            if (bitstream_buf && lib.fn.nvEncDestroyBitstreamBuffer) {
                lib.fn.nvEncDestroyBitstreamBuffer(session, bitstream_buf);
                bitstream_buf = nullptr;
            }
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

    // P3 single-pass ULL keeps 1080p120 encode time minimal on NVENC; P5 adds precision below 120 fps.
    const bool high_fps = (cfg.fps >= 120);
    const GUID preset_guid = high_fps ? NV_ENC_PRESET_P3_GUID : NV_ENC_PRESET_P5_GUID;
    const bool want_multipass = !high_fps;
    const bool want_temp_aq = !high_fps && cap_temp_aq;
    const NV_ENC_TUNING_INFO tuning = NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY;

    auto configure_and_init = [&](bool try_multipass, bool try_temp_aq, bool try_ir) -> NVENCSTATUS {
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
        impl->enc_config.rcParams.enableAQ = 1;
        impl->enc_config.rcParams.aqStrength = 8;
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
        impl->init_params.enableEncodeAsync = 0;
        impl->init_params.enablePTD = 1;
        impl->init_params.encodeConfig = &impl->enc_config;

        return impl->lib.fn.nvEncInitializeEncoder(impl->session, &impl->init_params);
    };

    NVENCSTATUS init_st = configure_and_init(want_multipass, want_temp_aq, cap_ir);
    if (init_st != NV_ENC_SUCCESS && want_temp_aq) {
        init_st = configure_and_init(want_multipass, false, cap_ir);
    }
    if (init_st != NV_ENC_SUCCESS && cap_ir) {
        init_st = configure_and_init(want_multipass, false, false);
    }
    if (init_st != NV_ENC_SUCCESS && want_multipass) {
        init_st = configure_and_init(false, false, false);
    }
    if (init_st != NV_ENC_SUCCESS) {
        const char* last_err = impl->lib.fn.nvEncGetLastErrorString
                                   ? impl->lib.fn.nvEncGetLastErrorString(impl->session)
                                   : nullptr;
        return Status::Fail(std::format("nvEncInitializeEncoder failed ({}: {})",
                                        static_cast<int>(init_st), last_err ? last_err : ""));
    }

    NV_ENC_CREATE_BITSTREAM_BUFFER bs_p{};
    bs_p.version = NV_ENC_CREATE_BITSTREAM_BUFFER_VER;
    const NVENCSTATUS bs_st = impl->lib.fn.nvEncCreateBitstreamBuffer(impl->session, &bs_p);
    if (bs_st != NV_ENC_SUCCESS || !bs_p.bitstreamBuffer) {
        return Status::Fail(std::format("nvEncCreateBitstreamBuffer failed ({})", static_cast<int>(bs_st)));
    }
    impl->bitstream_buf = bs_p.bitstreamBuffer;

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
    log::Info("host", "Direct NVENC initialized ({}, {}x{}@{}, {} kbps, AQ={}, TempAQ={}, IR={}).",
              BackendLabel(), cfg.width, cfg.height, cfg.fps, cfg.bitrate_kbps, aq, taq, ir);
    return {};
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

    NV_ENC_MAP_INPUT_RESOURCE mr{};
    mr.version = NV_ENC_MAP_INPUT_RESOURCE_VER;
    mr.registeredResource = impl_->registered_ring[slot];
    if (impl_->lib.fn.nvEncMapInputResource(impl_->session, &mr) != NV_ENC_SUCCESS || !mr.mappedResource) {
        return false;
    }

    NV_ENC_PIC_PARAMS pic{};
    pic.version = NV_ENC_PIC_PARAMS_VER;
    pic.inputWidth = static_cast<uint32_t>(impl_->cfg.width);
    pic.inputHeight = static_cast<uint32_t>(impl_->cfg.height);
    pic.inputPitch = 0; // Derived from D3D11 surface by NVENC
    pic.inputBuffer = mr.mappedResource;
    pic.outputBitstream = impl_->bitstream_buf;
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
        lb.outputBitstream = impl_->bitstream_buf;
        if (impl_->lib.fn.nvEncLockBitstream(impl_->session, &lb) == NV_ENC_SUCCESS) {
            if (lb.bitstreamBufferPtr && lb.bitstreamSizeInBytes > 0) {
                const auto* bytes = static_cast<const std::uint8_t*>(lb.bitstreamBufferPtr);
                out_bitstream.assign(bytes, bytes + lb.bitstreamSizeInBytes);
                out_is_idr = force_idr || (lb.pictureType == NV_ENC_PIC_TYPE_IDR) ||
                             (lb.pictureType == NV_ENC_PIC_TYPE_I);
                ok = true;
            }
            impl_->lib.fn.nvEncUnlockBitstream(impl_->session, impl_->bitstream_buf);
        }
    }
    impl_->lib.fn.nvEncUnmapInputResource(impl_->session, mr.mappedResource);
    return ok;
}

bool NvEncEncoder::SetBitrateKbps(int kbps) {
    if (!impl_ || !impl_->active || !impl_->lib.fn.nvEncReconfigureEncoder) {
        return false;
    }
    impl_->cfg.bitrate_kbps = std::clamp(kbps, 1000, 250000);
    impl_->ApplyBitrateToConfig(impl_->cfg.bitrate_kbps);
    NV_ENC_RECONFIGURE_PARAMS rec{};
    rec.version = NV_ENC_RECONFIGURE_PARAMS_VER;
    rec.reInitEncodeParams = impl_->init_params;
    rec.reInitEncodeParams.encodeConfig = &impl_->enc_config;
    return impl_->lib.fn.nvEncReconfigureEncoder(impl_->session, &rec) == NV_ENC_SUCCESS;
}

void NvEncEncoder::Shutdown() {
    impl_.reset();
}

bool NvEncEncoder::Active() const {
    return impl_ && impl_->active;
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
