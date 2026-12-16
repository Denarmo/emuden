// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "den/host/input_inject_win.h"

#include <windows.h>

#include <algorithm>
#include <cstring>
#include <filesystem>

#include "den/base/log.h"

namespace den::host {

namespace {

std::uint16_t ReadLe16(const std::uint8_t* p) {
    return static_cast<std::uint16_t>(p[0] | (static_cast<std::uint16_t>(p[1]) << 8));
}

std::int16_t ReadBe16S(const std::uint8_t* p) {
    return static_cast<std::int16_t>((static_cast<std::uint16_t>(p[0]) << 8) | p[1]);
}

std::uint32_t ReadBe32(const std::uint8_t* p) {
    return (static_cast<std::uint32_t>(p[0]) << 24) |
           (static_cast<std::uint32_t>(p[1]) << 16) |
           (static_cast<std::uint32_t>(p[2]) << 8) |
           static_cast<std::uint32_t>(p[3]);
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

} // namespace

struct WinInputInjector::Impl {
    RumbleCallback on_rumble;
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

    void TryLoadViGEm() {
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
        log::Info("host", "ViGEmBus virtual Xbox 360 controller attached.");
    }

    void CloseViGEm() {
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
};

WinInputInjector::WinInputInjector(RumbleCallback on_rumble) : impl_(std::make_unique<Impl>()) {
    impl_->on_rumble = std::move(on_rumble);
}

WinInputInjector::~WinInputInjector() {
    Shutdown();
}

void WinInputInjector::Initialize() {
    impl_->TryLoadViGEm();
}

void WinInputInjector::Shutdown() {
    if (impl_) {
        impl_->CloseViGEm();
    }
}

bool WinInputInjector::HasViGEm() const {
    return impl_ && impl_->vigem_client != nullptr && impl_->x360_pad != nullptr;
}

void WinInputInjector::InjectInputPacket(std::span<const std::uint8_t> packet) {
    if (packet.size() < 8) {
        return;
    }
    const std::uint32_t inner_type = ReadBe32(packet.data() + 4);
    const std::uint8_t* p = packet.data() + 8;
    const std::size_t rem = packet.size() - 8;

    // 0x00000007: relative mouse move (int16 dx, int16 dy BE)
    if (inner_type == 0x00000007u && rem >= 4) {
        INPUT in{};
        in.type = INPUT_MOUSE;
        in.mi.dx = ReadBe16S(p);
        in.mi.dy = ReadBe16S(p + 2);
        in.mi.dwFlags = MOUSEEVENTF_MOVE;
        SendInput(1, &in, sizeof(INPUT));
        return;
    }

    // 0x00000005: absolute mouse (int16 x, int16 y, 2B pad, int16 ref_w, int16 ref_h BE)
    if (inner_type == 0x00000005u && rem >= 10) {
        const std::int16_t x = ReadBe16S(p);
        const std::int16_t y = ReadBe16S(p + 2);
        const std::int16_t rw = std::max<std::int16_t>(1, ReadBe16S(p + 6));
        const std::int16_t rh = std::max<std::int16_t>(1, ReadBe16S(p + 8));
        INPUT in{};
        in.type = INPUT_MOUSE;
        in.mi.dx = static_cast<LONG>((static_cast<double>(x) / rw) * 65535.0);
        in.mi.dy = static_cast<LONG>((static_cast<double>(y) / rh) * 65535.0);
        in.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE;
        SendInput(1, &in, sizeof(INPUT));
        return;
    }

    // 0x00000008 (press) / 0x00000009 (release): button byte (1=left, 2=mid, 3=right)
    if ((inner_type == 0x00000008u || inner_type == 0x00000009u) && rem >= 1) {
        const bool down = (inner_type == 0x00000008u);
        const std::uint8_t btn = p[0];
        INPUT in{};
        in.type = INPUT_MOUSE;
        if (btn == 1) in.mi.dwFlags = down ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP;
        else if (btn == 2) in.mi.dwFlags = down ? MOUSEEVENTF_MIDDLEDOWN : MOUSEEVENTF_MIDDLEUP;
        else if (btn == 3) in.mi.dwFlags = down ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP;
        if (in.mi.dwFlags != 0) {
            SendInput(1, &in, sizeof(INPUT));
        }
        return;
    }

    // 0x0000000A: vertical scroll
    if (inner_type == 0x0000000Au && rem >= 2) {
        INPUT in{};
        in.type = INPUT_MOUSE;
        in.mi.mouseData = static_cast<DWORD>(static_cast<std::int32_t>(ReadBe16S(p)));
        in.mi.dwFlags = MOUSEEVENTF_WHEEL;
        SendInput(1, &in, sizeof(INPUT));
        return;
    }

    // 0x00000003 (key down) / 0x00000004 (key up)
    if ((inner_type == 0x00000003u || inner_type == 0x00000004u) && rem >= 2) {
        const bool up = (inner_type == 0x00000004u);
        const std::uint16_t vk = static_cast<std::uint16_t>(p[0] | (static_cast<std::uint16_t>(p[1]) << 8));
        INPUT in{};
        in.type = INPUT_KEYBOARD;
        in.ki.wVk = static_cast<WORD>(vk & 0xFFu);
        in.ki.dwFlags = up ? KEYEVENTF_KEYUP : 0;
        SendInput(1, &in, sizeof(INPUT));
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
        impl_->fn_x360_update(impl_->vigem_client, impl_->x360_pad, rep);
    }
}

} // namespace den::host
