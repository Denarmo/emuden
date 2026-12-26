// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "den/host/virtual_display_win.h"

#include <windows.h>
#include <dxgi.h>
#include <setupapi.h>
#include <winioctl.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <system_error>
#include <thread>

#include "den/base/files.h"
#include "den/base/json.h"
#include "den/base/log.h"

namespace den::host {

namespace {

constexpr UINT32 kModeInfoIdxInvalid = 0xFFFFFFFFu;

// SudoMaker SudoVDA indirect display driver interface (v0.2.1 / 1.10.9.289).
constexpr GUID kSudoVdaInterfaceGuid = {
    0xe5bcc234u, 0x1e0cu, 0x418au, {0xa0u, 0xd4u, 0xefu, 0x8bu, 0x75u, 0x01u, 0x41u, 0x4du}};
constexpr GUID kEmuDenMonitorGuid = {
    0x454D5544u, 0x454Eu, 0x484Fu, {0x53u, 0x54u, 0x56u, 0x44u, 0x00u, 0x00u, 0x00u, 0x01u}};

constexpr DWORD kIoctlAddVirtualDisplay = CTL_CODE(FILE_DEVICE_UNKNOWN, 0x800, METHOD_BUFFERED, FILE_ANY_ACCESS);
constexpr DWORD kIoctlRemoveVirtualDisplay = CTL_CODE(FILE_DEVICE_UNKNOWN, 0x801, METHOD_BUFFERED, FILE_ANY_ACCESS);
constexpr DWORD kIoctlSetRenderAdapter = CTL_CODE(FILE_DEVICE_UNKNOWN, 0x802, METHOD_BUFFERED, FILE_ANY_ACCESS);
constexpr DWORD kIoctlGetWatchdog = CTL_CODE(FILE_DEVICE_UNKNOWN, 0x803, METHOD_BUFFERED, FILE_ANY_ACCESS);
constexpr DWORD kIoctlDriverPing = CTL_CODE(FILE_DEVICE_UNKNOWN, 0x888, METHOD_BUFFERED, FILE_ANY_ACCESS);

struct VirtualDisplayAddParams {
    UINT Width;
    UINT Height;
    UINT RefreshRate; // millihertz (e.g. 120000 = 120 Hz)
    GUID MonitorGuid;
    CHAR DeviceName[14];
    CHAR SerialNumber[14];
};

struct VirtualDisplayRemoveParams {
    GUID MonitorGuid;
};

struct VirtualDisplayAddOut {
    LUID AdapterLuid;
    UINT TargetId;
};

struct VirtualDisplaySetRenderAdapterParams {
    LUID AdapterLuid;
};

struct VirtualDisplayGetWatchdogOut {
    UINT Timeout;
    UINT Countdown;
};

HANDLE OpenSudoVdaDevice() {
    HDEVINFO devs = SetupDiGetClassDevsW(
        &kSudoVdaInterfaceGuid, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (devs == INVALID_HANDLE_VALUE) {
        return INVALID_HANDLE_VALUE;
    }
    HANDLE out = INVALID_HANDLE_VALUE;
    SP_DEVICE_INTERFACE_DATA if_data{};
    if_data.cbSize = sizeof(if_data);
    for (DWORD i = 0; SetupDiEnumDeviceInterfaces(devs, nullptr, &kSudoVdaInterfaceGuid, i, &if_data); ++i) {
        DWORD needed = 0;
        SetupDiGetDeviceInterfaceDetailW(devs, &if_data, nullptr, 0, &needed, nullptr);
        if (needed == 0) {
            continue;
        }
        std::vector<std::uint8_t> buf(needed, 0);
        auto* detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(buf.data());
        detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
        if (SetupDiGetDeviceInterfaceDetailW(devs, &if_data, detail, needed, &needed, nullptr)) {
            HANDLE h = CreateFileW(detail->DevicePath, GENERIC_READ | GENERIC_WRITE,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                   FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h != nullptr && h != INVALID_HANDLE_VALUE) {
                out = h;
                break;
            }
        }
    }
    SetupDiDestroyDeviceInfoList(devs);
    return out;
}

bool PickPrimaryRenderAdapterLuid(LUID& out_luid) {
    Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
        return false;
    }
    SIZE_T best_vram = 0;
    bool found = false;
    for (UINT i = 0;; ++i) {
        Microsoft::WRL::ComPtr<IDXGIAdapter1> adp;
        if (factory->EnumAdapters1(i, &adp) == DXGI_ERROR_NOT_FOUND) {
            break;
        }
        DXGI_ADAPTER_DESC1 desc{};
        if (FAILED(adp->GetDesc1(&desc))) {
            continue;
        }
        if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0) {
            continue;
        }
        if (!found || desc.DedicatedVideoMemory > best_vram) {
            best_vram = desc.DedicatedVideoMemory;
            out_luid = desc.AdapterLuid;
            found = true;
        }
    }
    return found;
}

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

std::wstring Utf8ToWide(std::string_view s) {
    if (s.empty()) {
        return {};
    }
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) {
        return {};
    }
    std::wstring out(static_cast<std::size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

struct QueriedPath {
    DISPLAYCONFIG_PATH_INFO path{};
    bool active = false;
    bool is_virtual = false;
    std::string gdi_name;
    std::string friendly_name;
    std::string monitor_path;
    std::string adapter_path;
};

bool MatchesVirtualDisplay(const std::string& monitor_path,
                           const std::string& adapter_path,
                           const std::string& friendly) {
    const std::string mp = ToLower(monitor_path);
    const std::string ap = ToLower(adapter_path);
    const std::string fn = ToLower(friendly);
    return mp.find("smkd1ce") != std::string::npos ||
           ap.find("sudovda") != std::string::npos ||
           fn.find("sudomaker") != std::string::npos ||
           fn.find("virtual display") != std::string::npos ||
           mp.find("iddsample") != std::string::npos ||
           ap.find("mttvdd") != std::string::npos ||
           mp.find("mtt") != std::string::npos;
}

std::vector<QueriedPath> QueryAllAvailablePaths() {
    std::vector<QueriedPath> out;
    UINT32 path_count = 0;
    UINT32 mode_count = 0;
    if (GetDisplayConfigBufferSizes(QDC_ALL_PATHS, &path_count, &mode_count) != ERROR_SUCCESS || path_count == 0) {
        return out;
    }
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(path_count);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(mode_count);
    if (QueryDisplayConfig(QDC_ALL_PATHS, &path_count, paths.data(), &mode_count, modes.data(), nullptr) !=
        ERROR_SUCCESS) {
        return out;
    }

    for (UINT32 i = 0; i < path_count; ++i) {
        const DISPLAYCONFIG_PATH_INFO& p = paths[i];
        if (!p.targetInfo.targetAvailable) {
            continue;
        }
        DISPLAYCONFIG_TARGET_DEVICE_NAME tn{};
        tn.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
        tn.header.size = sizeof(tn);
        tn.header.adapterId = p.targetInfo.adapterId;
        tn.header.id = p.targetInfo.id;
        DisplayConfigGetDeviceInfo(&tn.header);

        DISPLAYCONFIG_ADAPTER_NAME an{};
        an.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_ADAPTER_NAME;
        an.header.size = sizeof(an);
        an.header.adapterId = p.targetInfo.adapterId;
        DisplayConfigGetDeviceInfo(&an.header);

        DISPLAYCONFIG_SOURCE_DEVICE_NAME sn{};
        sn.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        sn.header.size = sizeof(sn);
        sn.header.adapterId = p.sourceInfo.adapterId;
        sn.header.id = p.sourceInfo.id;
        std::string gdi_name;
        if (DisplayConfigGetDeviceInfo(&sn.header) == ERROR_SUCCESS) {
            gdi_name = WideToUtf8(sn.viewGdiDeviceName);
        }

        QueriedPath q;
        q.path = p;
        q.active = (p.flags & DISPLAYCONFIG_PATH_ACTIVE) != 0;
        q.gdi_name = std::move(gdi_name);
        q.friendly_name = WideToUtf8(tn.monitorFriendlyDeviceName);
        q.monitor_path = WideToUtf8(tn.monitorDevicePath);
        q.adapter_path = WideToUtf8(an.adapterDevicePath);
        q.is_virtual = MatchesVirtualDisplay(q.monitor_path, q.adapter_path, q.friendly_name);
        out.push_back(std::move(q));
    }
    return out;
}

void QueryCurrentGdiMode(const std::string& gdi_name, ActiveDisplayBackupEntry& out) {
    if (gdi_name.empty()) {
        return;
    }
    const std::wstring wname = Utf8ToWide(gdi_name);
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    if (EnumDisplaySettingsW(wname.c_str(), ENUM_CURRENT_SETTINGS, &dm)) {
        out.width = static_cast<int>(dm.dmPelsWidth);
        out.height = static_cast<int>(dm.dmPelsHeight);
        out.refresh_hz = dm.dmDisplayFrequency > 0 ? static_cast<int>(dm.dmDisplayFrequency) : 60;
        out.pos_x = dm.dmPosition.x;
        out.pos_y = dm.dmPosition.y;
    }
}

void ApplyGdiMode(const std::string& gdi_name,
                  int width,
                  int height,
                  int fps,
                  int pos_x = 0,
                  int pos_y = 0,
                  bool make_primary = false) {
    if (gdi_name.empty() || width <= 0 || height <= 0) {
        return;
    }
    const std::wstring wname = Utf8ToWide(gdi_name);
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    if (!EnumDisplaySettingsW(wname.c_str(), ENUM_CURRENT_SETTINGS, &dm)) {
        return;
    }
    const int target_hz = std::clamp(fps, 30, 240);
    DWORD chosen_hz = static_cast<DWORD>(target_hz);
    bool matched_mode = false;
    int best_diff = 3;
    DEVMODEW cand{};
    cand.dmSize = sizeof(cand);
    for (DWORD idx = 0; EnumDisplaySettingsW(wname.c_str(), idx, &cand); ++idx) {
        if (static_cast<int>(cand.dmPelsWidth) == width &&
            static_cast<int>(cand.dmPelsHeight) == height &&
            cand.dmDisplayFrequency >= 24) {
            const int hz = static_cast<int>(cand.dmDisplayFrequency);
            const int diff = hz > target_hz ? (hz - target_hz) : (target_hz - hz);
            if (diff <= 2 && diff < best_diff) {
                best_diff = diff;
                chosen_hz = cand.dmDisplayFrequency;
                matched_mode = true;
            }
        }
        cand = {};
        cand.dmSize = sizeof(cand);
    }

    dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY | DM_POSITION;
    dm.dmPelsWidth = static_cast<DWORD>(width);
    dm.dmPelsHeight = static_cast<DWORD>(height);
    dm.dmDisplayFrequency = chosen_hz;
    dm.dmPosition.x = pos_x;
    dm.dmPosition.y = pos_y;

    const DWORD cds_flags = CDS_UPDATEREGISTRY | (make_primary ? CDS_SET_PRIMARY : 0u);
    LONG rc = ChangeDisplaySettingsExW(wname.c_str(), &dm, nullptr, cds_flags, nullptr);
    if (rc != DISP_CHANGE_SUCCESSFUL) {
        // Retry without forcing refresh rate if virtual display enumerates a slightly different Hz.
        dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_POSITION;
        rc = ChangeDisplaySettingsExW(wname.c_str(), &dm, nullptr, cds_flags, nullptr);
    }
    DEVMODEW cur{};
    cur.dmSize = sizeof(cur);
    if (EnumDisplaySettingsW(wname.c_str(), ENUM_CURRENT_SETTINGS, &cur)) {
        log::Info("host", "Virtual display active mode: {} -> {}x{}@{} Hz (req {} Hz, matched={}, rc={})",
                  gdi_name, cur.dmPelsWidth, cur.dmPelsHeight, cur.dmDisplayFrequency,
                  target_hz, matched_mode, rc);
    }
}

bool WriteBackupJson(const std::filesystem::path& file, const std::vector<ActiveDisplayBackupEntry>& entries) {
    JsonValue list = JsonArray();
    for (const ActiveDisplayBackupEntry& e : entries) {
        std::vector<std::pair<std::string, JsonValue>> members;
        members.emplace_back("adapter_low", JsonNumber(static_cast<double>(e.adapter_low)));
        members.emplace_back("adapter_high", JsonNumber(static_cast<double>(e.adapter_high)));
        members.emplace_back("source_id", JsonNumber(static_cast<double>(e.source_id)));
        members.emplace_back("target_id", JsonNumber(static_cast<double>(e.target_id)));
        members.emplace_back("gdi_name", JsonString(e.gdi_device_name));
        members.emplace_back("width", JsonNumber(e.width));
        members.emplace_back("height", JsonNumber(e.height));
        members.emplace_back("refresh_hz", JsonNumber(e.refresh_hz));
        members.emplace_back("pos_x", JsonNumber(e.pos_x));
        members.emplace_back("pos_y", JsonNumber(e.pos_y));
        list.items.push_back(JsonObject(std::move(members)));
    }
    std::error_code ec;
    if (file.has_parent_path()) {
        std::filesystem::create_directories(file.parent_path(), ec);
    }
    std::vector<std::pair<std::string, JsonValue>> root_members;
    root_members.emplace_back("version", JsonNumber(1));
    root_members.emplace_back("displays", std::move(list));
    return WriteFileAtomic(file, WriteJson(JsonObject(std::move(root_members))) + "\n");
}

std::vector<ActiveDisplayBackupEntry> ReadBackupJson(const std::filesystem::path& file) {
    std::vector<ActiveDisplayBackupEntry> out;
    const auto text = ReadTextFile(file);
    if (!text) {
        return out;
    }
    const auto parsed = ParseJson(*text);
    if (!parsed || parsed->kind != JsonValue::Kind::Object) {
        return out;
    }
    const JsonValue* list = parsed->Find("displays");
    if (!list || list->kind != JsonValue::Kind::Array) {
        return out;
    }
    auto num = [](const JsonValue& o, std::string_view k, double fb) {
        const JsonValue* v = o.Find(k);
        return (v && v->kind == JsonValue::Kind::Number) ? v->number : fb;
    };
    for (const JsonValue& item : list->items) {
        ActiveDisplayBackupEntry e;
        e.adapter_low = static_cast<std::uint32_t>(num(item, "adapter_low", 0));
        e.adapter_high = static_cast<std::int32_t>(num(item, "adapter_high", 0));
        e.source_id = static_cast<std::uint32_t>(num(item, "source_id", 0));
        e.target_id = static_cast<std::uint32_t>(num(item, "target_id", 0));
        e.gdi_device_name = item.String("gdi_name");
        e.width = static_cast<int>(num(item, "width", 0));
        e.height = static_cast<int>(num(item, "height", 0));
        e.refresh_hz = static_cast<int>(num(item, "refresh_hz", 60));
        e.pos_x = static_cast<int>(num(item, "pos_x", 0));
        e.pos_y = static_cast<int>(num(item, "pos_y", 0));
        out.push_back(std::move(e));
    }
    return out;
}

Status ApplyRestoreEntries(const std::vector<ActiveDisplayBackupEntry>& entries) {
    if (entries.empty()) {
        return {};
    }
    const std::vector<QueriedPath> avail = QueryAllAvailablePaths();
    std::vector<DISPLAYCONFIG_PATH_INFO> restore_paths;
    for (const ActiveDisplayBackupEntry& saved : entries) {
        for (const QueriedPath& q : avail) {
            if (q.path.targetInfo.adapterId.LowPart == saved.adapter_low &&
                q.path.targetInfo.adapterId.HighPart == saved.adapter_high &&
                q.path.targetInfo.id == saved.target_id &&
                q.path.sourceInfo.id == saved.source_id) {
                DISPLAYCONFIG_PATH_INFO p = q.path;
                p.flags = DISPLAYCONFIG_PATH_ACTIVE;
                p.sourceInfo.modeInfoIdx = kModeInfoIdxInvalid;
                p.targetInfo.modeInfoIdx = kModeInfoIdxInvalid;
                p.targetInfo.refreshRate.Numerator = 0;
                p.targetInfo.refreshRate.Denominator = 0;
                restore_paths.push_back(p);
                break;
            }
        }
    }
    if (restore_paths.empty()) {
        // Fallback: reactivate all non-virtual available targets.
        for (const QueriedPath& q : avail) {
            if (!q.is_virtual) {
                DISPLAYCONFIG_PATH_INFO p = q.path;
                p.flags = DISPLAYCONFIG_PATH_ACTIVE;
                p.sourceInfo.modeInfoIdx = kModeInfoIdxInvalid;
                p.targetInfo.modeInfoIdx = kModeInfoIdxInvalid;
                p.targetInfo.refreshRate.Numerator = 0;
                p.targetInfo.refreshRate.Denominator = 0;
                restore_paths.push_back(p);
            }
        }
    }
    if (restore_paths.empty()) {
        return Status::Fail("No physical display targets available to restore.");
    }

    UINT32 flags = SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES | SDC_SAVE_TO_DATABASE;
    LONG rc = SetDisplayConfig(static_cast<UINT32>(restore_paths.size()), restore_paths.data(), 0, nullptr, flags);
    if (rc != ERROR_SUCCESS) {
        flags = SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES;
        rc = SetDisplayConfig(static_cast<UINT32>(restore_paths.size()), restore_paths.data(), 0, nullptr, flags);
    }
    if (rc != ERROR_SUCCESS) {
        return Status::Fail("SetDisplayConfig restore failed.");
    }
    for (const ActiveDisplayBackupEntry& saved : entries) {
        if (saved.width > 0 && saved.height > 0) {
            ApplyGdiMode(saved.gdi_device_name, saved.width, saved.height, saved.refresh_hz, saved.pos_x, saved.pos_y);
        }
    }
    return {};
}

} // namespace

VirtualDisplayManager::VirtualDisplayManager(std::filesystem::path backup_file)
    : backup_file_(std::move(backup_file)) {}

VirtualDisplayManager::~VirtualDisplayManager() {
    (void)RestorePhysicalDisplays();
}

void VirtualDisplayManager::RecoverStaleBackupIfNeeded() {
    std::error_code ec;
    if (backup_file_.empty() || !std::filesystem::is_regular_file(backup_file_, ec)) {
        return;
    }
    const std::vector<ActiveDisplayBackupEntry> entries = ReadBackupJson(backup_file_);
    if (!entries.empty()) {
        log::Info("host", "Recovering physical monitor topology from stale display backup.");
        (void)ApplyRestoreEntries(entries);
    }
    std::filesystem::remove(backup_file_, ec);
}

void VirtualDisplayManager::CleanupSudoVdaLocked() {
    watchdog_stop_.store(true);
    if (watchdog_thread_.joinable()) {
        watchdog_thread_.join();
    }
    if (sudovda_handle_ && sudovda_handle_ != INVALID_HANDLE_VALUE) {
        HANDLE h = static_cast<HANDLE>(sudovda_handle_);
        if (sudovda_display_added_) {
            VirtualDisplayRemoveParams rem{kEmuDenMonitorGuid};
            DWORD br = 0;
            DeviceIoControl(h, kIoctlRemoveVirtualDisplay, &rem, sizeof(rem), nullptr, 0, &br, nullptr);
            sudovda_display_added_ = false;
        }
        CloseHandle(h);
    }
    sudovda_handle_ = nullptr;
    watchdog_stop_.store(false);
}

bool VirtualDisplayManager::IsVirtualDisplayAvailable() const {
    const std::vector<QueriedPath> paths = QueryAllAvailablePaths();
    if (std::any_of(paths.begin(), paths.end(), [](const QueriedPath& q) { return q.is_virtual; })) {
        return true;
    }
    HANDLE h = OpenSudoVdaDevice();
    if (h != nullptr && h != INVALID_HANDLE_VALUE) {
        CloseHandle(h);
        return true;
    }
    return false;
}

Result<VirtualDisplaySession> VirtualDisplayManager::IsolateVirtualDisplay(int width, int height, int fps) {
    std::lock_guard lock(mutex_);
    if (isolated_) {
        VirtualDisplaySession cur;
        cur.isolated = true;
        cur.virtual_gdi_name = active_virtual_gdi_;
        cur.width = width;
        cur.height = height;
        cur.fps = fps;
        cur.previous_displays = backup_entries_;
        return cur;
    }

    // Snapshot currently active non-virtual physical monitors BEFORE plugging in SudoVDA monitor.
    const std::vector<QueriedPath> initial_paths = QueryAllAvailablePaths();
    std::vector<ActiveDisplayBackupEntry> active_physical;
    for (const QueriedPath& q : initial_paths) {
        if (!q.active || q.is_virtual) {
            continue;
        }
        ActiveDisplayBackupEntry b;
        b.adapter_low = q.path.targetInfo.adapterId.LowPart;
        b.adapter_high = q.path.targetInfo.adapterId.HighPart;
        b.source_id = q.path.sourceInfo.id;
        b.target_id = q.path.targetInfo.id;
        b.gdi_device_name = q.gdi_name;
        QueryCurrentGdiMode(q.gdi_name, b);
        active_physical.push_back(std::move(b));
    }
    if (!active_physical.empty() && !backup_file_.empty()) {
        WriteBackupJson(backup_file_, active_physical);
    }

    bool has_added_out = false;
    VirtualDisplayAddOut added_out{};
    HANDLE sv = OpenSudoVdaDevice();
    if (sv != nullptr && sv != INVALID_HANDLE_VALUE) {
        sudovda_handle_ = sv;

        LUID render_luid{};
        if (PickPrimaryRenderAdapterLuid(render_luid)) {
            VirtualDisplaySetRenderAdapterParams rp{render_luid};
            DWORD br = 0;
            DeviceIoControl(sv, kIoctlSetRenderAdapter, &rp, sizeof(rp), nullptr, 0, &br, nullptr);
        }

        VirtualDisplayGetWatchdogOut wd{};
        DWORD wd_br = 0;
        if (DeviceIoControl(sv, kIoctlGetWatchdog, nullptr, 0, &wd, sizeof(wd), &wd_br, nullptr) && wd.Timeout > 0) {
            const UINT interval_ms = std::clamp<UINT>((wd.Timeout * 1000u) / 3u, 400u, 2000u);
            watchdog_stop_.store(false);
            watchdog_thread_ = std::thread([sv, interval_ms, stop_flag = &watchdog_stop_] {
                while (!stop_flag->load()) {
                    DWORD ping_br = 0;
                    DeviceIoControl(sv, kIoctlDriverPing, nullptr, 0, nullptr, 0, &ping_br, nullptr);
                    for (UINT slept = 0; slept < interval_ms && !stop_flag->load(); slept += 100u) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(100));
                    }
                }
            });
        }

        VirtualDisplayAddParams add_p{};
        add_p.Width = static_cast<UINT>(std::max(640, width));
        add_p.Height = static_cast<UINT>(std::max(480, height));
        add_p.RefreshRate = static_cast<UINT>(std::clamp(fps, 30, 240)) * 1000u; // millihertz
        add_p.MonitorGuid = kEmuDenMonitorGuid;
        std::strncpy(add_p.DeviceName, "EmuDEN-VD", sizeof(add_p.DeviceName) - 1);
        std::strncpy(add_p.SerialNumber, "EMUDEN0001", sizeof(add_p.SerialNumber) - 1);
        DWORD add_br = 0;
        if (DeviceIoControl(sv, kIoctlAddVirtualDisplay, &add_p, sizeof(add_p),
                            &added_out, sizeof(added_out), &add_br, nullptr)) {
            sudovda_display_added_ = true;
            has_added_out = true;
            log::Info("host", "Added SudoVDA virtual monitor ({}x{}@{} Hz, target={}).",
                      add_p.Width, add_p.Height, fps, added_out.TargetId);
        } else {
            log::Warn("host", "IOCTL_ADD_VIRTUAL_DISPLAY failed (err={}).", GetLastError());
        }
    }

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(3000);
    std::vector<QueriedPath> paths = QueryAllAvailablePaths();
    const QueriedPath* vda = nullptr;
    while (true) {
        if (has_added_out) {
            for (const QueriedPath& q : paths) {
                if (q.path.targetInfo.adapterId.LowPart == added_out.AdapterLuid.LowPart &&
                    q.path.targetInfo.adapterId.HighPart == added_out.AdapterLuid.HighPart &&
                    q.path.targetInfo.id == added_out.TargetId) {
                    vda = &q;
                    break;
                }
            }
        }
        if (!vda) {
            for (const QueriedPath& q : paths) {
                if (q.is_virtual && q.active) {
                    vda = &q;
                    break;
                }
            }
        }
        if (!vda) {
            for (const QueriedPath& q : paths) {
                if (q.is_virtual) {
                    vda = &q;
                    break;
                }
            }
        }
        if (vda || std::chrono::steady_clock::now() >= deadline) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        paths = QueryAllAvailablePaths();
    }

    if (!vda) {
        CleanupSudoVdaLocked();
        return Status::Fail("No SudoVDA / Virtual Display Driver target found.");
    }

    DISPLAYCONFIG_PATH_INFO sole = vda->path;
    sole.flags = DISPLAYCONFIG_PATH_ACTIVE;
    sole.sourceInfo.modeInfoIdx = kModeInfoIdxInvalid;
    sole.targetInfo.modeInfoIdx = kModeInfoIdxInvalid;
    sole.targetInfo.refreshRate.Numerator = static_cast<UINT32>(std::clamp(fps, 30, 240)) * 1000u;
    sole.targetInfo.refreshRate.Denominator = 1000u;

    UINT32 flags = SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES | SDC_SAVE_TO_DATABASE;
    LONG rc = SetDisplayConfig(1, &sole, 0, nullptr, flags);
    if (rc != ERROR_SUCCESS) {
        sole.targetInfo.refreshRate.Numerator = 0;
        sole.targetInfo.refreshRate.Denominator = 0;
        flags = SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES;
        rc = SetDisplayConfig(1, &sole, 0, nullptr, flags);
    }
    if (rc != ERROR_SUCCESS) {
        CleanupSudoVdaLocked();
        return Status::Fail("SetDisplayConfig failed activating virtual display.");
    }

    // Re-query to obtain the active virtual display's GDI name (e.g. \\.\DISPLAYx).
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    std::string gdi_name = vda->gdi_name;
    for (const QueriedPath& q : QueryAllAvailablePaths()) {
        if (q.active &&
            ((has_added_out && q.path.targetInfo.adapterId.LowPart == added_out.AdapterLuid.LowPart &&
              q.path.targetInfo.adapterId.HighPart == added_out.AdapterLuid.HighPart &&
              q.path.targetInfo.id == added_out.TargetId) ||
             q.is_virtual) &&
            !q.gdi_name.empty()) {
            gdi_name = q.gdi_name;
            break;
        }
    }
    ApplyGdiMode(gdi_name, width, height, fps, 0, 0, true);

    isolated_ = true;
    active_virtual_gdi_ = gdi_name;
    backup_entries_ = active_physical;

    VirtualDisplaySession res;
    res.isolated = true;
    res.virtual_gdi_name = gdi_name;
    res.virtual_adapter_name = vda->friendly_name;
    res.width = width;
    res.height = height;
    res.fps = fps;
    res.previous_displays = std::move(active_physical);
    return res;
}

Result<VirtualDisplaySession> VirtualDisplayManager::EnsureVirtualDisplayActive(int width, int height, int fps) {
    std::lock_guard lock(mutex_);
    if (!isolated_) {
        return Status::Fail("Virtual display is not isolated.");
    }

    std::vector<QueriedPath> paths = QueryAllAvailablePaths();
    const QueriedPath* active_virtual = nullptr;
    int active_physical_count = 0;
    for (const QueriedPath& q : paths) {
        if (!q.active) {
            continue;
        }
        if (q.is_virtual) {
            if (!active_virtual) {
                active_virtual = &q;
            }
        } else {
            ++active_physical_count;
        }
    }

    if (active_virtual && active_physical_count == 0) {
        if (!active_virtual->gdi_name.empty()) {
            active_virtual_gdi_ = active_virtual->gdi_name;
        }
        VirtualDisplaySession cur;
        cur.isolated = true;
        cur.virtual_gdi_name = active_virtual_gdi_;
        cur.virtual_adapter_name = active_virtual->friendly_name;
        cur.width = width;
        cur.height = height;
        cur.fps = fps;
        cur.previous_displays = backup_entries_;
        return cur;
    }

    log::Info("host",
              "Re-applying virtual display isolation after topology change (active_virtual={}, active_physical={}).",
              active_virtual != nullptr, active_physical_count);

    if (backup_entries_.empty()) {
        for (const QueriedPath& q : paths) {
            if (!q.active || q.is_virtual) {
                continue;
            }
            ActiveDisplayBackupEntry b;
            b.adapter_low = q.path.targetInfo.adapterId.LowPart;
            b.adapter_high = q.path.targetInfo.adapterId.HighPart;
            b.source_id = q.path.sourceInfo.id;
            b.target_id = q.path.targetInfo.id;
            b.gdi_device_name = q.gdi_name;
            QueryCurrentGdiMode(q.gdi_name, b);
            backup_entries_.push_back(std::move(b));
        }
        if (!backup_entries_.empty() && !backup_file_.empty()) {
            WriteBackupJson(backup_file_, backup_entries_);
        }
    }

    bool has_added_out = false;
    VirtualDisplayAddOut added_out{};
    const bool has_existing_vda =
        std::any_of(paths.begin(), paths.end(), [](const QueriedPath& q) { return q.is_virtual; });
    if (!has_existing_vda) {
        if (!sudovda_handle_ || sudovda_handle_ == INVALID_HANDLE_VALUE) {
            HANDLE sv = OpenSudoVdaDevice();
            if (sv != nullptr && sv != INVALID_HANDLE_VALUE) {
                sudovda_handle_ = sv;
                LUID render_luid{};
                if (PickPrimaryRenderAdapterLuid(render_luid)) {
                    VirtualDisplaySetRenderAdapterParams rp{render_luid};
                    DWORD br = 0;
                    DeviceIoControl(sv, kIoctlSetRenderAdapter, &rp, sizeof(rp), nullptr, 0, &br, nullptr);
                }
            }
        }
        if (sudovda_handle_ && sudovda_handle_ != INVALID_HANDLE_VALUE) {
            HANDLE sv = static_cast<HANDLE>(sudovda_handle_);
            VirtualDisplayAddParams add_p{};
            add_p.Width = static_cast<UINT>(std::max(640, width));
            add_p.Height = static_cast<UINT>(std::max(480, height));
            add_p.RefreshRate = static_cast<UINT>(std::clamp(fps, 30, 240)) * 1000u;
            add_p.MonitorGuid = kEmuDenMonitorGuid;
            std::strncpy(add_p.DeviceName, "EmuDEN-VD", sizeof(add_p.DeviceName) - 1);
            std::strncpy(add_p.SerialNumber, "EMUDEN0001", sizeof(add_p.SerialNumber) - 1);
            DWORD add_br = 0;
            if (DeviceIoControl(sv, kIoctlAddVirtualDisplay, &add_p, sizeof(add_p),
                                &added_out, sizeof(added_out), &add_br, nullptr)) {
                sudovda_display_added_ = true;
                has_added_out = true;
                log::Info("host", "Re-added SudoVDA virtual monitor ({}x{}@{} Hz, target={}).",
                          add_p.Width, add_p.Height, fps, added_out.TargetId);
            } else {
                log::Warn("host", "EnsureVirtualDisplayActive IOCTL_ADD_VIRTUAL_DISPLAY failed (err={}).",
                          GetLastError());
            }
        }
    }

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2000);
    const QueriedPath* vda = nullptr;
    while (true) {
        if (has_added_out) {
            for (const QueriedPath& q : paths) {
                if (q.path.targetInfo.adapterId.LowPart == added_out.AdapterLuid.LowPart &&
                    q.path.targetInfo.adapterId.HighPart == added_out.AdapterLuid.HighPart &&
                    q.path.targetInfo.id == added_out.TargetId) {
                    vda = &q;
                    break;
                }
            }
        }
        if (!vda) {
            for (const QueriedPath& q : paths) {
                if (q.is_virtual && q.active) {
                    vda = &q;
                    break;
                }
            }
        }
        if (!vda) {
            for (const QueriedPath& q : paths) {
                if (q.is_virtual) {
                    vda = &q;
                    break;
                }
            }
        }
        if (vda || std::chrono::steady_clock::now() >= deadline) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        paths = QueryAllAvailablePaths();
    }

    if (!vda) {
        log::Warn("host", "EnsureVirtualDisplayActive could not find any virtual display target.");
        return Status::Fail("No SudoVDA / Virtual Display Driver target found.");
    }

    DISPLAYCONFIG_PATH_INFO sole = vda->path;
    sole.flags = DISPLAYCONFIG_PATH_ACTIVE;
    sole.sourceInfo.modeInfoIdx = kModeInfoIdxInvalid;
    sole.targetInfo.modeInfoIdx = kModeInfoIdxInvalid;
    sole.targetInfo.refreshRate.Numerator = static_cast<UINT32>(std::clamp(fps, 30, 240)) * 1000u;
    sole.targetInfo.refreshRate.Denominator = 1000u;

    UINT32 flags = SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES | SDC_SAVE_TO_DATABASE;
    LONG rc = SetDisplayConfig(1, &sole, 0, nullptr, flags);
    if (rc != ERROR_SUCCESS) {
        sole.targetInfo.refreshRate.Numerator = 0;
        sole.targetInfo.refreshRate.Denominator = 0;
        flags = SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES;
        rc = SetDisplayConfig(1, &sole, 0, nullptr, flags);
    }
    if (rc != ERROR_SUCCESS) {
        log::Warn("host", "EnsureVirtualDisplayActive SetDisplayConfig failed (rc={}).", rc);
        return Status::Fail("SetDisplayConfig failed re-activating virtual display.");
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    std::string gdi_name = vda->gdi_name;
    for (const QueriedPath& q : QueryAllAvailablePaths()) {
        if (q.active &&
            ((has_added_out && q.path.targetInfo.adapterId.LowPart == added_out.AdapterLuid.LowPart &&
              q.path.targetInfo.adapterId.HighPart == added_out.AdapterLuid.HighPart &&
              q.path.targetInfo.id == added_out.TargetId) ||
             q.is_virtual) &&
            !q.gdi_name.empty()) {
            gdi_name = q.gdi_name;
            break;
        }
    }
    ApplyGdiMode(gdi_name, width, height, fps, 0, 0, true);
    active_virtual_gdi_ = gdi_name;
    log::Info("host", "Virtual display re-isolated on '{}'.", gdi_name);

    VirtualDisplaySession res;
    res.isolated = true;
    res.virtual_gdi_name = gdi_name;
    res.virtual_adapter_name = vda->friendly_name;
    res.width = width;
    res.height = height;
    res.fps = fps;
    res.previous_displays = backup_entries_;
    return res;
}

Status VirtualDisplayManager::RestorePhysicalDisplays() {
    std::lock_guard lock(mutex_);
    Status st;
    if (isolated_ || !backup_entries_.empty()) {
        st = ApplyRestoreEntries(backup_entries_);
    }
    CleanupSudoVdaLocked();
    backup_entries_.clear();
    active_virtual_gdi_.clear();
    isolated_ = false;
    if (!backup_file_.empty()) {
        std::error_code ec;
        std::filesystem::remove(backup_file_, ec);
    }
    return st;
}

bool VirtualDisplayManager::IsIsolated() const {
    std::lock_guard lock(mutex_);
    return isolated_;
}

std::string VirtualDisplayManager::ActiveVirtualGdiName() const {
    std::lock_guard lock(mutex_);
    return active_virtual_gdi_;
}

} // namespace den::host
