// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "den/host/steam_catalog.h"

#include <algorithm>
#include <cstdlib>
#include <format>
#include <system_error>
#include <thread>

#include "den/base/files.h"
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
#endif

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

} // namespace den::host
