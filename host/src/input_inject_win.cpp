// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "den/host/input_inject_win.h"

#include <windows.h>
#include <setupapi.h>
#include <winioctl.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <thread>
#include <vector>

#include "den/base/log.h"

namespace den::host {

namespace {

constexpr GUID kViGemBusInterfaceGuid = {
    0x96E42B22u, 0xF5E9u, 0x42F8u, {0xB0u, 0x43u, 0xEDu, 0x0Fu, 0x93u, 0x2Fu, 0x01u, 0x4Fu}};

constexpr ULONG kVigemCommonVersion = 0x0001u;
constexpr DWORD kIoctlVigemPluginTarget =
    CTL_CODE(FILE_DEVICE_BUS_EXTENDER, 0x801, METHOD_BUFFERED, FILE_WRITE_DATA);
constexpr DWORD kIoctlVigemUnplugTarget =
    CTL_CODE(FILE_DEVICE_BUS_EXTENDER, 0x802, METHOD_BUFFERED, FILE_WRITE_DATA);
constexpr DWORD kIoctlVigemCheckVersion =
    CTL_CODE(FILE_DEVICE_BUS_EXTENDER, 0x803, METHOD_BUFFERED, FILE_WRITE_DATA);
constexpr DWORD kIoctlVigemWaitDeviceReady =
    CTL_CODE(FILE_DEVICE_BUS_EXTENDER, 0x804, METHOD_BUFFERED, FILE_WRITE_DATA);
constexpr DWORD kIoctlXusbSubmitReport =
    CTL_CODE(FILE_DEVICE_BUS_EXTENDER, 0xA02, METHOD_BUFFERED, FILE_WRITE_DATA);

struct VigemCheckVersion {
    ULONG Size;
    ULONG Version;
};

struct VigemPluginTarget {
    ULONG Size;
    ULONG SerialNo;
    ULONG TargetType; // 0 = Xbox360Wired
    USHORT VendorId;
    USHORT ProductId;
};

struct VigemUnplugTarget {
    ULONG Size;
    ULONG SerialNo;
};

struct VigemWaitDeviceReady {
    ULONG Size;
    ULONG SerialNo;
};

std::uint16_t ReadLe16(const std::uint8_t* p) {
    return static_cast<std::uint16_t>(p[0] | (static_cast<std::uint16_t>(p[1]) << 8));
}

std::int16_t ReadBe16S(const std::uint8_t* p) {
    return static_cast<std::int16_t>((static_cast<std::uint16_t>(p[0]) << 8) | p[1]);
}

std::uint32_t ReadLe32(const std::uint8_t* p) {
    return static_cast<std::uint32_t>(p[0]) |
           (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) |
           (static_cast<std::uint32_t>(p[3]) << 24);
}

#pragma pack(push, 1)
struct XusbReport {
    std::uint16_t buttons = 0;
    std::uint8_t left_trigger = 0;
    std::uint8_t right_trigger = 0;
    std::int16_t thumb_lx = 0;
    std::int16_t thumb_ly = 0;
    std::int16_t thumb_rx = 0;
    std::int16_t thumb_ry = 0;
};
#pragma pack(pop)

struct XusbSubmitReport {
    ULONG Size;
    ULONG SerialNo;
    XusbReport Report;
};

using PVigemClient = void*;
using PVigemTarget = void*;
using FnAlloc = PVigemClient(__stdcall*)();
using FnFree = void(__stdcall*)(PVigemClient);
using FnConnect = std::uint32_t(__stdcall*)(PVigemClient);
using FnDisconnect = void(__stdcall*)(PVigemClient);
using FnX360Alloc = PVigemTarget(__stdcall*)();
using FnTargetFree = void(__stdcall*)(PVigemTarget);
using FnTargetAdd = std::uint32_t(__stdcall*)(PVigemClient, PVigemTarget);
using FnTargetRemove = std::uint32_t(__stdcall*)(PVigemClient, PVigemTarget);
using FnX360Update = std::uint32_t(__stdcall*)(PVigemClient, PVigemTarget, XusbReport);
using FnX360Notify = void(__stdcall*)(PVigemClient, PVigemTarget, UCHAR, UCHAR, UCHAR, void*);
using FnX360RegisterNotify = std::uint32_t(__stdcall*)(PVigemClient, PVigemTarget, FnX360Notify, void*);

std::uint16_t MapMoonlightButtonsToXusb(std::uint32_t nv_flags) {
    // Moonlight NV button flags map bit-for-bit on the lower 16 bits for Xbox 360 except minor order;
    // preserve exact standard XUSB bitmask mapping.
    std::uint16_t w = 0;
    if (nv_flags & 0x0001u) w |= 0x0001u; // DPAD_UP
    if (nv_flags & 0x0002u) w |= 0x0002u; // DPAD_DOWN
    if (nv_flags & 0x0004u) w |= 0x0004u; // DPAD_LEFT
    if (nv_flags & 0x0008u) w |= 0x0008u; // DPAD_RIGHT
    if (nv_flags & 0x0010u) w |= 0x0010u; // START
    if (nv_flags & 0x0020u) w |= 0x0020u; // BACK
    if (nv_flags & 0x0040u) w |= 0x0040u; // LEFT_THUMB
    if (nv_flags & 0x0080u) w |= 0x0080u; // RIGHT_THUMB
    if (nv_flags & 0x0100u) w |= 0x0100u; // LB
    if (nv_flags & 0x0200u) w |= 0x0200u; // RB
    if (nv_flags & 0x0400u) w |= 0x0400u; // GUIDE
    if (nv_flags & 0x1000u) w |= 0x1000u; // A
    if (nv_flags & 0x2000u) w |= 0x2000u; // B
    if (nv_flags & 0x4000u) w |= 0x4000u; // X
    if (nv_flags & 0x8000u) w |= 0x8000u; // Y
    return w;
}

void SyncThreadToInputDesktop() {
    HDESK desk = OpenInputDesktop(0, FALSE, GENERIC_ALL);
    if (!desk) {
        desk = OpenInputDesktop(0, FALSE, DESKTOP_WRITEOBJECTS | DESKTOP_READOBJECTS | DESKTOP_SWITCHDESKTOP);
    }
    if (!desk) {
        desk = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
    }
    if (desk) {
        SetThreadDesktop(desk);
        CloseDesktop(desk);
    }
}

bool IsActiveInputDesktopNonDefault() {
    HDESK desk = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
    if (!desk) {
        // UAC / Winlogon often denies DESKTOP_READOBJECTS to non-System desktop queries.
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

std::uint64_t NowInputSteadyMs() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

void SendInputReliable(INPUT& in) {
    if (SendInput(1, &in, sizeof(INPUT)) == 0) {
        SyncThreadToInputDesktop();
        (void)SendInput(1, &in, sizeof(INPUT));
    }
}

} // namespace

struct WinInputInjector::Impl {
    RumbleCallback on_rumble;
    HANDLE bus_handle = INVALID_HANDLE_VALUE;
    ULONG direct_serial = 1;
    bool direct_pad_plugged = false;
    std::array<std::chrono::steady_clock::time_point, 4> btn_down_time{};
    std::array<bool, 4> btn_is_down{};
    mutable std::mutex cursor_mu;
    ObservedCursorSnapshot observed_cursor{};
    bool has_tracked_fallback_pos = false;
    int tracked_x = 0;
    int tracked_y = 0;

    HMODULE vigem_dll = nullptr;
    PVigemClient vigem_client = nullptr;
    PVigemTarget x360_pad = nullptr;

    FnAlloc fn_alloc = nullptr;
    FnFree fn_free = nullptr;
    FnConnect fn_connect = nullptr;
    FnDisconnect fn_disconnect = nullptr;
    FnX360Alloc fn_x360_alloc = nullptr;
    FnTargetFree fn_target_free = nullptr;
    FnTargetAdd fn_target_add = nullptr;
    FnTargetRemove fn_target_remove = nullptr;
    FnX360Update fn_x360_update = nullptr;
    FnX360RegisterNotify fn_x360_register_notify = nullptr;

    static void __stdcall OnX360Notification(PVigemClient, PVigemTarget, UCHAR large_motor,
                                             UCHAR small_motor, UCHAR, void* user_data) {
        auto* self = static_cast<Impl*>(user_data);
        if (self && self->on_rumble) {
            self->on_rumble(0, static_cast<std::uint16_t>(large_motor) * 257u,
                            static_cast<std::uint16_t>(small_motor) * 257u);
        }
    }

    bool TryOpenDirectViGEmBus() {
        HDEVINFO devs = SetupDiGetClassDevsW(
            &kViGemBusInterfaceGuid, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
        if (devs == INVALID_HANDLE_VALUE) {
            return false;
        }
        SP_DEVICE_INTERFACE_DATA if_data{};
        if_data.cbSize = sizeof(if_data);
        for (DWORD i = 0; SetupDiEnumDeviceInterfaces(devs, nullptr, &kViGemBusInterfaceGuid, i, &if_data); ++i) {
            DWORD needed = 0;
            SetupDiGetDeviceInterfaceDetailW(devs, &if_data, nullptr, 0, &needed, nullptr);
            if (needed == 0) {
                continue;
            }
            std::vector<std::uint8_t> buf(needed, 0);
            auto* detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(buf.data());
            detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
            if (!SetupDiGetDeviceInterfaceDetailW(devs, &if_data, detail, needed, &needed, nullptr)) {
                continue;
            }
            HANDLE h = CreateFileW(detail->DevicePath, GENERIC_READ | GENERIC_WRITE,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                   FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h == nullptr || h == INVALID_HANDLE_VALUE) {
                continue;
            }
            VigemCheckVersion ver{sizeof(VigemCheckVersion), kVigemCommonVersion};
            DWORD br = 0;
            if (!DeviceIoControl(h, kIoctlVigemCheckVersion, &ver, sizeof(ver), nullptr, 0, &br, nullptr)) {
                CloseHandle(h);
                continue;
            }
            bool plugged = false;
            for (ULONG serial = 1; serial <= 4; ++serial) {
                VigemPluginTarget plug{sizeof(VigemPluginTarget), serial, 0, 0x045Eu, 0x028Eu};
                if (DeviceIoControl(h, kIoctlVigemPluginTarget, &plug, sizeof(plug), nullptr, 0, &br, nullptr)) {
                    VigemWaitDeviceReady wr{sizeof(VigemWaitDeviceReady), serial};
                    DeviceIoControl(h, kIoctlVigemWaitDeviceReady, &wr, sizeof(wr), nullptr, 0, &br, nullptr);
                    direct_serial = serial;
                    plugged = true;
                    break;
                }
            }
            if (plugged) {
                bus_handle = h;
                direct_pad_plugged = true;
                SetupDiDestroyDeviceInfoList(devs);
                log::Info("host", "ViGEmBus direct virtual Xbox 360 controller attached (serial={}).", direct_serial);
                return true;
            }
            CloseHandle(h);
        }
        SetupDiDestroyDeviceInfoList(devs);
        return false;
    }

    void TryLoadViGEm() {
        if (TryOpenDirectViGEmBus()) {
            return;
        }
        const wchar_t* candidates[] = {
            L"ViGEmClient.dll",
            L"C:\\Program Files\\ViGEm Bus Driver\\ViGEmClient.dll",
            L"C:\\Program Files\\Apollo\\ViGEmClient.dll",
            L"C:\\Program Files\\Sunshine\\ViGEmClient.dll",
        };
        for (const wchar_t* path : candidates) {
            vigem_dll = LoadLibraryW(path);
            if (vigem_dll) {
                break;
            }
        }
        if (!vigem_dll) {
            return;
        }
        fn_alloc = reinterpret_cast<FnAlloc>(GetProcAddress(vigem_dll, "vigem_alloc"));
        fn_free = reinterpret_cast<FnFree>(GetProcAddress(vigem_dll, "vigem_free"));
        fn_connect = reinterpret_cast<FnConnect>(GetProcAddress(vigem_dll, "vigem_connect"));
        fn_disconnect = reinterpret_cast<FnDisconnect>(GetProcAddress(vigem_dll, "vigem_disconnect"));
        fn_x360_alloc = reinterpret_cast<FnX360Alloc>(GetProcAddress(vigem_dll, "vigem_target_x360_alloc"));
        fn_target_free = reinterpret_cast<FnTargetFree>(GetProcAddress(vigem_dll, "vigem_target_free"));
        fn_target_add = reinterpret_cast<FnTargetAdd>(GetProcAddress(vigem_dll, "vigem_target_add"));
        fn_target_remove = reinterpret_cast<FnTargetRemove>(GetProcAddress(vigem_dll, "vigem_target_remove"));
        fn_x360_update = reinterpret_cast<FnX360Update>(GetProcAddress(vigem_dll, "vigem_target_x360_update"));
        fn_x360_register_notify =
            reinterpret_cast<FnX360RegisterNotify>(GetProcAddress(vigem_dll, "vigem_target_x360_register_notification"));

        if (!fn_alloc || !fn_connect || !fn_x360_alloc || !fn_target_add || !fn_x360_update) {
            FreeLibrary(vigem_dll);
            vigem_dll = nullptr;
            return;
        }
        vigem_client = fn_alloc();
        if (!vigem_client || fn_connect(vigem_client) != 0x20000000u) { // VIGEM_ERROR_NONE
            if (vigem_client && fn_free) {
                fn_free(vigem_client);
            }
            vigem_client = nullptr;
            FreeLibrary(vigem_dll);
            vigem_dll = nullptr;
            return;
        }
        x360_pad = fn_x360_alloc();
        if (!x360_pad || fn_target_add(vigem_client, x360_pad) != 0x20000000u) {
            if (x360_pad && fn_target_free) {
                fn_target_free(x360_pad);
            }
            x360_pad = nullptr;
            return;
        }
        if (fn_x360_register_notify) {
            (void)fn_x360_register_notify(vigem_client, x360_pad, &Impl::OnX360Notification, this);
        }
        log::Info("host", "ViGEmBus virtual Xbox 360 controller attached.");
    }

    void CloseViGEm() {
        if (bus_handle != INVALID_HANDLE_VALUE) {
            if (direct_pad_plugged) {
                VigemUnplugTarget unplug{sizeof(VigemUnplugTarget), direct_serial};
                DWORD br = 0;
                DeviceIoControl(bus_handle, kIoctlVigemUnplugTarget, &unplug, sizeof(unplug), nullptr, 0, &br, nullptr);
                direct_pad_plugged = false;
            }
            CloseHandle(bus_handle);
            bus_handle = INVALID_HANDLE_VALUE;
        }
        if (vigem_client && x360_pad) {
            if (fn_target_remove) fn_target_remove(vigem_client, x360_pad);
            if (fn_target_free) fn_target_free(x360_pad);
            x360_pad = nullptr;
        }
        if (vigem_client) {
            if (fn_disconnect) fn_disconnect(vigem_client);
            if (fn_free) fn_free(vigem_client);
            vigem_client = nullptr;
        }
        if (vigem_dll) {
            FreeLibrary(vigem_dll);
            vigem_dll = nullptr;
        }
    }

    ObservedCursorSnapshot ObserveAfterMouseInput(bool has_abs_pos,
                                                    int abs_x,
                                                    int abs_y,
                                                    int rel_dx,
                                                    int rel_dy) {
        const bool non_default = IsActiveInputDesktopNonDefault();
        if (non_default) {
            SyncThreadToInputDesktop();
        }
        POINT pt{};
        const bool pt_ok = (GetPhysicalCursorPos(&pt) != FALSE) || (GetCursorPos(&pt) != FALSE);
        CURSORINFO ci{};
        ci.cbSize = sizeof(ci);
        const bool ci_ok = (GetCursorInfo(&ci) != FALSE);

        const int prim_w = std::max(1, GetSystemMetrics(SM_CXSCREEN));
        const int prim_h = std::max(1, GetSystemMetrics(SM_CYSCREEN));

        std::lock_guard lock(cursor_mu);
        if (pt_ok) {
            tracked_x = static_cast<int>(pt.x);
            tracked_y = static_cast<int>(pt.y);
            has_tracked_fallback_pos = true;
        } else if (has_abs_pos) {
            tracked_x = std::clamp(abs_x, 0, prim_w - 1);
            tracked_y = std::clamp(abs_y, 0, prim_h - 1);
            has_tracked_fallback_pos = true;
        } else if (rel_dx != 0 || rel_dy != 0) {
            if (!has_tracked_fallback_pos) {
                tracked_x = prim_w / 2;
                tracked_y = prim_h / 2;
                has_tracked_fallback_pos = true;
            }
            tracked_x = std::clamp(tracked_x + rel_dx, 0, prim_w - 1);
            tracked_y = std::clamp(tracked_y + rel_dy, 0, prim_h - 1);
        }

        ObservedCursorSnapshot snap;
        snap.updated_ms = NowInputSteadyMs();
        snap.pos_valid = pt_ok || has_tracked_fallback_pos;
        snap.x = pt_ok ? static_cast<int>(pt.x) : tracked_x;
        snap.y = pt_ok ? static_cast<int>(pt.y) : tracked_y;
        snap.non_default_desktop = non_default;
        snap.ci_ok = ci_ok;
        snap.win32_showing = ci_ok && ((ci.flags & CURSOR_SHOWING) != 0);
        snap.has_hcursor = ci_ok && (ci.hCursor != nullptr);
        observed_cursor = snap;
        return snap;
    }
};

WinInputInjector::WinInputInjector(RumbleCallback on_rumble) : impl_(std::make_unique<Impl>()) {
    impl_->on_rumble = std::move(on_rumble);
}

WinInputInjector::~WinInputInjector() {
    Shutdown();
}

void WinInputInjector::Initialize() {
    impl_->TryLoadViGEm();
    POINT pt{};
    const int prim_w = std::max(1, GetSystemMetrics(SM_CXSCREEN));
    const int prim_h = std::max(1, GetSystemMetrics(SM_CYSCREEN));
    if (GetCursorPos(&pt) &&
        (pt.x <= 1 || pt.x >= prim_w - 2 || pt.y <= 1 || pt.y >= prim_h - 2)) {
        SetCursorPos(prim_w / 2, prim_h / 2);
    }
}

void WinInputInjector::Shutdown() {
    if (impl_) {
        impl_->CloseViGEm();
    }
}

ObservedCursorSnapshot WinInputInjector::LatestObservedCursor() const {
    if (!impl_) {
        return {};
    }
    std::lock_guard lock(impl_->cursor_mu);
    return impl_->observed_cursor;
}

bool WinInputInjector::HasViGEm() const {
    return impl_ &&
           ((impl_->bus_handle != INVALID_HANDLE_VALUE && impl_->direct_pad_plugged) ||
            (impl_->vigem_client != nullptr && impl_->x360_pad != nullptr));
}

void WinInputInjector::InjectInputPacket(std::span<const std::uint8_t> packet) {
    if (packet.size() < 8) {
        return;
    }
    const std::uint32_t inner_type = ReadLe32(packet.data() + 4);
    const std::uint8_t* p = packet.data() + 8;
    const std::size_t rem = packet.size() - 8;

    // 0x00000007: relative mouse move (int16 dx, int16 dy BE)
    if (inner_type == 0x00000007u && rem >= 4) {
        const std::int16_t dx = ReadBe16S(p);
        const std::int16_t dy = ReadBe16S(p + 2);
        INPUT in{};
        in.type = INPUT_MOUSE;
        in.mi.dx = dx;
        in.mi.dy = dy;
        in.mi.dwFlags = MOUSEEVENTF_MOVE;
        SendInputReliable(in);
        (void)impl_->ObserveAfterMouseInput(false, 0, 0, dx, dy);
        return;
    }

    // 0x00000005: absolute mouse (int16 x, int16 y, 2B pad, int16 ref_w, int16 ref_h BE)
    if (inner_type == 0x00000005u && rem >= 10) {
        const std::int16_t raw_x = ReadBe16S(p);
        const std::int16_t raw_y = ReadBe16S(p + 2);
        const int rw = std::max<int>(1, static_cast<int>(ReadBe16S(p + 6)));
        const int rh = std::max<int>(1, static_cast<int>(ReadBe16S(p + 8)));
        const int cx = std::clamp(static_cast<int>(raw_x), 0, rw - 1);
        const int cy = std::clamp(static_cast<int>(raw_y), 0, rh - 1);
        const double nx = static_cast<double>(cx) / static_cast<double>(std::max(1, rw - 1));
        const double ny = static_cast<double>(cy) / static_cast<double>(std::max(1, rh - 1));

        const int prim_w = std::max(1, GetSystemMetrics(SM_CXSCREEN));
        const int prim_h = std::max(1, GetSystemMetrics(SM_CYSCREEN));
        const int virt_x = GetSystemMetrics(SM_XVIRTUALSCREEN);
        const int virt_y = GetSystemMetrics(SM_YVIRTUALSCREEN);
        const int virt_w = std::max(1, GetSystemMetrics(SM_CXVIRTUALSCREEN));
        const int virt_h = std::max(1, GetSystemMetrics(SM_CYVIRTUALSCREEN));
        const bool multi_mon = (virt_w != prim_w || virt_h != prim_h || virt_x != 0 || virt_y != 0);

        const int px_int = static_cast<int>(nx * static_cast<double>(prim_w));
        const int py_int = static_cast<int>(ny * static_cast<double>(prim_h));

        INPUT in{};
        in.type = INPUT_MOUSE;
        if (multi_mon) {
            const double px = nx * static_cast<double>(prim_w);
            const double py = ny * static_cast<double>(prim_h);
            in.mi.dx = static_cast<LONG>(std::clamp(((px - virt_x) / static_cast<double>(virt_w)) * 65535.0, 0.0, 65535.0));
            in.mi.dy = static_cast<LONG>(std::clamp(((py - virt_y) / static_cast<double>(virt_h)) * 65535.0, 0.0, 65535.0));
            in.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
        } else {
            in.mi.dx = static_cast<LONG>(std::clamp(nx * 65535.0, 0.0, 65535.0));
            in.mi.dy = static_cast<LONG>(std::clamp(ny * 65535.0, 0.0, 65535.0));
            in.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE;
        }
        SendInputReliable(in);
        (void)impl_->ObserveAfterMouseInput(true, px_int, py_int, 0, 0);
        return;
    }

    // 0x00000008 (press) / 0x00000009 (release): button byte (1=left, 2=mid, 3=right)
    if ((inner_type == 0x00000008u || inner_type == 0x00000009u) && rem >= 1) {
        const bool down = (inner_type == 0x00000008u);
        const std::uint8_t btn = p[0];
        if (btn >= 1 && btn <= 3) {
            if (down) {
                impl_->btn_down_time[btn] = std::chrono::steady_clock::now();
                impl_->btn_is_down[btn] = true;
            } else {
                if (impl_->btn_is_down[btn]) {
                    const auto held = std::chrono::steady_clock::now() - impl_->btn_down_time[btn];
                    constexpr auto kMinClickHold = std::chrono::milliseconds(20);
                    if (held < kMinClickHold) {
                        std::this_thread::sleep_for(kMinClickHold - held);
                    }
                    impl_->btn_is_down[btn] = false;
                }
            }
        }
        INPUT in{};
        in.type = INPUT_MOUSE;
        if (btn == 1) in.mi.dwFlags = down ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP;
        else if (btn == 2) in.mi.dwFlags = down ? MOUSEEVENTF_MIDDLEDOWN : MOUSEEVENTF_MIDDLEUP;
        else if (btn == 3) in.mi.dwFlags = down ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP;
        if (in.mi.dwFlags != 0) {
            SendInputReliable(in);
            (void)impl_->ObserveAfterMouseInput(false, 0, 0, 0, 0);
        }
        return;
    }

    // 0x0000000A: vertical scroll
    if (inner_type == 0x0000000Au && rem >= 2) {
        INPUT in{};
        in.type = INPUT_MOUSE;
        in.mi.mouseData = static_cast<DWORD>(static_cast<std::int32_t>(ReadBe16S(p)));
        in.mi.dwFlags = MOUSEEVENTF_WHEEL;
        SendInputReliable(in);
        (void)impl_->ObserveAfterMouseInput(false, 0, 0, 0, 0);
        return;
    }

    // 0x00000003 (key down) / 0x00000004 (key up)
    if ((inner_type == 0x00000003u || inner_type == 0x00000004u) && rem >= 3) {
        const bool up = (inner_type == 0x00000004u);
        const WORD vk = static_cast<WORD>(ReadLe16(p + 1) & 0xFFu);
        DWORD flags = up ? KEYEVENTF_KEYUP : 0;
        switch (vk) {
        case VK_RMENU:
        case VK_RCONTROL:
        case VK_INSERT:
        case VK_DELETE:
        case VK_HOME:
        case VK_END:
        case VK_PRIOR:
        case VK_NEXT:
        case VK_LEFT:
        case VK_UP:
        case VK_RIGHT:
        case VK_DOWN:
        case VK_LWIN:
        case VK_RWIN:
        case VK_APPS:
        case VK_DIVIDE:
        case VK_NUMLOCK:
        case VK_SNAPSHOT:
        case VK_CANCEL:
            flags |= KEYEVENTF_EXTENDEDKEY;
            break;
        default:
            break;
        }
        INPUT in{};
        in.type = INPUT_KEYBOARD;
        in.ki.wVk = vk;
        in.ki.wScan = static_cast<WORD>(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC));
        in.ki.dwFlags = flags;
        SendInputReliable(in);
        return;
    }

    // 0x0000000C: Moonlight multi-controller state packet (payload length = 30)
    if (inner_type == 0x0000000Cu && rem >= 26 && HasViGEm()) {
        // After skipping 4B length prefix + 4B magic (bytes [0..7]):
        // p[0..1]=headerB(0x001A), p[2..3]=ctrl_num, p[4..5]=mask, p[6..7]=midB(0x0014),
        // p[8..9]=buttonFlagsLow(LE), p[10]=LT, p[11]=RT,
        // p[12..13]=LX(LE), p[14..15]=LY(LE), p[16..17]=RX(LE), p[18..19]=RY(LE),
        // p[20..21]=tailA, p[22..23]=buttonFlagsHigh(LE)
        const std::uint32_t btn_low = ReadLe16(p + 8);
        const std::uint32_t btn_high = ReadLe16(p + 22);
        const std::uint32_t btn_flags = btn_low | (btn_high << 16);
        XusbReport rep{};
        rep.buttons = MapMoonlightButtonsToXusb(btn_flags);
        rep.left_trigger = p[10];
        rep.right_trigger = p[11];
        rep.thumb_lx = static_cast<std::int16_t>(ReadLe16(p + 12));
        rep.thumb_ly = static_cast<std::int16_t>(ReadLe16(p + 14));
        rep.thumb_rx = static_cast<std::int16_t>(ReadLe16(p + 16));
        rep.thumb_ry = static_cast<std::int16_t>(ReadLe16(p + 18));
        if (impl_->bus_handle != INVALID_HANDLE_VALUE && impl_->direct_pad_plugged) {
            XusbSubmitReport sub{sizeof(XusbSubmitReport), impl_->direct_serial, rep};
            DWORD br = 0;
            DeviceIoControl(impl_->bus_handle, kIoctlXusbSubmitReport, &sub, sizeof(sub), nullptr, 0, &br, nullptr);
        } else if (impl_->fn_x360_update) {
            impl_->fn_x360_update(impl_->vigem_client, impl_->x360_pad, rep);
        }
    }
}

} // namespace den::host
