// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "den/host/steam_catalog.h"

#include <algorithm>
#include <cstdlib>
#include <cwctype>
#include <format>
#include <system_error>
#include <thread>
#include <unordered_set>

#include "den/base/files.h"
#include "den/base/log.h"
#include "den/library/steam.h"

#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
#include <tlhelp32.h>
#endif

namespace den::host {

namespace {

std::string XmlEscape(std::string_view text) {
    std::string out;
    out.reserve(text.size() + 8);
    for (const char c : text) {
        switch (c) {
        case '&':
            out += "&amp;";
            break;
        case '<':
            out += "&lt;";
            break;
        case '>':
            out += "&gt;";
            break;
        case '"':
            out += "&quot;";
            break;
        case '\'':
            out += "&apos;";
            break;
        default:
            out.push_back(c);
            break;
        }
    }
    return out;
}

#ifdef _WIN32
std::wstring Utf8ToWide(std::string_view utf8) {
    if (utf8.empty()) {
        return {};
    }
    const int needed = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0) {
        return {};
    }
    std::wstring out(static_cast<std::size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), needed);
    return out;
}

bool IsSteamProcessRunning() {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) {
        return false;
    }
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    bool found = false;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, L"steam.exe") == 0) {
                found = true;
                break;
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return found;
}

void LaunchShellUri(std::string_view uri) {
    const std::wstring wide = Utf8ToWide(uri);
    if (!wide.empty()) {
        ShellExecuteW(nullptr, L"open", wide.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }
}

void LaunchSteamExecutable(const std::filesystem::path& steam_root, const std::wstring& args) {
    const std::filesystem::path exe = steam_root / "steam.exe";
    std::error_code ec;
    if (!std::filesystem::is_regular_file(exe, ec)) {
        return;
    }
    std::wstring cmd = L"\"" + exe.wstring() + L"\" " + args;
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE,
                       DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP, nullptr, steam_root.c_str(), &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
}

std::wstring ToLowerWide(std::wstring_view s) {
    std::wstring out;
    out.reserve(s.size());
    for (const wchar_t ch : s) {
        out.push_back(static_cast<wchar_t>(std::towlower(ch)));
    }
    return out;
}

bool IsProtectedProcessName(std::wstring_view exe_name_lower) {
    return exe_name_lower == L"steam.exe" || exe_name_lower == L"steamwebhelper.exe" ||
           exe_name_lower == L"gameoverlayui.exe" || exe_name_lower == L"gameoverlayui64.exe" ||
           exe_name_lower == L"emuden-host.exe" || exe_name_lower == L"explorer.exe";
}

bool ReadRegDword(HKEY root, const wchar_t* subkey, const wchar_t* value_name, DWORD& out) {
    HKEY key = nullptr;
    if (RegOpenKeyExW(root, subkey, 0, KEY_READ, &key) != ERROR_SUCCESS) {
        return false;
    }
    DWORD type = 0;
    DWORD val = 0;
    DWORD size = sizeof(val);
    const LONG rc = RegQueryValueExW(key, value_name, nullptr, &type, reinterpret_cast<LPBYTE>(&val), &size);
    RegCloseKey(key);
    if (rc != ERROR_SUCCESS || type != REG_DWORD || size != sizeof(DWORD)) {
        return false;
    }
    out = val;
    return true;
}

bool IsSteamAppRunningInRegistry(std::string_view steam_appid) {
    if (steam_appid.empty()) {
        return false;
    }
    DWORD appid_num = 0;
    for (const char ch : steam_appid) {
        if (ch < '0' || ch > '9') {
            return false;
        }
        appid_num = appid_num * 10u + static_cast<DWORD>(ch - '0');
    }
    if (appid_num == 0) {
        return false;
    }

    HKEY hkcu = nullptr;
    bool close_hkcu = false;
    if (RegOpenCurrentUser(KEY_READ, &hkcu) == ERROR_SUCCESS && hkcu != nullptr) {
        close_hkcu = true;
    } else {
        hkcu = HKEY_CURRENT_USER;
    }

    bool running = false;
    const std::wstring app_subkey = L"Software\\Valve\\Steam\\Apps\\" + Utf8ToWide(steam_appid);
    DWORD reg_val = 0;
    if (ReadRegDword(hkcu, app_subkey.c_str(), L"Running", reg_val) && reg_val != 0) {
        running = true;
    } else if (ReadRegDword(hkcu, app_subkey.c_str(), L"Updating", reg_val) && reg_val != 0) {
        running = true;
    } else if (ReadRegDword(hkcu, L"Software\\Valve\\Steam", L"RunningAppID", reg_val) && reg_val == appid_num) {
        running = true;
    }

    if (close_hkcu && hkcu != nullptr) {
        RegCloseKey(hkcu);
    }
    return running;
}

std::vector<DWORD> FindRunningProcessesInDirectory(const std::filesystem::path& install_dir) {
    std::vector<DWORD> result;
    if (install_dir.empty()) {
        return result;
    }
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) {
        return result;
    }

    struct ProcEntry {
        DWORD pid = 0;
        DWORD parent_pid = 0;
        std::wstring exe_lower;
    };
    std::vector<ProcEntry> procs;

    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe)) {
        do {
            procs.push_back(ProcEntry{pe.th32ProcessID, pe.th32ParentProcessID, ToLowerWide(pe.szExeFile)});
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);

    const DWORD self_pid = GetCurrentProcessId();
    std::unordered_set<DWORD> matched;
    std::vector<wchar_t> path_buf(1024);

    for (const ProcEntry& e : procs) {
        if (e.pid == 0 || e.pid == self_pid || IsProtectedProcessName(e.exe_lower)) {
            continue;
        }
        HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, e.pid);
        if (!proc) {
            continue;
        }
        DWORD len = static_cast<DWORD>(path_buf.size());
        BOOL ok = QueryFullProcessImageNameW(proc, 0, path_buf.data(), &len);
        if (!ok && GetLastError() == ERROR_INSUFFICIENT_BUFFER) {
            path_buf.resize(4096);
            len = static_cast<DWORD>(path_buf.size());
            ok = QueryFullProcessImageNameW(proc, 0, path_buf.data(), &len);
        }
        CloseHandle(proc);
        if (ok && len > 0) {
            const std::filesystem::path exe_path(std::wstring_view(path_buf.data(), len));
            if (IsPathUnderDirectory(exe_path, install_dir)) {
                matched.insert(e.pid);
            }
        }
    }

    // Expand up to 4 child hops from matched game processes (e.g. launchers / helper subprocesses).
    for (int hop = 0; hop < 4; ++hop) {
        bool added = false;
        for (const ProcEntry& e : procs) {
            if (e.pid == 0 || e.pid == self_pid || IsProtectedProcessName(e.exe_lower)) {
                continue;
            }
            if (!matched.contains(e.pid) && matched.contains(e.parent_pid)) {
                matched.insert(e.pid);
                added = true;
            }
        }
        if (!added) {
            break;
        }
    }

    result.assign(matched.begin(), matched.end());
    std::sort(result.begin(), result.end());
    return result;
}
#endif

std::string NormalizePathForPrefix(const std::filesystem::path& p) {
    if (p.empty()) {
        return {};
    }
    std::string s = PathToUtf8(p.lexically_normal());
    std::replace(s.begin(), s.end(), '\\', '/');
    while (s.size() > 1 && s.back() == '/') {
        if (s.size() == 3 && s[1] == ':') {
            break; // Preserve drive root "C:/"
        }
        s.pop_back();
    }
    return ToLower(s);
}

} // namespace

int MakeHostAppIdForSteamApp(std::string_view steam_appid) {
    if (steam_appid.empty()) {
        return 100001;
    }
    char* end = nullptr;
    const std::string copy(steam_appid);
    const unsigned long long v = std::strtoull(copy.c_str(), &end, 10);
    if (end != copy.c_str() && *end == '\0' && v > 0 && v < 1900000000ULL) {
        return 100000 + static_cast<int>(v);
    }
    const std::uint64_t h = Fnv1a(FNV_OFFSET, steam_appid.data(), steam_appid.size());
    return 100000 + static_cast<int>(h % 1000000000ULL);
}

std::filesystem::path FindSteamCoverArt(const std::filesystem::path& steam_root,
                                        std::string_view steam_appid) {
    if (steam_root.empty() || steam_appid.empty()) {
        return {};
    }
    const std::filesystem::path cache_dir = steam_root / "appcache" / "librarycache";
    const std::string id(steam_appid);
    std::error_code ec;
    auto is_usable_file = [&](const std::filesystem::path& p) {
        return std::filesystem::is_regular_file(p, ec) && std::filesystem::file_size(p, ec) >= 512;
    };

    const std::filesystem::path candidates[] = {
        cache_dir / (id + "_library_600x900.jpg"),
        cache_dir / id / "library_600x900.jpg",
        cache_dir / (id + "_library_capsule.jpg"),
        cache_dir / id / "library_capsule.jpg",
        cache_dir / (id + "_library_600x900.png"),
        cache_dir / id / "library_600x900.png",
        cache_dir / (id + "_header.jpg"),
        cache_dir / id / "header.jpg",
    };
    for (const std::filesystem::path& p : candidates) {
        if (is_usable_file(p)) {
            return p;
        }
    }

    // Modern Steam stores localized assets under appcache/librarycache/<appid>/<sha1>/<asset>.jpg
    const std::filesystem::path app_dir = cache_dir / id;
    if (!std::filesystem::is_directory(app_dir, ec)) {
        return {};
    }
    static constexpr std::string_view kPriorityNames[] = {
        "library_600x900_2x.jpg",
        "library_600x900_2x.png",
        "library_600x900.jpg",
        "library_600x900.png",
        "library_capsule_2x.jpg",
        "library_capsule_2x.png",
        "library_capsule.jpg",
        "library_capsule.png",
        "library_header.jpg",
        "library_header.png",
        "header.jpg",
        "header.png",
    };
    int best_rank = static_cast<int>(std::size(kPriorityNames));
    std::filesystem::path best_path;
    auto consider = [&](const std::filesystem::path& p) {
        if (!is_usable_file(p)) {
            return;
        }
        const std::string fname = ToLower(PathToUtf8(p.filename()));
        for (int rank = 0; rank < best_rank; ++rank) {
            if (fname == kPriorityNames[rank]) {
                best_rank = rank;
                best_path = p;
                break;
            }
        }
    };
    for (const auto& entry : std::filesystem::directory_iterator(
             app_dir, std::filesystem::directory_options::skip_permission_denied, ec)) {
        if (entry.is_regular_file(ec)) {
            consider(entry.path());
        } else if (entry.is_directory(ec)) {
            std::error_code sub_ec;
            for (const auto& sub : std::filesystem::directory_iterator(
                     entry.path(), std::filesystem::directory_options::skip_permission_denied, sub_ec)) {
                if (sub.is_regular_file(sub_ec)) {
                    consider(sub.path());
                }
            }
        }
    }
    return best_path;
}

std::vector<HostAppEntry> BuildHostAppCatalog(const std::optional<std::filesystem::path>& steam_root,
                                              bool include_steam_games) {
    std::vector<HostAppEntry> apps;

    HostAppEntry desktop;
    desktop.id = 1;
    desktop.title = "Desktop";
    desktop.hdr_supported = true;
    apps.push_back(std::move(desktop));

    if (!include_steam_games || !steam_root || steam_root->empty()) {
        return apps;
    }

    HostAppEntry big_picture;
    big_picture.id = 2;
    big_picture.title = "Steam Big Picture";
    big_picture.hdr_supported = true;
    big_picture.is_steam = true;
    big_picture.is_big_picture = true;
    apps.push_back(std::move(big_picture));

    const library::steam::Install install(*steam_root);
    for (const library::steam::App& steam_app : install.Apps()) {
        if (steam_app.tool || steam_app.name.empty() || steam_app.appid.empty()) {
            continue;
        }
        // Skip Steamworks Common Redistributables (228980) if marked non-tool in some setups.
        if (steam_app.appid == "228980") {
            continue;
        }
        HostAppEntry entry;
        entry.id = MakeHostAppIdForSteamApp(steam_app.appid);
        entry.title = steam_app.name;
        entry.hdr_supported = true;
        entry.is_steam = true;
        entry.steam_appid = steam_app.appid;
        entry.cover_path = FindSteamCoverArt(*steam_root, steam_app.appid);
        if (const auto folder = install.FolderOf(steam_app.appid)) {
            entry.install_dir = folder->dir;
        }
        apps.push_back(std::move(entry));
    }

    return apps;
}

std::string FormatAppListXml(std::span<const HostAppEntry> apps) {
    std::string xml = "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n<root status_code=\"200\">\n";
    for (const HostAppEntry& app : apps) {
        xml += std::format(
            "  <App>\n"
            "    <IsHdrSupported>{}</IsHdrSupported>\n"
            "    <AppTitle>{}</AppTitle>\n"
            "    <ID>{}</ID>\n"
            "    <IsSteam>{}</IsSteam>\n"
            "    <SteamAppId>{}</SteamAppId>\n"
            "    <HasCover>{}</HasCover>\n"
            "  </App>\n",
            app.hdr_supported ? 1 : 0,
            XmlEscape(app.title),
            app.id,
            app.is_steam ? 1 : 0,
            XmlEscape(app.steam_appid),
            !app.cover_path.empty() ? 1 : 0);
    }
    xml += "</root>\n";
    return xml;
}

std::string BuildBigPictureLaunchUri(const HostAppEntry& app) {
    if (app.is_big_picture) {
        return "steam://open/bigpicture";
    }
    if (app.is_steam && !app.steam_appid.empty()) {
        return "steam://rungameid/" + app.steam_appid;
    }
    return {};
}

Status LaunchHostApp(const HostAppEntry& app, const std::optional<std::filesystem::path>& steam_root) {
#ifdef _WIN32
    (void)steam_root;
    if (!app.is_steam && !app.is_big_picture) {
        return {};
    }
    const bool steam_running = IsSteamProcessRunning();
    if (!steam_running) {
        // Launch via unelevated Explorer so Steam never starts under the elevated worker token.
        ShellExecuteW(nullptr, L"open", L"explorer.exe", L"steam://open/bigpicture", nullptr, SW_SHOWNORMAL);
    } else {
        LaunchShellUri("steam://open/bigpicture");
    }

    if (!app.is_big_picture && !app.steam_appid.empty()) {
        // Give Steam Big Picture a moment to switch onto the newly isolated virtual display
        // before triggering the game launch URI so the game opens fullscreen on it.
        std::this_thread::sleep_for(std::chrono::milliseconds(steam_running ? 450 : 2200));
        LaunchShellUri(BuildBigPictureLaunchUri(app));
    }
    return {};
#else
    (void)app;
    (void)steam_root;
    return {};
#endif
}

void CloseBigPictureIfNeeded(bool was_steam) {
#ifdef _WIN32
    if (!was_steam || !IsSteamProcessRunning()) {
        return;
    }
    LaunchShellUri("steam://close/bigpicture");
#else
    (void)was_steam;
#endif
}

bool IsPathUnderDirectory(const std::filesystem::path& file_path, const std::filesystem::path& dir_path) {
    const std::string file_norm = NormalizePathForPrefix(file_path);
    const std::string dir_norm = NormalizePathForPrefix(dir_path);
    if (file_norm.empty() || dir_norm.empty() || file_norm.size() <= dir_norm.size()) {
        return false;
    }
    if (!file_norm.starts_with(dir_norm)) {
        return false;
    }
    if (dir_norm.back() == '/') {
        return true;
    }
    return file_norm[dir_norm.size()] == '/';
}

bool IsSteamGameRunning(std::string_view steam_appid, const std::filesystem::path& install_dir) {
#ifdef _WIN32
    if (IsSteamAppRunningInRegistry(steam_appid)) {
        return true;
    }
    return !FindRunningProcessesInDirectory(install_dir).empty();
#else
    (void)steam_appid;
    (void)install_dir;
    return false;
#endif
}

void TerminateSteamGame(std::string_view steam_appid, const std::filesystem::path& install_dir) {
#ifdef _WIN32
    std::vector<DWORD> pids = FindRunningProcessesInDirectory(install_dir);
    if (pids.empty()) {
        log::Info("host", "Steam app {} has no remaining install-dir processes to terminate.", steam_appid);
        return;
    }

    const std::size_t initial_count = pids.size();
    struct EnumCtx {
        std::unordered_set<DWORD> pid_set;
    } ctx{{pids.begin(), pids.end()}};

    EnumWindows(
        [](HWND hwnd, LPARAM lparam) -> BOOL {
            auto* c = reinterpret_cast<EnumCtx*>(lparam);
            DWORD pid = 0;
            GetWindowThreadProcessId(hwnd, &pid);
            if (pid != 0 && c->pid_set.contains(pid)) {
                PostMessageW(hwnd, WM_CLOSE, 0, 0);
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));

    for (int i = 0; i < 25; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        pids = FindRunningProcessesInDirectory(install_dir);
        if (pids.empty()) {
            log::Info("host", "Steam app {} closed gracefully ({} process(es)).", steam_appid, initial_count);
            return;
        }
    }

    std::size_t forced = 0;
    for (const DWORD pid : pids) {
        HANDLE proc = OpenProcess(PROCESS_TERMINATE, FALSE, pid);
        if (proc) {
            if (TerminateProcess(proc, 0)) {
                ++forced;
            }
            CloseHandle(proc);
        }
    }
    log::Info("host", "Steam app {} cleanup finished (initial={}, forced={}).", steam_appid, initial_count, forced);
#else
    (void)steam_appid;
    (void)install_dir;
#endif
}

} // namespace den::host
