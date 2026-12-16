// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "den/host/host_optimizer.h"

#include <algorithm>
#include <cstdint>
#include <format>

#include "den/base/files.h"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <dxgi1_6.h>
#include <iphlpapi.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <wrl/client.h>
#endif

namespace den::host {

namespace {

#ifdef _WIN32
std::string WideToUtf8(const wchar_t* wstr) {
    if (!wstr || !*wstr) {
        return {};
    }
    const int needed = WideCharToMultiByte(CP_UTF8, 0, wstr, -1, nullptr, 0, nullptr, nullptr);
    if (needed <= 1) {
        return {};
    }
    std::string out(static_cast<std::size_t>(needed - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wstr, -1, out.data(), needed, nullptr, nullptr);
    return out;
}

bool HasHardwareEncoderMft(const GUID& subtype) {
    MFT_REGISTER_TYPE_INFO out_type{MFMediaType_Video, subtype};
    IMFActivate** activates = nullptr;
    UINT32 count = 0;
    const HRESULT hr = MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER,
                                 MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER,
                                 nullptr, &out_type, &activates, &count);
    const bool found = SUCCEEDED(hr) && count > 0;
    if (activates) {
        for (UINT32 i = 0; i < count; ++i) {
            if (activates[i]) {
                activates[i]->Release();
            }
        }
        CoTaskMemFree(activates);
    }
    return found;
}

void ProbeVirtualDisplayDriver(HostHardwareProbe& probe) {
    DISPLAY_DEVICEW dd{};
    dd.cb = sizeof(dd);
    for (DWORD i = 0; EnumDisplayDevicesW(nullptr, i, &dd, 0); ++i) {
        const std::string desc = ToLower(WideToUtf8(dd.DeviceString));
        const std::string dev_id = ToLower(WideToUtf8(dd.DeviceID));
        const bool is_vd = desc.find("sudomaker") != std::string::npos ||
                           desc.find("sudovda") != std::string::npos ||
                           desc.find("virtual display") != std::string::npos ||
                           desc.find("iddsample") != std::string::npos ||
                           desc.find("parsec virtual") != std::string::npos ||
                           dev_id.find("smkd1ce") != std::string::npos ||
                           dev_id.find("sudovda") != std::string::npos;
        if (is_vd) {
            probe.virtual_display_ready = true;
            probe.virtual_display_driver = WideToUtf8(dd.DeviceString);
            return;
        }
    }
}

void ProbeActiveNetwork(HostHardwareProbe& probe) {
    ULONG size = 32768;
    std::vector<std::uint8_t> buf(size);
    auto* addrs = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
    ULONG rc = GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
                                    nullptr, addrs, &size);
    if (rc == ERROR_BUFFER_OVERFLOW) {
        buf.resize(size);
        addrs = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
        rc = GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
                                  nullptr, addrs, &size);
    }
    if (rc != NO_ERROR) {
        return;
    }

    std::uint64_t best_mbps = 0;
    bool best_eth = false;
    for (const IP_ADAPTER_ADDRESSES* cur = addrs; cur != nullptr; cur = cur->Next) {
        if (cur->OperStatus != IfOperStatusUp) {
            continue;
        }
        if (cur->IfType == IF_TYPE_SOFTWARE_LOOPBACK || cur->IfType == IF_TYPE_TUNNEL) {
            continue;
        }
        const std::string desc = cur->Description ? ToLower(WideToUtf8(cur->Description)) : std::string();
        if (desc.find("virtual") != std::string::npos || desc.find("hyper-v") != std::string::npos ||
            desc.find("vmware") != std::string::npos || desc.find("tap-") != std::string::npos ||
            desc.find("wintun") != std::string::npos) {
            continue;
        }
        bool has_unicast = false;
        for (const auto* u = cur->FirstUnicastAddress; u != nullptr; u = u->Next) {
            if (u->Address.lpSockaddr && u->Address.lpSockaddr->sa_family == AF_INET) {
                has_unicast = true;
                break;
            }
        }
        if (!has_unicast) {
            continue;
        }
        const std::uint64_t tx_mbps = cur->TransmitLinkSpeed != ~0ULL ? (cur->TransmitLinkSpeed / 1000000ULL) : 0ULL;
        const bool is_eth = (cur->IfType == IF_TYPE_ETHERNET_CSMACD);
        if (tx_mbps > best_mbps || (tx_mbps == best_mbps && is_eth && !best_eth)) {
            best_mbps = tx_mbps;
            best_eth = is_eth;
        }
    }
    if (best_mbps > 0) {
        probe.link_speed_mbps = best_mbps;
        probe.is_ethernet = best_eth;
    }
}
#endif

} // namespace

HostHardwareProbe ProbeHostHardware() {
    HostHardwareProbe probe;
#ifdef _WIN32
    const HRESULT com_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool com_init = (com_hr == S_OK || com_hr == S_FALSE);
    const bool mf_init = SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE));

    Microsoft::WRL::ComPtr<IDXGIFactory6> factory;
    if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
        Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
        for (UINT idx = 0;
             factory->EnumAdapterByGpuPreference(idx, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,
                                                 IID_PPV_ARGS(&adapter)) == S_OK;
             ++idx) {
            DXGI_ADAPTER_DESC1 desc{};
            if (SUCCEEDED(adapter->GetDesc1(&desc))) {
                if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0) {
                    adapter.Reset();
                    continue;
                }
                probe.gpu_name = WideToUtf8(desc.Description);
                probe.gpu_vram_mb = static_cast<std::uint64_t>(desc.DedicatedVideoMemory / (1024ULL * 1024ULL));
                break;
            }
            adapter.Reset();
        }
    }

    if (mf_init) {
        probe.hw_av1 = HasHardwareEncoderMft(MFVideoFormat_AV1);
        probe.hw_hevc = HasHardwareEncoderMft(MFVideoFormat_HEVC);
        probe.hw_h264 = HasHardwareEncoderMft(MFVideoFormat_H264);
        MFShutdown();
    }

    ProbeActiveNetwork(probe);
    ProbeVirtualDisplayDriver(probe);

    if (com_init) {
        CoUninitialize();
    }
#endif
    return probe;
}

HostOptimalProfile ComputeOptimalHostProfile(const HostHardwareProbe& probe) {
    HostOptimalProfile out;
    if (probe.hw_av1) {
        out.preferred_codec = streaming::Codec::Av1;
    } else if (probe.hw_hevc) {
        out.preferred_codec = streaming::Codec::Hevc;
    } else {
        out.preferred_codec = streaming::Codec::H264;
    }

    const bool has_any_hw = probe.hw_av1 || probe.hw_hevc || probe.hw_h264;
    if (probe.link_speed_mbps >= 2400 && probe.is_ethernet) {
        out.max_bitrate_kbps = 150000;
    } else if (probe.link_speed_mbps >= 900) {
        out.max_bitrate_kbps = probe.is_ethernet ? 120000 : 100000;
    } else if (probe.link_speed_mbps >= 300) {
        out.max_bitrate_kbps = 65000;
    } else if (probe.link_speed_mbps >= 100) {
        out.max_bitrate_kbps = 40000;
    } else {
        out.max_bitrate_kbps = 25000;
    }

    if (!has_any_hw) {
        out.max_fps = 60;
        out.max_bitrate_kbps = std::min(out.max_bitrate_kbps, 35000);
        out.quality_vs_speed = 35;
    } else if (probe.gpu_vram_mb >= 4096) {
        out.max_fps = 120;
        out.quality_vs_speed = 75;
    } else {
        out.max_fps = 90;
        out.quality_vs_speed = 60;
    }

    out.b_frames = 0;
    out.low_latency_mode = true;
    out.intra_refresh = true;
    out.vbv_multiplier = 1.1;
    out.fec_percentage = probe.is_ethernet ? 10 : 20;
    out.enable_virtual_display = probe.virtual_display_ready;

    std::string codecs;
    if (probe.hw_av1) {
        codecs += "HW AV1";
    }
    if (probe.hw_hevc) {
        codecs += (codecs.empty() ? "" : "/") + std::string("HEVC");
    }
    if (probe.hw_h264) {
        codecs += (codecs.empty() ? "" : "/") + std::string("H264");
    }
    if (codecs.empty()) {
        codecs = "SW Fallback";
    }

    out.summary = std::format("{} | {} | {} {} Mbps | {} Mbps cap | {} fps | 0 B-frames",
                              probe.gpu_name,
                              codecs,
                              probe.is_ethernet ? "Ethernet" : "Wi-Fi",
                              probe.link_speed_mbps,
                              out.max_bitrate_kbps / 1000,
                              out.max_fps);
    return out;
}

void ApplyOptimalSettingsToConfig(const HostHardwareProbe& probe,
                                  const HostOptimalProfile& optimal,
                                  HostConfig& cfg) {
    if (!cfg.auto_optimize) {
        return;
    }
    cfg.max_bitrate_kbps = optimal.max_bitrate_kbps;
    cfg.target_fps_cap = optimal.max_fps;
    cfg.fec_percentage = optimal.fec_percentage;
    cfg.preferred_codec = streaming::ToString(optimal.preferred_codec);
    if (probe.virtual_display_ready) {
        cfg.isolate_virtual_display = true;
    }
}

} // namespace den::host
