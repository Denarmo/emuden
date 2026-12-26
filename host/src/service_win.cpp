// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "den/host/service_win.h"

#include <windows.h>
#include <aclapi.h>
#include <shlobj.h>
#include <userenv.h>
#include <wtsapi32.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cwchar>
#include <filesystem>
#include <format>
#include <string>
#include <thread>
#include <vector>

#include "den/base/files.h"
#include "den/base/json.h"
#include "den/base/log.h"
#include "den/host/host_config.h"
#include "den/host/host_optimizer.h"
#include "den/host/host_server.h"
#include "den/platform/artemis_crypto.h"

namespace den::host {

namespace {

constexpr const wchar_t* kWorkerStopEventName = L"Local\\EmuDENHostWorkerStop";
constexpr const wchar_t* kWorkerMutexName = L"Local\\EmuDENHostWorkerMutex";
constexpr const wchar_t* kStartupRegKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr const wchar_t* kStartupRegValue = L"EmuDENHost";

std::atomic<bool> g_console_stop{false};

BOOL WINAPI ConsoleCtrlHandler(DWORD ctrl_type) {
    switch (ctrl_type) {
    case CTRL_C_EVENT:
    case CTRL_CLOSE_EVENT:
    case CTRL_BREAK_EVENT:
    case CTRL_LOGOFF_EVENT:
    case CTRL_SHUTDOWN_EVENT:
        g_console_stop.store(true);
        if (HANDLE ev = OpenEventW(EVENT_MODIFY_STATE, FALSE, kWorkerStopEventName)) {
            SetEvent(ev);
            CloseHandle(ev);
        }
        return TRUE;
    default:
        return FALSE;
    }
}

std::filesystem::path ResolveRoamingAppData(HANDLE token) {
    PWSTR raw = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, token, &raw)) && raw) {
        std::filesystem::path p(raw);
        CoTaskMemFree(raw);
        return p;
    }
    return {};
}

std::filesystem::path ProgramDataRootDir() {
    PWSTR raw = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_ProgramData, 0, nullptr, &raw)) && raw) {
        std::filesystem::path p = std::filesystem::path(raw) / "EmuDEN";
        CoTaskMemFree(raw);
        return p;
    }
    return std::filesystem::path("C:\\ProgramData\\EmuDEN");
}

std::filesystem::path HostDataDirPointerPath() {
    return ProgramDataRootDir() / "host_data_dir.txt";
}

bool HasHostStateFiles(const std::filesystem::path& data_dir) {
    if (data_dir.empty()) {
        return false;
    }
    std::error_code ec;
    return std::filesystem::is_regular_file(HostDir(data_dir) / "paired_clients.json", ec) ||
           std::filesystem::is_regular_file(HostDir(data_dir) / "host_config.json", ec);
}

bool SameDataDirPath(const std::filesystem::path& a, const std::filesystem::path& b) {
    if (a.empty() || b.empty()) {
        return false;
    }
    std::error_code ec;
    if (std::filesystem::equivalent(a, b, ec) && !ec) {
        return true;
    }
    return ToLower(PathToUtf8(a.lexically_normal())) == ToLower(PathToUtf8(b.lexically_normal()));
}

void PersistLastKnownUserDataDir(const std::filesystem::path& data_dir) {
    if (data_dir.empty()) {
        return;
    }
    const std::string want = PathToUtf8(data_dir.lexically_normal());
    if (want.empty()) {
        return;
    }
    const std::filesystem::path pointer = HostDataDirPointerPath();
    if (const auto existing = ReadTextFile(pointer)) {
        if (Trim(*existing) == want) {
            return;
        }
    }
    std::error_code ec;
    std::filesystem::create_directories(pointer.parent_path(), ec);
    (void)WriteFileAtomic(pointer, want + "\n");
}

std::filesystem::path ResolvePreLogonDataDir() {
    const std::filesystem::path pointer = HostDataDirPointerPath();
    if (const auto text = ReadTextFile(pointer)) {
        const std::string saved = Trim(*text);
        if (!saved.empty()) {
            const std::filesystem::path p = PathFromUtf8(saved);
            if (HasHostStateFiles(p)) {
                return p;
            }
        }
    }

    std::vector<std::filesystem::path> candidates;
    HKEY prof_root = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE,
                      L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\ProfileList",
                      0, KEY_READ, &prof_root) == ERROR_SUCCESS && prof_root) {
        for (DWORD idx = 0;; ++idx) {
            wchar_t subkey_name[256]{};
            DWORD subkey_len = static_cast<DWORD>(std::size(subkey_name));
            const LONG rc = RegEnumKeyExW(prof_root, idx, subkey_name, &subkey_len,
                                          nullptr, nullptr, nullptr, nullptr);
            if (rc != ERROR_SUCCESS) {
                break;
            }
            if (_wcsnicmp(subkey_name, L"S-1-5-21-", 9) != 0) {
                continue;
            }
            HKEY sub = nullptr;
            if (RegOpenKeyExW(prof_root, subkey_name, 0, KEY_READ, &sub) != ERROR_SUCCESS || !sub) {
                continue;
            }
            wchar_t raw_path[1024]{};
            DWORD type = 0;
            DWORD bytes = sizeof(raw_path);
            if (RegQueryValueExW(sub, L"ProfileImagePath", nullptr, &type,
                                 reinterpret_cast<LPBYTE>(raw_path), &bytes) == ERROR_SUCCESS &&
                (type == REG_SZ || type == REG_EXPAND_SZ)) {
                wchar_t expanded[1024]{};
                const DWORD n = ExpandEnvironmentStringsW(raw_path, expanded,
                                                          static_cast<DWORD>(std::size(expanded)));
                const wchar_t* final_path = (n > 0 && n < std::size(expanded)) ? expanded : raw_path;
                candidates.push_back(std::filesystem::path(final_path) / "AppData" / "Roaming" / "EmuDEN");
            }
            RegCloseKey(sub);
        }
        RegCloseKey(prof_root);
    }

    if (const std::filesystem::path best = SelectBestHostDataDir(candidates); !best.empty()) {
        PersistLastKnownUserDataDir(best);
        return best;
    }
    return ProgramDataRootDir();
}

bool IsProcessElevated() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        return false;
    }
    TOKEN_ELEVATION elev{};
    DWORD ret = 0;
    const BOOL ok = GetTokenInformation(token, TokenElevation, &elev, sizeof(elev), &ret);
    CloseHandle(token);
    return ok && elev.TokenIsElevated != 0;
}

void RunHiddenProcess(const std::wstring& cmd_line) {
    std::wstring copy = cmd_line;
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(nullptr, copy.data(), nullptr, nullptr, FALSE,
                       CREATE_NO_WINDOW | NORMAL_PRIORITY_CLASS, nullptr, nullptr, &si, &pi)) {
        WaitForSingleObject(pi.hProcess, 8000);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
}

void EnsureFirewallRules(const std::filesystem::path& exe_path) {
    const std::wstring wexe = exe_path.wstring();
    RunHiddenProcess(std::format(
        L"netsh advfirewall firewall delete rule name=\"EmuDEN Streaming Host\""));
    RunHiddenProcess(std::format(
        L"netsh advfirewall firewall add rule name=\"EmuDEN Streaming Host\" dir=in action=allow program=\"{}\" enable=yes profile=any",
        wexe));
}

bool LaunchDetachedDaemon(const std::filesystem::path& exe_path, const std::filesystem::path& user_data_dir) {
    std::wstring cmd = std::format(L"\"{}\" --daemon", exe_path.wstring());
    if (!user_data_dir.empty()) {
        cmd += std::format(L" --user-data \"{}\"", user_data_dir.wstring());
    }
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    const DWORD base_flags = CREATE_NO_WINDOW | DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP;
    BOOL started = CreateProcessW(exe_path.c_str(), cmd.data(), nullptr, nullptr, FALSE,
                                  base_flags | CREATE_BREAKAWAY_FROM_JOB,
                                  nullptr, exe_path.parent_path().c_str(), &si, &pi);
    if (!started) {
        started = CreateProcessW(exe_path.c_str(), cmd.data(), nullptr, nullptr, FALSE,
                                 base_flags, nullptr, exe_path.parent_path().c_str(), &si, &pi);
    }
    if (!started) {
        return false;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

bool IsServiceInstalledScm() {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) {
        return false;
    }
    SC_HANDLE svc = OpenServiceW(scm, kHostServiceName, SERVICE_QUERY_STATUS);
    const bool installed = (svc != nullptr);
    if (svc) {
        CloseServiceHandle(svc);
    }
    CloseServiceHandle(scm);
    return installed;
}

bool IsStartupRegistryPresent() {
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kStartupRegKey, 0, KEY_QUERY_VALUE, &key) != ERROR_SUCCESS) {
        return false;
    }
    const LONG rc = RegQueryValueExW(key, kStartupRegValue, nullptr, nullptr, nullptr, nullptr);
    RegCloseKey(key);
    return rc == ERROR_SUCCESS;
}

bool IsServiceRunningScm() {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) {
        return false;
    }
    SC_HANDLE svc = OpenServiceW(scm, kHostServiceName, SERVICE_QUERY_STATUS);
    bool running = false;
    if (svc) {
        SERVICE_STATUS_PROCESS ssp{};
        DWORD bytes = 0;
        if (QueryServiceStatusEx(svc, SC_STATUS_PROCESS_INFO, reinterpret_cast<LPBYTE>(&ssp), sizeof(ssp), &bytes)) {
            running = (ssp.dwCurrentState == SERVICE_RUNNING);
        }
        CloseServiceHandle(svc);
    }
    CloseServiceHandle(scm);
    return running;
}

void GrantCurrentUserServiceRestart(SC_HANDLE svc) {
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) {
        return;
    }
    DWORD user_len = 0;
    GetTokenInformation(tok, TokenUser, nullptr, 0, &user_len);
    if (user_len == 0) {
        CloseHandle(tok);
        return;
    }
    std::vector<std::uint8_t> user_buf(user_len);
    if (!GetTokenInformation(tok, TokenUser, user_buf.data(), user_len, &user_len)) {
        CloseHandle(tok);
        return;
    }
    CloseHandle(tok);
    auto* token_user = reinterpret_cast<TOKEN_USER*>(user_buf.data());

    DWORD sd_len = 0;
    QueryServiceObjectSecurity(svc, DACL_SECURITY_INFORMATION, nullptr, 0, &sd_len);
    if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || sd_len == 0) {
        return;
    }
    std::vector<std::uint8_t> sd_buf(sd_len);
    auto* old_sd = reinterpret_cast<PSECURITY_DESCRIPTOR>(sd_buf.data());
    if (!QueryServiceObjectSecurity(svc, DACL_SECURITY_INFORMATION, old_sd, sd_len, &sd_len)) {
        return;
    }
    PACL old_dacl = nullptr;
    BOOL dacl_present = FALSE;
    BOOL dacl_defaulted = FALSE;
    if (!GetSecurityDescriptorDacl(old_sd, &dacl_present, &old_dacl, &dacl_defaulted)) {
        return;
    }

    EXPLICIT_ACCESS_W ea{};
    ea.grfAccessPermissions =
        SERVICE_QUERY_CONFIG | SERVICE_QUERY_STATUS | SERVICE_INTERROGATE | SERVICE_START | SERVICE_STOP | READ_CONTROL;
    ea.grfAccessMode = GRANT_ACCESS;
    ea.grfInheritance = NO_INHERITANCE;
    ea.Trustee.TrusteeForm = TRUSTEE_IS_SID;
    ea.Trustee.TrusteeType = TRUSTEE_IS_USER;
    ea.Trustee.ptstrName = reinterpret_cast<LPWSTR>(token_user->User.Sid);

    PACL new_dacl = nullptr;
    if (SetEntriesInAclW(1, &ea, dacl_present ? old_dacl : nullptr, &new_dacl) == ERROR_SUCCESS && new_dacl) {
        SECURITY_DESCRIPTOR new_sd{};
        if (InitializeSecurityDescriptor(&new_sd, SECURITY_DESCRIPTOR_REVISION) &&
            SetSecurityDescriptorDacl(&new_sd, TRUE, new_dacl, FALSE)) {
            (void)SetServiceObjectSecurity(svc, DACL_SECURITY_INFORMATION, &new_sd);
        }
        LocalFree(new_dacl);
    }
}

Status RestartScmService(SC_HANDLE svc) {
    auto query_state = [&](DWORD& out_state) -> bool {
        SERVICE_STATUS_PROCESS ssp{};
        DWORD bytes = 0;
        if (!QueryServiceStatusEx(svc, SC_STATUS_PROCESS_INFO, reinterpret_cast<LPBYTE>(&ssp), sizeof(ssp), &bytes)) {
            return false;
        }
        out_state = ssp.dwCurrentState;
        return true;
    };

    DWORD state = SERVICE_STOPPED;
    if (query_state(state) && state != SERVICE_STOPPED) {
        if (state != SERVICE_STOP_PENDING) {
            SERVICE_STATUS ss{};
            if (!ControlService(svc, SERVICE_CONTROL_STOP, &ss)) {
                const DWORD err = GetLastError();
                if (err != ERROR_SERVICE_NOT_ACTIVE) {
                    return Status::Fail(std::format("ControlService(STOP) failed ({}).", err));
                }
            }
        }
        for (int i = 0; i < 80; ++i) {
            if (!query_state(state) || state == SERVICE_STOPPED) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        if (state != SERVICE_STOPPED) {
            return Status::Fail("Timed out waiting for service to stop.");
        }
    }

    if (!StartServiceW(svc, 0, nullptr)) {
        const DWORD err = GetLastError();
        if (err != ERROR_SERVICE_ALREADY_RUNNING) {
            return Status::Fail(std::format("StartServiceW failed ({}).", err));
        }
    }
    for (int i = 0; i < 80; ++i) {
        if (query_state(state) && state == SERVICE_RUNNING) {
            return {};
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    return Status::Fail("Timed out waiting for service to start.");
}

// --- Session 0 Windows Service Supervisor --------------------------------------------------------

SERVICE_STATUS_HANDLE g_svc_status_handle = nullptr;
SERVICE_STATUS g_svc_status{};
HANDLE g_svc_stop_event = nullptr;
HANDLE g_svc_session_event = nullptr;

void SetScmState(DWORD state, DWORD win32_exit = NO_ERROR, DWORD wait_hint = 0) {
    if (!g_svc_status_handle) {
        return;
    }
    g_svc_status.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    g_svc_status.dwCurrentState = state;
    g_svc_status.dwWin32ExitCode = win32_exit;
    g_svc_status.dwControlsAccepted = (state == SERVICE_START_PENDING)
                                          ? 0
                                          : (SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN | SERVICE_ACCEPT_SESSIONCHANGE);
    g_svc_status.dwWaitHint = wait_hint;
    SetServiceStatus(g_svc_status_handle, &g_svc_status);
}

DWORD WINAPI ServiceHandlerEx(DWORD control, DWORD, LPVOID, LPVOID) {
    switch (control) {
    case SERVICE_CONTROL_STOP:
    case SERVICE_CONTROL_SHUTDOWN:
        SetScmState(SERVICE_STOP_PENDING, NO_ERROR, 6000);
        if (g_svc_stop_event) {
            SetEvent(g_svc_stop_event);
        }
        return NO_ERROR;
    case SERVICE_CONTROL_SESSIONCHANGE:
        if (g_svc_session_event) {
            SetEvent(g_svc_session_event);
        }
        return NO_ERROR;
    case SERVICE_CONTROL_INTERROGATE:
        return NO_ERROR;
    default:
        return NO_ERROR;
    }
}

void WINAPI ServiceMain(DWORD, LPWSTR*) {
    g_svc_status_handle = RegisterServiceCtrlHandlerExW(kHostServiceName, ServiceHandlerEx, nullptr);
    if (!g_svc_status_handle) {
        return;
    }
    SetScmState(SERVICE_START_PENDING, NO_ERROR, 3000);
    g_svc_stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_svc_session_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!g_svc_stop_event) {
        if (g_svc_session_event) {
            CloseHandle(g_svc_session_event);
            g_svc_session_event = nullptr;
        }
        SetScmState(SERVICE_STOPPED, GetLastError());
        return;
    }
    SetScmState(SERVICE_RUNNING);

    wchar_t exe_buf[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe_buf, MAX_PATH);
    const std::filesystem::path exe_path(exe_buf);

    {
        std::error_code ec;
        for (const auto& entry : std::filesystem::directory_iterator(
                 exe_path.parent_path(), std::filesystem::directory_options::skip_permission_denied, ec)) {
            const std::string name = den::PathToUtf8(entry.path().filename());
            if (name.starts_with("emuden-host.exe.prev")) {
                std::filesystem::remove(entry.path(), ec);
            }
        }
    }

    HANDLE worker_proc = nullptr;
    DWORD worker_session = 0xFFFFFFFFu;
    std::filesystem::path worker_data_dir;

    auto stop_worker = [&] {
        if (!worker_proc) {
            return;
        }
        if (HANDLE ev = OpenEventW(EVENT_MODIFY_STATE, FALSE, L"Global\\EmuDENHostWorkerStop")) {
            SetEvent(ev);
            CloseHandle(ev);
        }
        if (WaitForSingleObject(worker_proc, 4500) != WAIT_OBJECT_0) {
            TerminateProcess(worker_proc, 0);
        }
        CloseHandle(worker_proc);
        worker_proc = nullptr;
        worker_session = 0xFFFFFFFFu;
        worker_data_dir.clear();
    };

    auto spawn_worker_in_active_session = [&] {
        const DWORD sid = WTSGetActiveConsoleSessionId();
        if (sid == 0xFFFFFFFFu || sid == 0u) {
            return;
        }
        HANDLE user_tok = nullptr;
        const bool have_user_tok = WTSQueryUserToken(sid, &user_tok) && user_tok != nullptr;

        std::filesystem::path data_dir;
        if (have_user_tok) {
            const std::filesystem::path appdata = ResolveRoamingAppData(user_tok);
            data_dir = appdata.empty() ? ResolvePreLogonDataDir() : (appdata / "EmuDEN");
            if (!appdata.empty()) {
                PersistLastKnownUserDataDir(data_dir);
            }
        } else {
            data_dir = ResolvePreLogonDataDir();
        }

        std::wstring cmd = std::format(L"\"{}\" --worker", exe_path.wstring());
        if (!data_dir.empty()) {
            cmd += std::format(L" --user-data \"{}\"", data_dir.wstring());
        }

        TOKEN_LINKED_TOKEN linked{};
        DWORD linked_len = 0;
        const bool has_linked =
            have_user_tok &&
            GetTokenInformation(user_tok, TokenLinkedToken, &linked, sizeof(linked), &linked_len) &&
            linked.LinkedToken != nullptr;

        auto try_launch = [&](HANDLE base_tok, bool try_uiaccess) -> bool {
            if (!base_tok) {
                return false;
            }
            HANDLE primary_tok = nullptr;
            if (!DuplicateTokenEx(base_tok, MAXIMUM_ALLOWED, nullptr, SecurityImpersonation, TokenPrimary,
                                  &primary_tok)) {
                return false;
            }
            if (try_uiaccess) {
                DWORD ui_access = 1;
                if (!SetTokenInformation(primary_tok, TokenUIAccess, &ui_access, sizeof(ui_access))) {
                    CloseHandle(primary_tok);
                    return false;
                }
            }
            LPVOID env = nullptr;
            CreateEnvironmentBlock(&env, primary_tok, FALSE);
            STARTUPINFOW si{};
            si.cb = sizeof(si);
            si.lpDesktop = const_cast<LPWSTR>(L"winsta0\\default");
            si.dwFlags = STARTF_USESHOWWINDOW;
            si.wShowWindow = SW_HIDE;
            PROCESS_INFORMATION pi{};
            std::wstring cmd_copy = cmd;
            const DWORD flags = CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT;
            const BOOL ok = CreateProcessAsUserW(primary_tok, exe_path.c_str(), cmd_copy.data(), nullptr, nullptr,
                                                 FALSE, flags, env, exe_path.parent_path().c_str(), &si, &pi);
            if (ok) {
                CloseHandle(pi.hThread);
                worker_proc = pi.hProcess;
                worker_session = sid;
                worker_data_dir = data_dir;
            }
            if (env) {
                DestroyEnvironmentBlock(env);
            }
            CloseHandle(primary_tok);
            return ok != FALSE;
        };

        auto try_launch_system = [&](bool try_uiaccess, const wchar_t* desktop_name) -> bool {
            HANDLE self_tok = nullptr;
            if (!OpenProcessToken(GetCurrentProcess(),
                                  TOKEN_DUPLICATE | TOKEN_QUERY | TOKEN_ASSIGN_PRIMARY |
                                      TOKEN_ADJUST_SESSIONID | TOKEN_ADJUST_DEFAULT |
                                      TOKEN_ADJUST_PRIVILEGES,
                                  &self_tok)) {
                return false;
            }
            HANDLE primary_tok = nullptr;
            if (!DuplicateTokenEx(self_tok, MAXIMUM_ALLOWED, nullptr, SecurityImpersonation,
                                  TokenPrimary, &primary_tok)) {
                CloseHandle(self_tok);
                return false;
            }
            CloseHandle(self_tok);

            DWORD target_sid = sid;
            if (!SetTokenInformation(primary_tok, TokenSessionId, &target_sid,
                                     sizeof(target_sid))) {
                CloseHandle(primary_tok);
                return false;
            }
            if (try_uiaccess) {
                DWORD ui_access = 1;
                if (!SetTokenInformation(primary_tok, TokenUIAccess, &ui_access,
                                         sizeof(ui_access))) {
                    CloseHandle(primary_tok);
                    return false;
                }
            }
            LPVOID env = nullptr;
            CreateEnvironmentBlock(&env, primary_tok, FALSE);
            STARTUPINFOW si{};
            si.cb = sizeof(si);
            si.lpDesktop = const_cast<LPWSTR>(desktop_name);
            si.dwFlags = STARTF_USESHOWWINDOW;
            si.wShowWindow = SW_HIDE;
            PROCESS_INFORMATION pi{};
            std::wstring cmd_copy = cmd;
            const DWORD flags = CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT;
            const BOOL ok = CreateProcessAsUserW(primary_tok, exe_path.c_str(), cmd_copy.data(),
                                                 nullptr, nullptr, FALSE, flags, env,
                                                 exe_path.parent_path().c_str(), &si, &pi);
            if (ok) {
                CloseHandle(pi.hThread);
                worker_proc = pi.hProcess;
                worker_session = sid;
                worker_data_dir = data_dir;
            }
            if (env) {
                DestroyEnvironmentBlock(env);
            }
            CloseHandle(primary_tok);
            return ok != FALSE;
        };

        // Prefer LocalSystem in the active console session (+UIAccess if allowed) so desktop
        // duplication and SendInput work on WinSta0\Winlogon both before login (PIN screen) and
        // on UAC prompts after login.
        bool launched = false;
        if (!have_user_tok) {
            launched = try_launch_system(true, L"winsta0\\winlogon");
            if (!launched) launched = try_launch_system(false, L"winsta0\\winlogon");
            if (!launched) launched = try_launch_system(true, L"winsta0\\default");
            if (!launched) launched = try_launch_system(false, L"winsta0\\default");
        } else {
            launched = try_launch_system(true, L"winsta0\\default");
            if (!launched) launched = try_launch_system(false, L"winsta0\\default");
            if (!launched) launched = try_launch_system(true, L"winsta0\\winlogon");
            if (!launched) launched = try_launch_system(false, L"winsta0\\winlogon");
            if (!launched && has_linked) {
                launched = try_launch(linked.LinkedToken, true);
                if (!launched) {
                    launched = try_launch(linked.LinkedToken, false);
                }
            }
            if (!launched) {
                (void)try_launch(user_tok, false);
            }
        }

        if (has_linked) {
            CloseHandle(linked.LinkedToken);
        }
        if (user_tok) {
            CloseHandle(user_tok);
        }
    };

    for (;;) {
        HANDLE wait_handles[2] = {g_svc_stop_event, g_svc_session_event};
        const DWORD wait_count = g_svc_session_event ? 2u : 1u;
        const DWORD poll_ms = worker_proc ? 1500u : 500u;
        const DWORD w = WaitForMultipleObjects(wait_count, wait_handles, FALSE, poll_ms);
        if (w == WAIT_OBJECT_0) {
            break;
        }
        const DWORD active_sid = WTSGetActiveConsoleSessionId();
        if (worker_proc) {
            const DWORD st = WaitForSingleObject(worker_proc, 0);
            if (st == WAIT_OBJECT_0 ||
                (active_sid != 0xFFFFFFFFu && active_sid != 0u && active_sid != worker_session)) {
                stop_worker();
            } else if (active_sid == worker_session) {
                HANDLE cur_tok = nullptr;
                if (WTSQueryUserToken(active_sid, &cur_tok) && cur_tok) {
                    const std::filesystem::path appdata = ResolveRoamingAppData(cur_tok);
                    CloseHandle(cur_tok);
                    if (!appdata.empty()) {
                        const std::filesystem::path cur_dir = appdata / "EmuDEN";
                        PersistLastKnownUserDataDir(cur_dir);
                        // Keep the running worker alive when the same user logs in from the PIN screen
                        // so any active stream transitions smoothly onto the desktop. Restart only if a
                        // different user profile signed in (or worker started on the ProgramData fallback).
                        if (!worker_data_dir.empty() && !SameDataDirPath(cur_dir, worker_data_dir)) {
                            stop_worker();
                        }
                    }
                }
            }
        }
        if (!worker_proc) {
            spawn_worker_in_active_session();
        }
    }

    stop_worker();
    if (g_svc_session_event) {
        CloseHandle(g_svc_session_event);
        g_svc_session_event = nullptr;
    }
    CloseHandle(g_svc_stop_event);
    g_svc_stop_event = nullptr;
    SetScmState(SERVICE_STOPPED);
}

std::uint16_t ReadLocalHttpPortFromStatus(const std::filesystem::path& user_data_dir) {
    const auto text = ReadTextFile(HostStatusPath(user_data_dir));
    if (text) {
        if (const auto json = ParseJson(*text); json && json->kind == JsonValue::Kind::Object) {
            if (const JsonValue* hp = json->Find("http_port"); hp && hp->kind == JsonValue::Kind::Number) {
                const int p = static_cast<int>(hp->number);
                if (p > 0 && p <= 65535) {
                    return static_cast<std::uint16_t>(p);
                }
            }
        }
    }
    const HostConfig cfg = LoadOrCreateHostConfig(user_data_dir);
    return cfg.preferred_http_port;
}

} // namespace

std::filesystem::path SelectBestHostDataDir(std::span<const std::filesystem::path> candidates) {
    std::filesystem::path best;
    int best_score = 0;
    std::filesystem::file_time_type best_time = std::filesystem::file_time_type::min();
    for (const auto& dir : candidates) {
        if (dir.empty()) {
            continue;
        }
        std::error_code ec;
        const std::filesystem::path paired = HostDir(dir) / "paired_clients.json";
        const std::filesystem::path cfg = HostDir(dir) / "host_config.json";
        const bool has_paired = std::filesystem::is_regular_file(paired, ec);
        ec.clear();
        const bool has_cfg = std::filesystem::is_regular_file(cfg, ec);
        const int score = (has_paired ? 100 : 0) + (has_cfg ? 10 : 0);
        if (score == 0) {
            continue;
        }
        ec.clear();
        const auto mtime = std::filesystem::last_write_time(has_paired ? paired : cfg, ec);
        if (best.empty() || score > best_score || (score == best_score && !ec && mtime > best_time)) {
            best = dir;
            best_score = score;
            best_time = ec ? std::filesystem::file_time_type::min() : mtime;
        }
    }
    return best;
}

std::filesystem::path DefaultUserDataDir() {
    if (const auto appdata = ResolveRoamingAppData(nullptr); !appdata.empty()) {
        return appdata / "EmuDEN";
    }
    if (const char* env = std::getenv("APPDATA"); env && *env) {
        return std::filesystem::path(env) / "EmuDEN";
    }
    return std::filesystem::current_path() / "user";
}

int RunServiceSupervisor() {
    SERVICE_TABLE_ENTRYW table[] = {
        {const_cast<LPWSTR>(kHostServiceName), ServiceMain},
        {nullptr, nullptr},
    };
    if (!StartServiceCtrlDispatcherW(table)) {
        return 1;
    }
    return 0;
}

int RunHostWorker(const std::filesystem::path& user_data_dir) {
    if (!SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)) {
        SetProcessDPIAware();
    }
    HANDLE mtx = CreateMutexW(nullptr, TRUE, kWorkerMutexName);
    if (mtx && GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(mtx);
        return 0;
    }

    SetConsoleCtrlHandler(ConsoleCtrlHandler, TRUE);
    HANDLE stop_ev_local = CreateEventW(nullptr, TRUE, FALSE, kWorkerStopEventName);
    HANDLE stop_ev_global = CreateEventW(nullptr, TRUE, FALSE, L"Global\\EmuDENHostWorkerStop");

    const std::filesystem::path data_dir = user_data_dir.empty() ? DefaultUserDataDir() : user_data_dir;
    {
        std::error_code ec;
        std::filesystem::create_directories(HostDir(data_dir), ec);
        log::SetFile(HostDir(data_dir) / "host.log");
    }
    log::Info("host", "EmuDEN Host worker starting (data_dir='{}').", PathToUtf8(data_dir));
    HostServer server(data_dir);
    server.SetRestartCallback([&] {
        g_console_stop.store(true);
        if (stop_ev_local) {
            SetEvent(stop_ev_local);
        }
    });
    if (const Status st = server.Start(); !st.ok) {
        log::Error("host", "HostServer failed to start: {}", st.error);
        if (stop_ev_local) CloseHandle(stop_ev_local);
        if (stop_ev_global) CloseHandle(stop_ev_global);
        if (mtx) { ReleaseMutex(mtx); CloseHandle(mtx); }
        return 1;
    }

    while (!g_console_stop.load()) {
        if (stop_ev_local && WaitForSingleObject(stop_ev_local, 0) == WAIT_OBJECT_0) {
            break;
        }
        if (stop_ev_global && WaitForSingleObject(stop_ev_global, 0) == WAIT_OBJECT_0) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
    }

    server.Stop();
    if (stop_ev_local) CloseHandle(stop_ev_local);
    if (stop_ev_global) CloseHandle(stop_ev_global);
    if (mtx) {
        ReleaseMutex(mtx);
        CloseHandle(mtx);
    }
    return 0;
}

Status InstallAndStartHostService(const std::filesystem::path& exe_path,
                                  const std::filesystem::path& user_data_dir,
                                  std::string& out_mode) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(exe_path, ec)) {
        return Status::Fail("Host executable not found.");
    }

    if (IsProcessElevated()) {
        if (!user_data_dir.empty()) {
            PersistLastKnownUserDataDir(user_data_dir);
        }
        EnsureFirewallRules(exe_path);

        SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CREATE_SERVICE | SC_MANAGER_CONNECT);
        if (scm) {
            const std::wstring bin_path = std::format(L"\"{}\" --service", exe_path.wstring());
            static constexpr const wchar_t kServiceDeps[] = L"Tcpip\0Dnscache\0";
            SC_HANDLE svc = OpenServiceW(scm, kHostServiceName, SERVICE_ALL_ACCESS | WRITE_DAC | READ_CONTROL);
            if (!svc) {
                svc = CreateServiceW(scm, kHostServiceName, kHostServiceDisplayName,
                                     SERVICE_ALL_ACCESS | WRITE_DAC | READ_CONTROL,
                                     SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START, SERVICE_ERROR_NORMAL,
                                     bin_path.c_str(), nullptr, nullptr, kServiceDeps, nullptr, nullptr);
            } else {
                ChangeServiceConfigW(svc, SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START, SERVICE_ERROR_NORMAL,
                                     bin_path.c_str(), nullptr, nullptr, kServiceDeps, nullptr, nullptr,
                                     kHostServiceDisplayName);
            }
            if (svc) {
                GrantCurrentUserServiceRestart(svc);
                SERVICE_DESCRIPTIONW desc{};
                desc.lpDescription = const_cast<LPWSTR>(
                    L"Hosts EmuDEN PC streaming, Steam Big Picture capture, and LAN ROM sharing in the background.");
                ChangeServiceConfig2W(svc, SERVICE_CONFIG_DESCRIPTION, &desc);

                SC_ACTION actions[3]{
                    {SC_ACTION_RESTART, 3000},
                    {SC_ACTION_RESTART, 5000},
                    {SC_ACTION_RESTART, 10000},
                };
                SERVICE_FAILURE_ACTIONSW sfa{};
                sfa.dwResetPeriod = 86400;
                sfa.cActions = 3;
                sfa.lpsaActions = actions;
                ChangeServiceConfig2W(svc, SERVICE_CONFIG_FAILURE_ACTIONS, &sfa);

                // Stop any non-service daemon so Session 0 service owns the worker cleanly.
                if (HANDLE ev = OpenEventW(EVENT_MODIFY_STATE, FALSE, kWorkerStopEventName)) {
                    SetEvent(ev);
                    CloseHandle(ev);
                    std::this_thread::sleep_for(std::chrono::milliseconds(500));
                }

                (void)RestartScmService(svc);
                CloseServiceHandle(svc);
                CloseServiceHandle(scm);
                out_mode = "windows_service";
                return {};
            }
            CloseServiceHandle(scm);
        }
    }

    // Standard-user fallback: Windows Startup registry entry (HKCU\...\Run\EmuDENHost) + detached daemon.
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kStartupRegKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr) ==
        ERROR_SUCCESS) {
        std::wstring val = std::format(L"\"{}\" --daemon", exe_path.wstring());
        if (!user_data_dir.empty()) {
            val += std::format(L" --user-data \"{}\"", user_data_dir.wstring());
        }
        RegSetValueExW(key, kStartupRegValue, 0, REG_SZ,
                       reinterpret_cast<const BYTE*>(val.c_str()),
                       static_cast<DWORD>((val.size() + 1) * sizeof(wchar_t)));
        RegCloseKey(key);
    }
    if (!LaunchDetachedDaemon(exe_path, user_data_dir)) {
        return Status::Fail("Failed launching background EmuDEN host daemon.");
    }
    out_mode = "user_startup";
    return {};
}

Status UninstallHostService() {
    if (HANDLE ev = OpenEventW(EVENT_MODIFY_STATE, FALSE, kWorkerStopEventName)) {
        SetEvent(ev);
        CloseHandle(ev);
    }
    if (HANDLE ev = OpenEventW(EVENT_MODIFY_STATE, FALSE, L"Global\\EmuDENHostWorkerStop")) {
        SetEvent(ev);
        CloseHandle(ev);
    }

    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kStartupRegKey, 0, KEY_SET_VALUE, &key) == ERROR_SUCCESS) {
        RegDeleteValueW(key, kStartupRegValue);
        RegCloseKey(key);
    }

    if (IsProcessElevated()) {
        SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
        if (scm) {
            SC_HANDLE svc = OpenServiceW(scm, kHostServiceName, SERVICE_STOP | DELETE | SERVICE_QUERY_STATUS);
            if (svc) {
                SERVICE_STATUS ss{};
                ControlService(svc, SERVICE_CONTROL_STOP, &ss);
                std::this_thread::sleep_for(std::chrono::milliseconds(500));
                DeleteService(svc);
                CloseServiceHandle(svc);
            }
            CloseServiceHandle(scm);
        }
    }
    return {};
}

std::string QueryHostStatusJson(const std::filesystem::path& user_data_dir) {
    const std::filesystem::path dir = user_data_dir.empty() ? DefaultUserDataDir() : user_data_dir;
    const std::uint16_t port = ReadLocalHttpPortFromStatus(dir);
    if (port != 0) {
        const pal::HttpResponse resp = pal::artemis::PlainHttpGet(
            std::format("http://127.0.0.1:{}/emuden/status", port), 2);
        if (resp.ok() && !resp.body.empty()) {
            return resp.body;
        }
    }
    // Live daemon not responding: synthesize offline hardware/config status JSON.
    const HostConfig cfg = LoadOrCreateHostConfig(dir);
    const HostHardwareProbe hw = ProbeHostHardware();
    const HostOptimalProfile opt = ComputeOptimalHostProfile(hw);
    const JsonValue offline = JsonObject({
        {"running", JsonBool(false)},
        {"service_installed", JsonBool(IsServiceInstalledScm() || IsStartupRegistryPresent())},
        {"host_name", JsonString(cfg.host_name)},
        {"unique_id", JsonString(cfg.unique_id)},
        {"http_port", JsonNumber(cfg.preferred_http_port)},
        {"https_port", JsonNumber(cfg.preferred_https_port)},
        {"rtsp_port", JsonNumber(cfg.preferred_rtsp_port)},
        {"rom_port", JsonNumber(cfg.preferred_rom_port)},
        {"gpu_name", JsonString(hw.gpu_name)},
        {"virtual_display_ready", JsonBool(hw.virtual_display_ready)},
        {"optimal_summary", JsonString(opt.summary)},
    });
    return WriteJson(offline) + "\n";
}

Status SendPinToRunningHost(const std::filesystem::path& user_data_dir, const std::string& pin) {
    const std::filesystem::path dir = user_data_dir.empty() ? DefaultUserDataDir() : user_data_dir;
    const std::uint16_t port = ReadLocalHttpPortFromStatus(dir);
    const pal::HttpResponse resp = pal::artemis::PlainHttpGet(
        std::format("http://127.0.0.1:{}/emuden/pin?pin={}", port, pin), 3);
    if (!resp.ok()) {
        return Status::Fail(resp.error.empty() ? "Host rejected pairing PIN." : resp.error);
    }
    return {};
}

Status TriggerAutoOptimize(const std::filesystem::path& user_data_dir) {
    const std::filesystem::path dir = user_data_dir.empty() ? DefaultUserDataDir() : user_data_dir;
    const std::uint16_t port = ReadLocalHttpPortFromStatus(dir);
    const pal::HttpResponse resp = pal::artemis::PlainHttpGet(
        std::format("http://127.0.0.1:{}/emuden/optimize", port), 3);
    if (resp.ok()) {
        return {};
    }
    // Offline fallback: update host_config.json directly.
    HostConfig cfg = LoadOrCreateHostConfig(dir);
    cfg.auto_optimize = true;
    const HostHardwareProbe hw = ProbeHostHardware();
    const HostOptimalProfile opt = ComputeOptimalHostProfile(hw);
    ApplyOptimalSettingsToConfig(hw, opt, cfg);
    return SaveHostConfig(dir, cfg);
}

Status RestartHostService(const std::filesystem::path& user_data_dir) {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (scm) {
        SC_HANDLE svc = OpenServiceW(scm, kHostServiceName, SERVICE_STOP | SERVICE_START | SERVICE_QUERY_STATUS);
        if (svc) {
            const Status st = RestartScmService(svc);
            CloseServiceHandle(svc);
            CloseServiceHandle(scm);
            return st;
        }
        CloseServiceHandle(scm);
    }

    const std::filesystem::path dir = user_data_dir.empty() ? DefaultUserDataDir() : user_data_dir;
    const std::uint16_t port = ReadLocalHttpPortFromStatus(dir);
    if (port != 0) {
        const pal::HttpResponse resp = pal::artemis::PlainHttpGet(
            std::format("http://127.0.0.1:{}/emuden/restart", port), 3);
        if (resp.ok()) {
            return {};
        }
    }
    return Status::Fail("Could not restart EmuDENHostService via SCM or localhost /emuden/restart.");
}

} // namespace den::host
