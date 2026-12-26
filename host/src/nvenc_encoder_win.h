// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Direct NVIDIA NVENC hardware encoder (D3D11 zero-copy input) for EmuDEN Host.
// Loaded dynamically from nvEncodeAPI64.dll so non-NVIDIA hosts cleanly fall back to MFT.

#pragma once

#ifdef _WIN32

#include <d3d11.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "den/base/result.h"
#include "den/streaming/types.h"

namespace den::host {

struct NvEncConfig {
    int width = 1920;
    int height = 1080;
    int fps = 60;
    streaming::Codec codec = streaming::Codec::Av1;
    int bitrate_kbps = 60000;
    bool hdr = false;
    bool allow_10bit = true;
};

class NvEncEncoder {
public:
    NvEncEncoder();
    ~NvEncEncoder();

    NvEncEncoder(const NvEncEncoder&) = delete;
    NvEncEncoder& operator=(const NvEncEncoder&) = delete;

    /// Checks whether nvEncodeAPI64.dll is available and the D3D11 device supports
    /// 10-bit NVENC encoding for the requested codec (Auto checks AV1 then HEVC).
    static bool Probe10BitSupport(ID3D11Device* device, streaming::Codec requested_codec);

    /// Initializes NVENC on `device` and registers all D3D11 textures in `input_ring`
    /// (`DXGI_FORMAT_P010` when `input_is_10bit`, otherwise `DXGI_FORMAT_NV12`).
    Status Init(ID3D11Device* device,
                const NvEncConfig& cfg,
                bool input_is_10bit,
                std::span<ID3D11Texture2D* const> input_ring);

    bool EncodeSlot(std::size_t slot,
                    std::uint64_t timestamp_100ns,
                    std::uint64_t duration_100ns,
                    bool force_idr,
                    std::vector<std::uint8_t>& out_bitstream,
                    bool& out_is_idr);

    bool SubmitSlotAsync(std::size_t slot,
                         std::uint64_t timestamp_100ns,
                         std::uint64_t duration_100ns,
                         bool force_idr);

    bool WaitAndReadSlotAsync(std::size_t slot,
                              bool force_idr_hint,
                              std::uint32_t timeout_ms,
                              std::vector<std::uint8_t>& out_bitstream,
                              bool& out_is_idr,
                              bool* out_timed_out = nullptr);

    bool SetBitrateKbps(int kbps);
    void Shutdown();

    bool Active() const;
    bool AsyncEnabled() const;
    int LastErrorStatus() const;
    bool Uses10Bit() const;
    streaming::Codec ActiveCodec() const;
    std::string BackendLabel() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace den::host

#endif // _WIN32
