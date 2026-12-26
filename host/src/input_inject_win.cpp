// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "den/host/input_inject_win.h"

#include <windows.h>
#include <objbase.h>
#include <ole2.h>
#include <oleauto.h>
#include <UIAutomationClient.h>
#include <setupapi.h>
#include <winioctl.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <filesystem>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

#include "den/base/log.h"

namespace den::host {

using Microsoft::WRL::ComPtr;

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

float ReadLeFloat(const std::uint8_t* p) {
    const std::uint32_t bits = ReadLe32(p);
    float out = 0.0f;
    std::memcpy(&out, &bits, sizeof(out));
    return out;
}

std::string WideToUtf8Small(const wchar_t* s) {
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

bool AsciiEqualsInsensitive(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

bool RectsDifferSignificantly(const streaming::TextInputFocusEvent& a,
                              const streaming::TextInputFocusEvent& b) {
    if (a.active != b.active || a.has_rect != b.has_rect ||
        a.is_password != b.is_password || a.focus_seq != b.focus_seq) {
        return true;
    }
    constexpr float kEps = 0.008f;
    return std::fabs(a.norm_left - b.norm_left) > kEps ||
           std::fabs(a.norm_top - b.norm_top) > kEps ||
           std::fabs(a.norm_right - b.norm_right) > kEps ||
           std::fabs(a.norm_bottom - b.norm_bottom) > kEps;
}

bool IsActiveInputDesktopNonDefault();
bool EnsureThreadOnActiveInputDesktop(bool force = false);

bool TapWindowMatchesForeground(int tap_x, int tap_y, HWND fg_hwnd) {
    if (!fg_hwnd) {
        return false;
    }
    HWND hit = WindowFromPoint(POINT{tap_x, tap_y});
    if (!hit) {
        return false;
    }
    HWND hit_root = GetAncestor(hit, GA_ROOT);
    if (!hit_root) {
        hit_root = hit;
    }
    HWND fg_root = GetAncestor(fg_hwnd, GA_ROOT);
    if (!fg_root) {
        fg_root = fg_hwnd;
    }
    return hit_root == fg_root || GetWindow(hit_root, GW_OWNER) == fg_root;
}

class WinTextInputTracker {
public:
    WinTextInputTracker() = default;
    ~WinTextInputTracker() {
        Stop();
    }

    void Start(TextInputStateCallback cb, std::function<ScreenRect()> get_monitor) {
        Stop();
        if (!cb) {
            return;
        }
        callback_ = std::move(cb);
        get_monitor_ = std::move(get_monitor);
        stop_.store(false, std::memory_order_release);
        thread_ = std::thread(&WinTextInputTracker::Run, this);
    }

    void Stop() {
        {
            std::lock_guard lock(mu_);
            stop_.store(true, std::memory_order_release);
        }
        cv_.notify_all();
        if (thread_.joinable()) {
            thread_.join();
        }
        callback_ = {};
        get_monitor_ = {};
    }

    void NotifyTouchUp(int screen_x, int screen_y) {
        if (stop_.load(std::memory_order_acquire) || !callback_) {
            return;
        }
        {
            std::lock_guard lock(mu_);
            pending_tap_ = true;
            tap_step_ = 0;
            tap_x_ = screen_x;
            tap_y_ = screen_y;
            tap_time_ = std::chrono::steady_clock::now();
            ++tap_gen_;
        }
        cv_.notify_one();
    }

private:
    static bool ReadBoolProp(IUIAutomationElement* el, PROPERTYID prop_id, bool cached) {
        VARIANT v;
        VariantInit(&v);
        const HRESULT hr = cached ? el->GetCachedPropertyValue(prop_id, &v)
                                  : el->GetCurrentPropertyValue(prop_id, &v);
        bool result = false;
        if (SUCCEEDED(hr) && v.vt == VT_BOOL) {
            result = (v.boolVal != VARIANT_FALSE);
        }
        VariantClear(&v);
        return result;
    }

    static long ReadLongProp(IUIAutomationElement* el, PROPERTYID prop_id, bool cached) {
        VARIANT v;
        VariantInit(&v);
        const HRESULT hr = cached ? el->GetCachedPropertyValue(prop_id, &v)
                                  : el->GetCurrentPropertyValue(prop_id, &v);
        long result = 0;
        if (SUCCEEDED(hr) && v.vt == VT_I4) {
            result = static_cast<long>(v.lVal);
        }
        VariantClear(&v);
        return result;
    }

    static std::string ReadStringProp(IUIAutomationElement* el, PROPERTYID prop_id, bool cached) {
        VARIANT v;
        VariantInit(&v);
        const HRESULT hr = cached ? el->GetCachedPropertyValue(prop_id, &v)
                                  : el->GetCurrentPropertyValue(prop_id, &v);
        std::string result;
        if (SUCCEEDED(hr) && v.vt == VT_BSTR && v.bstrVal) {
            result = WideToUtf8Small(v.bstrVal);
        }
        VariantClear(&v);
        return result;
    }

    static bool ReadRectProp(IUIAutomationElement* el, PROPERTYID prop_id, bool cached, ScreenRect& out) {
        VARIANT v;
        VariantInit(&v);
        const HRESULT hr = cached ? el->GetCachedPropertyValue(prop_id, &v)
                                  : el->GetCurrentPropertyValue(prop_id, &v);
        bool ok = false;
        if (SUCCEEDED(hr) && v.vt == (VT_ARRAY | VT_R8) && v.parray) {
            double* data = nullptr;
            LONG lb = 0, ub = -1;
            if (SUCCEEDED(SafeArrayGetLBound(v.parray, 1, &lb)) &&
                SUCCEEDED(SafeArrayGetUBound(v.parray, 1, &ub)) &&
                (ub - lb + 1) >= 4 &&
                SUCCEEDED(SafeArrayAccessData(v.parray, reinterpret_cast<void**>(&data))) && data) {
                const double w = data[2];
                const double h = data[3];
                if (w > 0.0 && h > 0.0) {
                    out.left = static_cast<int>(std::lround(data[0]));
                    out.top = static_cast<int>(std::lround(data[1]));
                    out.right = static_cast<int>(std::lround(data[0] + w));
                    out.bottom = static_cast<int>(std::lround(data[1] + h));
                    ok = true;
                }
                SafeArrayUnaccessData(v.parray);
            }
        }
        VariantClear(&v);
        return ok;
    }

    static bool ReadCaretRectFromUia(IUIAutomationElement* el, ScreenRect& out) {
        ComPtr<IUIAutomationTextPattern2> tp2;
        if (FAILED(el->GetCurrentPatternAs(UIA_TextPattern2Id, IID_PPV_ARGS(&tp2))) || !tp2) {
            return false;
        }
        BOOL is_active = FALSE;
        ComPtr<IUIAutomationTextRange> range;
        if (FAILED(tp2->GetCaretRange(&is_active, &range)) || !range) {
            return false;
        }
        SAFEARRAY* rects = nullptr;
        if (FAILED(range->GetBoundingRectangles(&rects)) || !rects) {
            return false;
        }
        bool ok = false;
        double* data = nullptr;
        LONG lb = 0, ub = -1;
        if (SUCCEEDED(SafeArrayGetLBound(rects, 1, &lb)) &&
            SUCCEEDED(SafeArrayGetUBound(rects, 1, &ub)) &&
            (ub - lb + 1) >= 4 &&
            SUCCEEDED(SafeArrayAccessData(rects, reinterpret_cast<void**>(&data))) && data) {
            if (data[2] >= 0.0 && data[3] > 0.0) {
                out.left = static_cast<int>(std::lround(data[0]));
                out.top = static_cast<int>(std::lround(data[1]));
                out.right = static_cast<int>(std::lround(data[0] + std::max(1.0, data[2])));
                out.bottom = static_cast<int>(std::lround(data[1] + data[3]));
                ok = true;
            }
            SafeArrayUnaccessData(rects);
        }
        SafeArrayDestroy(rects);
        return ok;
    }

    static bool TryExtractEditableElement(IUIAutomationElement* start_el,
                                          IUIAutomationCacheRequest* cache_req,
                                          IUIAutomationTreeWalker* walker,
                                          int max_parent_hops,
                                          bool require_kb_focus,
                                          DWORD required_pid,
                                          bool win32_caret,
                                          UiaFocusProps& out_props,
                                          ScreenRect& out_rect,
                                          bool& out_has_rect,
                                          ComPtr<IUIAutomationElement>& out_el) {
        if (!start_el || !cache_req) {
            return false;
        }
        ComPtr<IUIAutomationElement> cur = start_el;
        for (int hop = 0; hop <= max_parent_hops && cur; ++hop) {
            const long el_pid = ReadLongProp(cur.Get(), UIA_ProcessIdPropertyId, true);
            if (required_pid != 0 && el_pid != 0 && static_cast<DWORD>(el_pid) != required_pid) {
                return false;
            }
            UiaFocusProps props{};
            props.control_type = ReadLongProp(cur.Get(), UIA_ControlTypePropertyId, true);
            props.is_enabled = ReadBoolProp(cur.Get(), UIA_IsEnabledPropertyId, true) || win32_caret;
            props.is_password = ReadBoolProp(cur.Get(), UIA_IsPasswordPropertyId, true);
            props.has_value_pattern =
                ReadBoolProp(cur.Get(), UIA_IsValuePatternAvailablePropertyId, true);
            props.value_is_readonly =
                ReadBoolProp(cur.Get(), UIA_ValueIsReadOnlyPropertyId, true);
            props.has_text_edit_pattern =
                ReadBoolProp(cur.Get(), UIA_IsTextEditPatternAvailablePropertyId, true);
            props.has_text_pattern =
                ReadBoolProp(cur.Get(), UIA_IsTextPatternAvailablePropertyId, true);
            props.has_caret = win32_caret;
            props.class_name = ReadStringProp(cur.Get(), UIA_ClassNamePropertyId, true);
            props.aria_role = ReadStringProp(cur.Get(), UIA_AriaRolePropertyId, true);
            const bool has_kb_focus = ReadBoolProp(cur.Get(), UIA_HasKeyboardFocusPropertyId, true);

            if (IsEditableTextFocus(props) && (!require_kb_focus || has_kb_focus)) {
                out_props = std::move(props);
                out_has_rect =
                    ReadRectProp(cur.Get(), UIA_BoundingRectanglePropertyId, true, out_rect);
                out_el = cur;
                return true;
            }
            if (!walker || hop >= max_parent_hops) {
                break;
            }
            ComPtr<IUIAutomationElement> parent;
            if (FAILED(walker->GetParentElementBuildCache(cur.Get(), cache_req, &parent)) || !parent) {
                break;
            }
            cur = std::move(parent);
        }
        return false;
    }

    void Run() {
        while (!stop_.load(std::memory_order_acquire)) {
            bool needs_recycle = false;
            std::thread session_thread([&] {
                needs_recycle = RunSession();
            });
            session_thread.join();
            if (!needs_recycle || stop_.load(std::memory_order_acquire)) {
                break;
            }
            std::unique_lock lock(mu_);
            cv_.wait_for(lock, std::chrono::milliseconds(200), [&] {
                return stop_.load(std::memory_order_acquire);
            });
        }
    }

    bool RunSession() {
        bool needs_recycle = false;
        (void)EnsureThreadOnActiveInputDesktop(true);
        const HRESULT com_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        {
            ComPtr<IUIAutomation> uia;
            ComPtr<IUIAutomationCacheRequest> cache_req;
            ComPtr<IUIAutomationTreeWalker> walker;
            if (SUCCEEDED(CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER,
                                           IID_PPV_ARGS(&uia))) && uia) {
                ComPtr<IUIAutomation2> uia2;
                if (SUCCEEDED(uia.As(&uia2)) && uia2) {
                    uia2->put_ConnectionTimeout(250);
                    uia2->put_TransactionTimeout(250);
                }
                if (SUCCEEDED(uia->CreateCacheRequest(&cache_req)) && cache_req) {
                    cache_req->AddProperty(UIA_ControlTypePropertyId);
                    cache_req->AddProperty(UIA_IsEnabledPropertyId);
                    cache_req->AddProperty(UIA_IsPasswordPropertyId);
                    cache_req->AddProperty(UIA_BoundingRectanglePropertyId);
                    cache_req->AddProperty(UIA_IsValuePatternAvailablePropertyId);
                    cache_req->AddProperty(UIA_ValueIsReadOnlyPropertyId);
                    cache_req->AddProperty(UIA_IsTextEditPatternAvailablePropertyId);
                    cache_req->AddProperty(UIA_IsTextPatternAvailablePropertyId);
                    cache_req->AddProperty(UIA_ClassNamePropertyId);
                    cache_req->AddProperty(UIA_AriaRolePropertyId);
                    cache_req->AddProperty(UIA_HasKeyboardFocusPropertyId);
                    cache_req->AddProperty(UIA_ProcessIdPropertyId);
                    cache_req->put_TreeScope(TreeScope_Element);
                }
                (void)uia->get_ControlViewWalker(&walker);
            }

            static constexpr std::array<int, 3> kTapDelaysMs = {45, 140, 300};
            streaming::TextInputFocusEvent last_emitted{};
            std::uint16_t focus_seq = 0;
            std::uint64_t last_bumped_tap_gen = 0;
            DWORD last_active_pid = 0;
            bool has_last_active_point = false;
            int last_active_x = 0;
            int last_active_y = 0;

            while (!stop_.load(std::memory_order_acquire)) {
                bool user_triggered = false;
                bool is_final_tap_step = false;
                int tap_x = 0;
                int tap_y = 0;
                std::uint64_t seen_tap_gen = 0;
                {
                    std::unique_lock lock(mu_);
                    if (pending_tap_) {
                        const int delay_ms = kTapDelaysMs[std::min<int>(tap_step_, 2)];
                        const auto due = tap_time_ + std::chrono::milliseconds(delay_ms);
                        if (cv_.wait_until(lock, due, [&] { return stop_.load(std::memory_order_acquire); })) {
                            break;
                        }
                        tap_x = tap_x_;
                        tap_y = tap_y_;
                        user_triggered = true;
                        seen_tap_gen = tap_gen_;
                        ++tap_step_;
                        if (tap_step_ >= static_cast<int>(kTapDelaysMs.size())) {
                            pending_tap_ = false;
                            tap_step_ = 0;
                            is_final_tap_step = true;
                        }
                    } else if (last_emitted.active) {
                        cv_.wait_for(lock, std::chrono::milliseconds(250), [&] {
                            return stop_.load(std::memory_order_acquire) || pending_tap_;
                        });
                        if (stop_.load(std::memory_order_acquire)) {
                            break;
                        }
                        if (pending_tap_) {
                            continue;
                        }
                    } else {
                        cv_.wait(lock, [&] {
                            return stop_.load(std::memory_order_acquire) || pending_tap_;
                        });
                        if (stop_.load(std::memory_order_acquire)) {
                            break;
                        }
                        continue;
                    }
                }

                if (!EnsureThreadOnActiveInputDesktop(false)) {
                    // Thread desktop switch failed (e.g. ERROR_BUSY after Winlogon -> Default).
                    // Recycle onto a fresh thread with no UIA/COM desktop attachment.
                    needs_recycle = true;
                    break;
                }
                const ScreenRect monitor = get_monitor_ ? get_monitor_() : ScreenRect{};
                streaming::TextInputFocusEvent cur{};
                cur.focus_seq = focus_seq;
                cur.user_triggered = user_triggered;
                bool have_elem_rect = false;
                ScreenRect elem_rect{};
                HWND fg_hwnd = GetForegroundWindow();
                DWORD fg_pid = 0;
                if (fg_hwnd) {
                    GetWindowThreadProcessId(fg_hwnd, &fg_pid);
                }

                {
                    const bool allow_match =
                        !user_triggered || TapWindowMatchesForeground(tap_x, tap_y, fg_hwnd);

                    if (allow_match) {
                        GUITHREADINFO gti{};
                        gti.cbSize = sizeof(gti);
                        const bool gti_ok = (GetGUIThreadInfo(0, &gti) != FALSE);
                        const bool win32_caret =
                            gti_ok && gti.hwndCaret != nullptr && IsWindow(gti.hwndCaret);
                        ScreenRect win32_caret_rect{};
                        bool has_win32_caret_rect = false;
                        if (win32_caret && gti.rcCaret.bottom > gti.rcCaret.top) {
                            POINT pts[2] = {
                                {gti.rcCaret.left, gti.rcCaret.top},
                                {gti.rcCaret.right, gti.rcCaret.bottom},
                            };
                            MapWindowPoints(gti.hwndCaret, HWND_DESKTOP, pts, 2);
                            win32_caret_rect = {pts[0].x, pts[0].y, pts[1].x, pts[1].y};
                            has_win32_caret_rect = true;
                        }

                        UiaFocusProps props{};
                        props.has_caret = win32_caret;
                        props.is_enabled = win32_caret;
                        bool has_uia_caret_rect = false;
                        ScreenRect uia_caret_rect{};
                        bool matched_editable = false;
                        ComPtr<IUIAutomationElement> matched_el;

                        if (uia && cache_req) {
                            ComPtr<IUIAutomationElement> focused_el;
                            if (SUCCEEDED(uia->GetFocusedElementBuildCache(cache_req.Get(), &focused_el)) &&
                                focused_el) {
                                UiaFocusProps cand_props{};
                                ScreenRect cand_rect{};
                                bool cand_has_rect = false;
                                ComPtr<IUIAutomationElement> cand_el;
                                if (TryExtractEditableElement(
                                        focused_el.Get(), cache_req.Get(), walker.Get(),
                                        2, false, 0, win32_caret,
                                        cand_props, cand_rect, cand_has_rect, cand_el)) {
                                    ScreenRect cand_caret{};
                                    const bool cand_has_caret =
                                        cand_el && ReadCaretRectFromUia(cand_el.Get(), cand_caret);
                                    // On user tap, never accept a focused text box elsewhere on screen.
                                    if (!user_triggered ||
                                        TouchHitsEditableArea(tap_x, tap_y,
                                                              cand_has_rect, cand_rect,
                                                              cand_has_caret, cand_caret,
                                                              has_win32_caret_rect, win32_caret_rect,
                                                              12)) {
                                        matched_editable = true;
                                        props = std::move(cand_props);
                                        elem_rect = cand_rect;
                                        have_elem_rect = cand_has_rect;
                                        matched_el = std::move(cand_el);
                                        has_uia_caret_rect = cand_has_caret;
                                        uia_caret_rect = cand_caret;
                                    }
                                }
                            }
                            if (!matched_editable &&
                                (user_triggered ||
                                 (last_emitted.active && last_active_pid == fg_pid &&
                                  has_last_active_point))) {
                                const POINT hit_pt = user_triggered
                                                         ? POINT{tap_x, tap_y}
                                                         : POINT{last_active_x, last_active_y};
                                ComPtr<IUIAutomationElement> hit_el;
                                if (SUCCEEDED(uia->ElementFromPointBuildCache(hit_pt, cache_req.Get(), &hit_el)) &&
                                    hit_el) {
                                    UiaFocusProps cand_props{};
                                    ScreenRect cand_rect{};
                                    bool cand_has_rect = false;
                                    ComPtr<IUIAutomationElement> cand_el;
                                    if (TryExtractEditableElement(
                                            hit_el.Get(), cache_req.Get(), walker.Get(),
                                            4, true, fg_pid, false,
                                            cand_props, cand_rect, cand_has_rect, cand_el)) {
                                        ScreenRect cand_caret{};
                                        const bool cand_has_caret =
                                            cand_el && ReadCaretRectFromUia(cand_el.Get(), cand_caret);
                                        if (!user_triggered || !cand_has_rect ||
                                            TouchHitsEditableArea(tap_x, tap_y,
                                                                  cand_has_rect, cand_rect,
                                                                  cand_has_caret, cand_caret,
                                                                  has_win32_caret_rect, win32_caret_rect,
                                                                  12)) {
                                            matched_editable = true;
                                            props = std::move(cand_props);
                                            elem_rect = cand_rect;
                                            have_elem_rect = cand_has_rect;
                                            matched_el = std::move(cand_el);
                                            has_uia_caret_rect = cand_has_caret;
                                            uia_caret_rect = cand_caret;
                                        }
                                    }
                                }
                            }
                        }

                        const bool bare_caret_ok =
                            IsEditableTextFocus(props) &&
                            (!user_triggered ||
                             TouchHitsEditableArea(tap_x, tap_y,
                                                   false, {},
                                                   false, {},
                                                   has_win32_caret_rect, win32_caret_rect,
                                                   12));

                        if (matched_editable || bare_caret_ok) {
                            cur.active = true;
                            cur.is_password = props.is_password;
                            last_active_pid = fg_pid;
                            if (user_triggered) {
                                last_active_x = tap_x;
                                last_active_y = tap_y;
                                has_last_active_point = true;
                            } else if (have_elem_rect && !has_last_active_point) {
                                last_active_x = (elem_rect.left + elem_rect.right) / 2;
                                last_active_y = (elem_rect.top + elem_rect.bottom) / 2;
                                has_last_active_point = true;
                            }
                            if (has_uia_caret_rect) {
                                const int mw = std::max(1, monitor.right - monitor.left);
                                const int mh = std::max(1, monitor.bottom - monitor.top);
                                cur.has_rect = true;
                                cur.norm_left = std::clamp(
                                    static_cast<float>(uia_caret_rect.left - monitor.left) / mw, 0.0f, 1.0f);
                                cur.norm_top = std::clamp(
                                    static_cast<float>(uia_caret_rect.top - monitor.top) / mh, 0.0f, 1.0f);
                                cur.norm_right = std::clamp(
                                    static_cast<float>(uia_caret_rect.right - monitor.left) / mw,
                                    cur.norm_left, 1.0f);
                                cur.norm_bottom = std::clamp(
                                    static_cast<float>(uia_caret_rect.bottom - monitor.top) / mh,
                                    cur.norm_top, 1.0f);
                            } else if (has_win32_caret_rect) {
                                const int mw = std::max(1, monitor.right - monitor.left);
                                const int mh = std::max(1, monitor.bottom - monitor.top);
                                cur.has_rect = true;
                                cur.norm_left = std::clamp(
                                    static_cast<float>(win32_caret_rect.left - monitor.left) / mw, 0.0f, 1.0f);
                                cur.norm_top = std::clamp(
                                    static_cast<float>(win32_caret_rect.top - monitor.top) / mh, 0.0f, 1.0f);
                                cur.norm_right = std::clamp(
                                    static_cast<float>(win32_caret_rect.right - monitor.left) / mw,
                                    cur.norm_left, 1.0f);
                                cur.norm_bottom = std::clamp(
                                    static_cast<float>(win32_caret_rect.bottom - monitor.top) / mh,
                                    cur.norm_top, 1.0f);
                            } else if (have_elem_rect) {
                                const NormalizedRect nr = NormalizeScreenRectToMonitor(
                                    elem_rect, monitor,
                                    user_triggered ? tap_x : ((elem_rect.left + elem_rect.right) / 2),
                                    user_triggered ? tap_y : ((elem_rect.top + elem_rect.bottom) / 2));
                                cur.has_rect = true;
                                cur.norm_left = nr.left;
                                cur.norm_top = nr.top;
                                cur.norm_right = nr.right;
                                cur.norm_bottom = nr.bottom;
                            }
                        } else {
                            last_active_pid = 0;
                            has_last_active_point = false;
                        }
                    } else {
                        last_active_pid = 0;
                        has_last_active_point = false;
                    }
                }

                if (user_triggered && !cur.active && last_emitted.active && !is_final_tap_step) {
                    continue;
                }

                if (cur.active && user_triggered) {
                    std::lock_guard lock(mu_);
                    if (tap_gen_ == seen_tap_gen) {
                        pending_tap_ = false;
                        tap_step_ = 0;
                    }
                }

                if (cur.active && user_triggered && seen_tap_gen != last_bumped_tap_gen) {
                    ++focus_seq;
                    last_bumped_tap_gen = seen_tap_gen;
                }
                cur.focus_seq = focus_seq;

                if (RectsDifferSignificantly(cur, last_emitted)) {
                    last_emitted = cur;
                    if (callback_) {
                        callback_(cur);
                    }
                }
            }
        }
        if (com_hr == S_OK || com_hr == S_FALSE) {
            CoUninitialize();
        }
        return needs_recycle;
    }

    std::mutex mu_;
    std::condition_variable cv_;
    std::atomic<bool> stop_{true};
    bool pending_tap_ = false;
    int tap_step_ = 0;
    int tap_x_ = 0;
    int tap_y_ = 0;
    std::uint64_t tap_gen_ = 0;
    std::chrono::steady_clock::time_point tap_time_{};
    TextInputStateCallback callback_;
    std::function<ScreenRect()> get_monitor_;
    std::thread thread_;
};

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

bool EnsureThreadOnActiveInputDesktop(bool force) {
    thread_local std::uint64_t tls_last_sync_ms = 0;
    thread_local wchar_t tls_desktop_name[64]{};
    thread_local bool tls_last_ok = false;

    const std::uint64_t now_ms = NowInputSteadyMs();
    if (!force && tls_last_ok && tls_last_sync_ms != 0 && now_ms >= tls_last_sync_ms &&
        (now_ms - tls_last_sync_ms) < 35ULL) {
        return true;
    }
    tls_last_sync_ms = now_ms;

    HDESK desk = OpenInputDesktop(0, FALSE, GENERIC_ALL);
    if (!desk) {
        desk = OpenInputDesktop(0, FALSE, DESKTOP_WRITEOBJECTS | DESKTOP_READOBJECTS | DESKTOP_SWITCHDESKTOP);
    }
    if (!desk) {
        desk = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
    }
    if (!desk) {
        tls_last_ok = false;
        return false;
    }
    wchar_t name[64]{};
    DWORD len = 0;
    const bool got_name =
        GetUserObjectInformationW(desk, UOI_NAME, name, sizeof(name), &len) != FALSE;
    bool ok = true;
    if (force || !got_name || _wcsicmp(name, tls_desktop_name) != 0) {
        if (SetThreadDesktop(desk)) {
            if (got_name) {
                wcsncpy_s(tls_desktop_name, name, _TRUNCATE);
            }
            ok = true;
        } else {
            ok = false;
        }
    }
    CloseDesktop(desk);
    tls_last_ok = ok;
    return ok;
}

// Fallback worker that never calls InitializeTouchInjection, CoInitialize, or GetDC so
// SetThreadDesktop always succeeds across Winlogon <-> Default even if enet_thread gets pinned.
class CleanDesktopInputDispatcher {
public:
    ~CleanDesktopInputDispatcher() {
        {
            std::lock_guard lock(mu_);
            stop_ = true;
        }
        cv_.notify_all();
        if (worker_.joinable()) {
            worker_.join();
        }
    }

    UINT Send(std::span<const INPUT> inputs) {
        if (inputs.empty()) {
            return 0;
        }
        std::unique_lock lock(mu_);
        if (!worker_.joinable() && !stop_) {
            worker_ = std::thread(&CleanDesktopInputDispatcher::Loop, this);
        }
        if (stop_) {
            return 0;
        }
        const std::uint64_t my_id = ++next_id_;
        pending_.assign(inputs.begin(), inputs.end());
        has_job_ = true;
        cv_.notify_one();
        done_cv_.wait(lock, [&] { return stop_ || completed_id_ >= my_id; });
        return last_sent_;
    }

private:
    void Loop() {
        while (true) {
            std::vector<INPUT> batch;
            std::uint64_t job_id = 0;
            {
                std::unique_lock lock(mu_);
                cv_.wait(lock, [&] { return stop_ || has_job_; });
                if (stop_ && !has_job_) {
                    break;
                }
                batch = std::move(pending_);
                pending_.clear();
                has_job_ = false;
                job_id = next_id_;
            }
            (void)EnsureThreadOnActiveInputDesktop(true);
            UINT sent = SendInput(static_cast<UINT>(batch.size()), batch.data(), sizeof(INPUT));
            if (sent == 0) {
                (void)EnsureThreadOnActiveInputDesktop(true);
                sent = SendInput(static_cast<UINT>(batch.size()), batch.data(), sizeof(INPUT));
            }
            {
                std::lock_guard lock(mu_);
                last_sent_ = sent;
                completed_id_ = job_id;
            }
            done_cv_.notify_all();
        }
    }

    std::mutex mu_;
    std::condition_variable cv_;
    std::condition_variable done_cv_;
    std::vector<INPUT> pending_;
    bool has_job_ = false;
    bool stop_ = false;
    std::uint64_t next_id_ = 0;
    std::uint64_t completed_id_ = 0;
    UINT last_sent_ = 0;
    std::thread worker_;
};

void SendInputBatchReliable(std::span<INPUT> inputs) {
    if (inputs.empty()) {
        return;
    }
    static CleanDesktopInputDispatcher fallback_dispatcher;
    // Sync before SendInput because Windows can return 1 while silently dropping input aimed at an
    // inactive desktop (such as UAC Winlogon or post-sign-in Default).
    if (EnsureThreadOnActiveInputDesktop(false)) {
        if (SendInput(static_cast<UINT>(inputs.size()), inputs.data(), sizeof(INPUT)) > 0) {
            return;
        }
        if (EnsureThreadOnActiveInputDesktop(true)) {
            if (SendInput(static_cast<UINT>(inputs.size()), inputs.data(), sizeof(INPUT)) > 0) {
                return;
            }
        }
    }
    (void)fallback_dispatcher.Send(inputs);
}

void SendInputReliable(INPUT& in) {
    SendInputBatchReliable(std::span<INPUT>(&in, 1));
}

} // namespace

struct WinInputInjector::Impl {
    RumbleCallback on_rumble;
    TextInputStateCallback on_text_input;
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

    struct ActiveTouch {
        UINT32 win_id = 0;
        int x = 0;
        int y = 0;
        float pressure = 0.5f;
        float area_major = 0.0f;
        float area_minor = 0.0f;
        std::uint16_t rotation = 0xFFFFu;
    };
    mutable std::mutex touch_mu;
    ScreenRect capture_monitor{};
    bool touch_initialized = false;
    std::array<bool, 10> win_touch_id_used{};
    std::map<std::uint32_t, ActiveTouch> active_touches;
    bool mouse_fallback_active = false;
    std::uint32_t mouse_fallback_pointer_id = 0;
    std::chrono::steady_clock::time_point last_touch_inject_time{};
    WinTextInputTracker text_tracker;

    ScreenRect EffectiveMonitorRectLocked() const {
        if (capture_monitor.right > capture_monitor.left &&
            capture_monitor.bottom > capture_monitor.top) {
            return capture_monitor;
        }
        return {0, 0, std::max(1, GetSystemMetrics(SM_CXSCREEN)),
                std::max(1, GetSystemMetrics(SM_CYSCREEN))};
    }

    ScreenRect EffectiveMonitorRect() const {
        std::lock_guard lock(touch_mu);
        return EffectiveMonitorRectLocked();
    }

    bool EnsureTouchInjectionLocked() {
        if (touch_initialized) {
            return true;
        }
        if (InitializeTouchInjection(10, TOUCH_FEEDBACK_DEFAULT)) {
            touch_initialized = true;
            return true;
        }
        SyncThreadToInputDesktop();
        if (InitializeTouchInjection(10, TOUCH_FEEDBACK_DEFAULT)) {
            touch_initialized = true;
            return true;
        }
        return false;
    }

    static POINTER_TOUCH_INFO MakePointerTouchInfo(const ActiveTouch& t, POINTER_FLAGS flags) {
        POINTER_TOUCH_INFO info{};
        info.pointerInfo.pointerType = PT_TOUCH;
        info.pointerInfo.pointerId = t.win_id;
        info.pointerInfo.pointerFlags = flags;
        info.pointerInfo.ptPixelLocation.x = t.x;
        info.pointerInfo.ptPixelLocation.y = t.y;
        info.touchFlags = TOUCH_FLAG_NONE;
        info.touchMask = TOUCH_MASK_CONTACTAREA | TOUCH_MASK_PRESSURE | TOUCH_MASK_ORIENTATION;
        const int rx = std::max(4, static_cast<int>(std::lround(t.area_major * 0.5f)));
        const int ry = std::max(4, static_cast<int>(std::lround(t.area_minor * 0.5f)));
        info.rcContact = RECT{t.x - rx, t.y - ry, t.x + rx, t.y + ry};
        info.pressure = static_cast<UINT32>(std::clamp(static_cast<int>(std::lround(t.pressure * 1024.0f)), 1, 1024));
        info.orientation = (t.rotation == 0xFFFFu) ? 0u : static_cast<UINT32>(t.rotation % 360u);
        return info;
    }

    bool InjectTouchArrayLocked(std::vector<POINTER_TOUCH_INFO>& contacts) {
        if (contacts.empty()) {
            return true;
        }
        if (EnsureTouchInjectionLocked() &&
            InjectTouchInput(static_cast<UINT32>(contacts.size()), contacts.data())) {
            last_touch_inject_time = std::chrono::steady_clock::now();
            return true;
        }
        touch_initialized = false;
        SyncThreadToInputDesktop();
        if (EnsureTouchInjectionLocked() &&
            InjectTouchInput(static_cast<UINT32>(contacts.size()), contacts.data())) {
            last_touch_inject_time = std::chrono::steady_clock::now();
            return true;
        }
        return false;
    }

    void FallbackAbsoluteMouse(int sx, int sy, bool send_down, bool send_up) {
        const int virt_x = GetSystemMetrics(SM_XVIRTUALSCREEN);
        const int virt_y = GetSystemMetrics(SM_YVIRTUALSCREEN);
        const int virt_w = std::max(1, GetSystemMetrics(SM_CXVIRTUALSCREEN));
        const int virt_h = std::max(1, GetSystemMetrics(SM_CYVIRTUALSCREEN));
        INPUT move{};
        move.type = INPUT_MOUSE;
        move.mi.dx = static_cast<LONG>(std::clamp(
            ((static_cast<double>(sx) - virt_x) / static_cast<double>(std::max(1, virt_w - 1))) * 65535.0,
            0.0, 65535.0));
        move.mi.dy = static_cast<LONG>(std::clamp(
            ((static_cast<double>(sy) - virt_y) / static_cast<double>(std::max(1, virt_h - 1))) * 65535.0,
            0.0, 65535.0));
        move.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
        SendInputReliable(move);
        if (send_down) {
            INPUT down{};
            down.type = INPUT_MOUSE;
            down.mi.dwFlags = MOUSEEVENTF_LEFTDOWN;
            SendInputReliable(down);
        }
        if (send_up) {
            INPUT up{};
            up.type = INPUT_MOUSE;
            up.mi.dwFlags = MOUSEEVENTF_LEFTUP;
            SendInputReliable(up);
        }
    }

    void CancelAllTouches() {
        bool fallback_up = false;
        int fb_x = 0, fb_y = 0;
        {
            std::lock_guard lock(touch_mu);
            if (mouse_fallback_active) {
                fallback_up = true;
                if (auto it = active_touches.find(mouse_fallback_pointer_id); it != active_touches.end()) {
                    fb_x = it->second.x;
                    fb_y = it->second.y;
                }
                mouse_fallback_active = false;
            }
            if (!active_touches.empty() && !fallback_up) {
                std::vector<POINTER_TOUCH_INFO> contacts;
                contacts.reserve(active_touches.size());
                for (const auto& [pid, t] : active_touches) {
                    (void)pid;
                    contacts.push_back(MakePointerTouchInfo(t, POINTER_FLAG_UP | POINTER_FLAG_CANCELED));
                }
                (void)InjectTouchArrayLocked(contacts);
            }
            active_touches.clear();
            win_touch_id_used.fill(false);
        }
        if (fallback_up) {
            FallbackAbsoluteMouse(fb_x, fb_y, false, true);
        }
    }

    void HandleTouchPacket(const std::uint8_t* p, std::size_t rem) {
        if (rem < 28) {
            return;
        }
        const std::uint8_t event_type = p[0];
        const std::uint16_t rotation = ReadLe16(p + 2);
        const std::uint32_t pointer_id = ReadLe32(p + 4);
        const float norm_x = ReadLeFloat(p + 8);
        const float norm_y = ReadLeFloat(p + 12);
        const float pressure = ReadLeFloat(p + 16);
        const float area_major = ReadLeFloat(p + 20);
        const float area_minor = ReadLeFloat(p + 24);

        if (event_type == 0x07u) { // CancelAll
            CancelAllTouches();
            return;
        }
        if (event_type != 0x01u && event_type != 0x02u && event_type != 0x03u && event_type != 0x04u) {
            return;
        }

        bool notify_up = false;
        int notify_x = 0;
        int notify_y = 0;
        bool use_fb = false;
        bool fb_down = false;
        bool fb_up = false;
        int fb_x = 0;
        int fb_y = 0;

        {
            std::lock_guard lock(touch_mu);
            const ScreenRect monitor = EffectiveMonitorRectLocked();
            const auto [sx, sy] = MapNormalizedToScreen(norm_x, norm_y, monitor);

            if (event_type == 0x01u) { // Down
                auto it = active_touches.find(pointer_id);
                const bool already_down = (it != active_touches.end());
                if (!already_down) {
                    UINT32 free_id = 10;
                    for (UINT32 i = 0; i < 10; ++i) {
                        if (!win_touch_id_used[i]) {
                            free_id = i;
                            break;
                        }
                    }
                    if (free_id >= 10) {
                        return;
                    }
                    win_touch_id_used[free_id] = true;
                    active_touches[pointer_id] = ActiveTouch{
                        free_id, sx, sy, pressure, area_major, area_minor, rotation};
                } else {
                    it->second.x = sx;
                    it->second.y = sy;
                    it->second.pressure = pressure;
                    it->second.area_major = area_major;
                    it->second.area_minor = area_minor;
                    it->second.rotation = rotation;
                }
                const bool on_secure_desktop = IsActiveInputDesktopNonDefault();
                if (on_secure_desktop && active_touches.size() == 1) {
                    mouse_fallback_active = true;
                    mouse_fallback_pointer_id = pointer_id;
                    use_fb = true;
                    fb_down = !already_down;
                    fb_x = sx;
                    fb_y = sy;
                } else {
                    std::vector<POINTER_TOUCH_INFO> contacts;
                    contacts.reserve(active_touches.size());
                    for (const auto& [pid, t] : active_touches) {
                        const POINTER_FLAGS fl =
                            (!already_down && pid == pointer_id)
                                ? (POINTER_FLAG_DOWN | POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT)
                                : (POINTER_FLAG_UPDATE | POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT);
                        contacts.push_back(MakePointerTouchInfo(t, fl));
                    }
                    if (!InjectTouchArrayLocked(contacts) && active_touches.size() == 1) {
                        mouse_fallback_active = true;
                        mouse_fallback_pointer_id = pointer_id;
                        use_fb = true;
                        fb_down = !already_down;
                        fb_x = sx;
                        fb_y = sy;
                    }
                }
            } else if (event_type == 0x03u) { // Move
                auto it = active_touches.find(pointer_id);
                if (it == active_touches.end()) {
                    return;
                }
                it->second.x = sx;
                it->second.y = sy;
                it->second.pressure = pressure;
                it->second.area_major = area_major;
                it->second.area_minor = area_minor;
                it->second.rotation = rotation;
                if (mouse_fallback_active && mouse_fallback_pointer_id == pointer_id) {
                    use_fb = true;
                    fb_x = sx;
                    fb_y = sy;
                } else {
                    std::vector<POINTER_TOUCH_INFO> contacts;
                    contacts.reserve(active_touches.size());
                    for (const auto& [pid, t] : active_touches) {
                        (void)pid;
                        contacts.push_back(MakePointerTouchInfo(
                            t, POINTER_FLAG_UPDATE | POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT));
                    }
                    (void)InjectTouchArrayLocked(contacts);
                }
            } else { // Up (0x02) or Cancel (0x04)
                auto it = active_touches.find(pointer_id);
                if (it == active_touches.end()) {
                    return;
                }
                it->second.x = sx;
                it->second.y = sy;
                it->second.pressure = 0.0f;
                const UINT32 release_id = it->second.win_id;
                const bool is_cancel = (event_type == 0x04u);
                if (mouse_fallback_active && mouse_fallback_pointer_id == pointer_id) {
                    mouse_fallback_active = false;
                    use_fb = true;
                    fb_up = true;
                    fb_x = sx;
                    fb_y = sy;
                } else {
                    std::vector<POINTER_TOUCH_INFO> contacts;
                    contacts.reserve(active_touches.size());
                    for (const auto& [pid, t] : active_touches) {
                        const POINTER_FLAGS fl =
                            (pid == pointer_id)
                                ? (is_cancel ? (POINTER_FLAG_UP | POINTER_FLAG_CANCELED) : POINTER_FLAG_UP)
                                : (POINTER_FLAG_UPDATE | POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT);
                        contacts.push_back(MakePointerTouchInfo(t, fl));
                    }
                    (void)InjectTouchArrayLocked(contacts);
                }
                active_touches.erase(it);
                if (release_id < win_touch_id_used.size()) {
                    win_touch_id_used[release_id] = false;
                }
                if (!is_cancel) {
                    notify_up = true;
                    notify_x = sx;
                    notify_y = sy;
                }
            }
        }

        if (use_fb) {
            FallbackAbsoluteMouse(fb_x, fb_y, fb_down, fb_up);
        }
        if (notify_up) {
            text_tracker.NotifyTouchUp(notify_x, notify_y);
        }
    }

    static void InjectUtf8Text(const std::uint8_t* p, std::size_t rem) {
        if (rem == 0) {
            return;
        }
        const int wlen = MultiByteToWideChar(CP_UTF8, 0, reinterpret_cast<const char*>(p),
                                             static_cast<int>(rem), nullptr, 0);
        if (wlen <= 0) {
            return;
        }
        std::wstring wide(static_cast<std::size_t>(wlen), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, reinterpret_cast<const char*>(p),
                            static_cast<int>(rem), wide.data(), wlen);

        EnsureThreadOnActiveInputDesktop(false);
        HWND fg = GetForegroundWindow();
        DWORD fg_tid = fg ? GetWindowThreadProcessId(fg, nullptr) : 0;
        HKL hkl = fg_tid ? GetKeyboardLayout(fg_tid) : GetKeyboardLayout(0);
        if (!hkl) {
            hkl = GetKeyboardLayout(0);
        }
        const auto shift_scan =
            static_cast<std::uint16_t>(MapVirtualKeyExW(VK_SHIFT, MAPVK_VK_TO_VSC, hkl));
        const auto return_scan =
            static_cast<std::uint16_t>(MapVirtualKeyExW(VK_RETURN, MAPVK_VK_TO_VSC, hkl));

        std::vector<SynthesizedKeyEvent> events;
        events.reserve(wide.size() * 4u);
        for (wchar_t ch : wide) {
            short vk_scan = -1;
            std::uint16_t key_scan = 0;
            if (ch == L'\n') {
                key_scan = return_scan;
            } else if (ch >= 0x20 && ch <= 0x7E) {
                vk_scan = VkKeyScanExW(ch, hkl);
                if (vk_scan != -1) {
                    key_scan = static_cast<std::uint16_t>(
                        MapVirtualKeyExW(LOBYTE(vk_scan), MAPVK_VK_TO_VSC, hkl));
                }
            }
            AppendSynthesizedKeyEventsForChar(ch, vk_scan, key_scan, shift_scan, events);
        }
        if (events.empty()) {
            return;
        }

        std::vector<INPUT> inputs;
        inputs.reserve(events.size());
        for (const SynthesizedKeyEvent& ev : events) {
            INPUT in{};
            in.type = INPUT_KEYBOARD;
            if (ev.unicode) {
                in.ki.wScan = ev.scan;
                in.ki.dwFlags = KEYEVENTF_UNICODE | (ev.key_up ? KEYEVENTF_KEYUP : 0);
            } else {
                in.ki.wVk = ev.vk;
                in.ki.wScan = ev.scan;
                in.ki.dwFlags = ev.key_up ? KEYEVENTF_KEYUP : 0;
            }
            inputs.push_back(in);
        }
        SendInputBatchReliable(inputs);
    }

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

void AppendSynthesizedKeyEventsForChar(wchar_t ch,
                                       short vk_scan_result,
                                       std::uint16_t key_scan,
                                       std::uint16_t shift_scan,
                                       std::vector<SynthesizedKeyEvent>& out) {
    if (ch == L'\r') {
        return;
    }
    if (ch == L'\n') {
        out.push_back({VK_RETURN, key_scan, false, false});
        out.push_back({VK_RETURN, key_scan, true, false});
        return;
    }
    if (ch >= 0x20 && ch <= 0x7E && vk_scan_result != -1) {
        const auto vk = static_cast<std::uint16_t>(vk_scan_result & 0xFF);
        const auto mods = static_cast<unsigned>((vk_scan_result >> 8) & 0xFF);
        if (vk != 0 && (mods & ~1u) == 0) {
            const bool need_shift = (mods & 1u) != 0;
            if (need_shift) {
                out.push_back({VK_SHIFT, shift_scan, false, false});
            }
            out.push_back({vk, key_scan, false, false});
            out.push_back({vk, key_scan, true, false});
            if (need_shift) {
                out.push_back({VK_SHIFT, shift_scan, true, false});
            }
            return;
        }
    }
    out.push_back({0, static_cast<std::uint16_t>(ch), false, true});
    out.push_back({0, static_cast<std::uint16_t>(ch), true, true});
}

bool IsEditableTextFocus(const UiaFocusProps& props) {
    if (!props.is_enabled) {
        return false;
    }
    if (props.is_password || props.has_caret) {
        return true;
    }
    if (AsciiEqualsInsensitive(props.aria_role, "textbox") ||
        AsciiEqualsInsensitive(props.aria_role, "searchbox") ||
        AsciiEqualsInsensitive(props.aria_role, "spinbutton")) {
        return !(props.has_value_pattern && props.value_is_readonly);
    }
    if (props.control_type == 50004L) { // UIA_EditControlTypeId
        return !(props.has_value_pattern && props.value_is_readonly);
    }
    if (props.control_type == 50003L) { // UIA_ComboBoxControlTypeId
        return props.has_text_edit_pattern ||
               (props.has_value_pattern && !props.value_is_readonly &&
                (props.has_text_pattern || props.has_caret));
    }
    if (props.control_type == 50030L) { // UIA_DocumentControlTypeId
        return props.has_text_edit_pattern || (props.has_value_pattern && !props.value_is_readonly);
    }
    if (props.class_name == "ConsoleWindowClass" ||
        props.class_name == "CASCADIA_HOSTING_WINDOW_CLASS" ||
        props.class_name == "TermControl") {
        return true;
    }
    return false;
}

bool PointInScreenRectWithMargin(int x, int y, const ScreenRect& rect, int margin_px) {
    if (rect.right <= rect.left || rect.bottom <= rect.top) {
        return false;
    }
    return x >= rect.left - margin_px && x <= rect.right + margin_px &&
           y >= rect.top - margin_px && y <= rect.bottom + margin_px;
}

bool TouchHitsEditableArea(int tap_x,
                           int tap_y,
                           bool have_elem_rect,
                           const ScreenRect& elem_rect,
                           bool has_uia_caret_rect,
                           const ScreenRect& uia_caret_rect,
                           bool has_win32_caret_rect,
                           const ScreenRect& win32_caret_rect,
                           int margin_px) {
    if (have_elem_rect && PointInScreenRectWithMargin(tap_x, tap_y, elem_rect, margin_px)) {
        return true;
    }
    if (has_uia_caret_rect &&
        PointInScreenRectWithMargin(tap_x, tap_y, uia_caret_rect, margin_px + 8)) {
        return true;
    }
    if (has_win32_caret_rect &&
        PointInScreenRectWithMargin(tap_x, tap_y, win32_caret_rect, margin_px + 8)) {
        return true;
    }
    return false;
}

std::pair<int, int> MapNormalizedToScreen(float norm_x, float norm_y, const ScreenRect& monitor) {
    const int mw = std::max(1, monitor.right - monitor.left);
    const int mh = std::max(1, monitor.bottom - monitor.top);
    const float cx = std::clamp(norm_x, 0.0f, 1.0f);
    const float cy = std::clamp(norm_y, 0.0f, 1.0f);
    const int sx = monitor.left + static_cast<int>(std::lround(cx * static_cast<float>(std::max(0, mw - 1))));
    const int sy = monitor.top + static_cast<int>(std::lround(cy * static_cast<float>(std::max(0, mh - 1))));
    return {sx, sy};
}

NormalizedRect NormalizeScreenRectToMonitor(const ScreenRect& rect,
                                            const ScreenRect& monitor,
                                            int fallback_tap_x,
                                            int fallback_tap_y) {
    (void)fallback_tap_x;
    const int mw = std::max(1, monitor.right - monitor.left);
    const int mh = std::max(1, monitor.bottom - monitor.top);
    int left = std::clamp(rect.left, monitor.left, monitor.right);
    int top = std::clamp(rect.top, monitor.top, monitor.bottom);
    int right = std::clamp(std::max(rect.right, left), monitor.left, monitor.right);
    int bottom = std::clamp(std::max(rect.bottom, top), monitor.top, monitor.bottom);

    if ((bottom - top) > (mh * 3) / 10) {
        const int cy = std::clamp(fallback_tap_y, top, bottom);
        const int half_band = 30;
        top = std::max(top, cy - half_band);
        bottom = std::min(bottom, top + half_band * 2);
        if (bottom - top < half_band * 2) {
            top = std::max(std::clamp(rect.top, monitor.top, monitor.bottom), bottom - half_band * 2);
        }
    }

    NormalizedRect out;
    out.left = static_cast<float>(left - monitor.left) / static_cast<float>(mw);
    out.top = static_cast<float>(top - monitor.top) / static_cast<float>(mh);
    out.right = static_cast<float>(right - monitor.left) / static_cast<float>(mw);
    out.bottom = static_cast<float>(bottom - monitor.top) / static_cast<float>(mh);
    return out;
}

WinInputInjector::WinInputInjector(RumbleCallback on_rumble,
                                   TextInputStateCallback on_text_input)
    : impl_(std::make_unique<Impl>()) {
    impl_->on_rumble = std::move(on_rumble);
    impl_->on_text_input = std::move(on_text_input);
}

WinInputInjector::~WinInputInjector() {
    Shutdown();
}

void WinInputInjector::Initialize() {
    impl_->TryLoadViGEm();
    if (impl_->on_text_input) {
        impl_->text_tracker.Start(impl_->on_text_input, [this] {
            return impl_->EffectiveMonitorRect();
        });
    }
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
        impl_->CancelAllTouches();
        impl_->text_tracker.Stop();
        impl_->CloseViGEm();
    }
}

void WinInputInjector::SetCaptureMonitorRect(const ScreenRect& rect) {
    if (impl_) {
        std::lock_guard lock(impl_->touch_mu);
        impl_->capture_monitor = rect;
    }
}

bool WinInputInjector::HasActiveTouches() const {
    if (!impl_) {
        return false;
    }
    std::lock_guard lock(impl_->touch_mu);
    return !impl_->active_touches.empty();
}

void WinInputInjector::MaintainActiveTouches() {
    if (!impl_) {
        return;
    }
    std::lock_guard lock(impl_->touch_mu);
    if (impl_->active_touches.empty() || impl_->mouse_fallback_active) {
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    if (now - impl_->last_touch_inject_time < std::chrono::milliseconds(25)) {
        return;
    }
    std::vector<POINTER_TOUCH_INFO> contacts;
    contacts.reserve(impl_->active_touches.size());
    for (const auto& [pid, t] : impl_->active_touches) {
        (void)pid;
        contacts.push_back(Impl::MakePointerTouchInfo(
            t, POINTER_FLAG_UPDATE | POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT));
    }
    (void)impl_->InjectTouchArrayLocked(contacts);
}

ObservedCursorSnapshot WinInputInjector::LatestObservedCursor() const {
    if (!impl_) {
        return {};
    }
    std::lock_guard lock(impl_->cursor_mu);
    return impl_->observed_cursor;
}

void WinInputInjector::WakeActiveDesktop() {
    EnsureThreadOnActiveInputDesktop(true);
    if (IsActiveInputDesktopNonDefault()) {
        INPUT in{};
        in.type = INPUT_MOUSE;
        in.mi.dwFlags = MOUSEEVENTF_MOVE;
        SendInputReliable(in);
    }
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

    // 0x55000001: native multi-touch packet
    if (inner_type == 0x55000001u && rem >= 28) {
        impl_->HandleTouchPacket(p, rem);
        return;
    }

    // 0x00000017: UTF-8 text injection packet
    if (inner_type == 0x00000017u && rem > 0) {
        Impl::InjectUtf8Text(p, rem);
        return;
    }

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
