// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#ifdef _WIN32

#include <windows.h>
#include <userenv.h>
#include <wtsapi32.h>

#include <string>

namespace den::host {

/// Temporarily impersonates the active console session user when running as NT AUTHORITY\SYSTEM
/// so per-user Credential Manager entries and HKCU registry keys resolve to that user.
/// Becomes a harmless no-op when called from a normal user process.
class ScopedActiveUserImpersonation {
public:
    ScopedActiveUserImpersonation() {
        const DWORD sid = WTSGetActiveConsoleSessionId();
        if (sid == 0xFFFFFFFFu) {
            return;
        }
        HANDLE tok = nullptr;
        if (!WTSQueryUserToken(sid, &tok) || !tok) {
            return;
        }
        if (ImpersonateLoggedOnUser(tok)) {
            user_tok_ = tok;
            impersonating_ = true;
        } else {
            CloseHandle(tok);
        }
    }

    ~ScopedActiveUserImpersonation() {
        if (impersonating_) {
            RevertToSelf();
        }
        if (user_tok_) {
            CloseHandle(user_tok_);
        }
    }

    ScopedActiveUserImpersonation(const ScopedActiveUserImpersonation&) = delete;
    ScopedActiveUserImpersonation& operator=(const ScopedActiveUserImpersonation&) = delete;

    bool active() const { return impersonating_; }

private:
    HANDLE user_tok_ = nullptr;
    bool impersonating_ = false;
};

/// Launches a shell URI (for example `steam://open/bigpicture`) through the active console
/// user's non-elevated Explorer token so Steam never starts as SYSTEM or elevated.
inline bool LaunchUriAsActiveConsoleUser(const std::wstring& uri) {
    if (uri.empty()) {
        return false;
    }
    const DWORD sid = WTSGetActiveConsoleSessionId();
    if (sid == 0xFFFFFFFFu) {
        return false;
    }
    HANDLE user_tok = nullptr;
    if (!WTSQueryUserToken(sid, &user_tok) || !user_tok) {
        return false;
    }
    HANDLE primary_tok = nullptr;
    if (!DuplicateTokenEx(user_tok, MAXIMUM_ALLOWED, nullptr, SecurityImpersonation, TokenPrimary,
                          &primary_tok)) {
        CloseHandle(user_tok);
        return false;
    }

    wchar_t win_dir[MAX_PATH]{};
    const UINT win_len = GetWindowsDirectoryW(win_dir, MAX_PATH);
    std::wstring explorer = (win_len > 0 && win_len < MAX_PATH)
                                ? (std::wstring(win_dir, win_len) + L"\\explorer.exe")
                                : std::wstring(L"C:\\Windows\\explorer.exe");
    std::wstring cmd = L"\"" + explorer + L"\" \"" + uri + L"\"";

    LPVOID env = nullptr;
    CreateEnvironmentBlock(&env, primary_tok, FALSE);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.lpDesktop = const_cast<LPWSTR>(L"winsta0\\default");
    PROCESS_INFORMATION pi{};
    const BOOL ok = CreateProcessAsUserW(primary_tok, explorer.c_str(), cmd.data(), nullptr, nullptr,
                                         FALSE, CREATE_UNICODE_ENVIRONMENT, env, nullptr, &si, &pi);
    if (ok) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    if (env) {
        DestroyEnvironmentBlock(env);
    }
    CloseHandle(primary_tok);
    CloseHandle(user_tok);
    return ok != FALSE;
}

} // namespace den::host

#endif // _WIN32
