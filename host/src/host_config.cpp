// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "den/host/host_config.h"

#include <algorithm>
#include <format>
#include <random>

#include "den/base/files.h"
#include "den/base/json.h"

#ifdef _WIN32
#include <windows.h>
#endif

namespace den::host {

namespace {

std::string DefaultComputerName() {
#ifdef _WIN32
    wchar_t buf[MAX_COMPUTERNAME_LENGTH + 1]{};
    DWORD len = MAX_COMPUTERNAME_LENGTH + 1;
    if (GetComputerNameW(buf, &len) && len > 0) {
        int needed = WideCharToMultiByte(CP_UTF8, 0, buf, static_cast<int>(len), nullptr, 0, nullptr, nullptr);
        if (needed > 0) {
            std::string out(static_cast<std::size_t>(needed), '\0');
            WideCharToMultiByte(CP_UTF8, 0, buf, static_cast<int>(len), out.data(), needed, nullptr, nullptr);
            if (!out.empty()) {
                return out;
            }
        }
    }
#endif
    return "EmuDEN-PC";
}

std::string NewUuidString() {
    std::random_device rd;
    std::uint64_t a = (static_cast<std::uint64_t>(rd()) << 32) | rd();
    std::uint64_t b = (static_cast<std::uint64_t>(rd()) << 32) | rd();
    a = (a & 0xFFFFFFFFFFFF0FFFull) | 0x0000000000004000ull;
    b = (b & 0x3FFFFFFFFFFFFFFFull) | 0x8000000000000000ull;
    return std::format("{:08x}-{:04x}-{:04x}-{:04x}-{:012x}",
                       static_cast<std::uint32_t>(a >> 32),
                       static_cast<std::uint16_t>((a >> 16) & 0xFFFFu),
                       static_cast<std::uint16_t>(a & 0xFFFFu),
                       static_cast<std::uint16_t>(b >> 48),
                       static_cast<std::uint64_t>(b & 0xFFFFFFFFFFFFull));
}

bool BoolVal(const JsonValue& o, std::string_view key, bool fallback) {
    const JsonValue* v = o.Find(key);
    return (v && v->kind == JsonValue::Kind::Bool) ? v->boolean : fallback;
}

double NumVal(const JsonValue& o, std::string_view key, double fallback) {
    const JsonValue* v = o.Find(key);
    return (v && v->kind == JsonValue::Kind::Number) ? v->number : fallback;
}

} // namespace

std::filesystem::path HostDir(const std::filesystem::path& user_data_dir) {
    return user_data_dir / "host";
}

std::filesystem::path HostConfigPath(const std::filesystem::path& user_data_dir) {
    return HostDir(user_data_dir) / "host_config.json";
}

std::filesystem::path HostStatusPath(const std::filesystem::path& user_data_dir) {
    return HostDir(user_data_dir) / "status.json";
}

HostConfig LoadOrCreateHostConfig(const std::filesystem::path& user_data_dir) {
    HostConfig cfg;
    bool dirty = false;
    const std::filesystem::path path = HostConfigPath(user_data_dir);
    if (const auto text = ReadTextFile(path)) {
        if (const auto parsed = ParseJson(*text); parsed && parsed->kind == JsonValue::Kind::Object) {
            cfg.host_name = Trim(parsed->String("host_name"));
            cfg.unique_id = Trim(parsed->String("unique_id"));
            cfg.preferred_http_port =
                static_cast<std::uint16_t>(std::clamp(static_cast<int>(NumVal(*parsed, "preferred_http_port", 47989)), 1, 65535));
            cfg.preferred_https_port =
                static_cast<std::uint16_t>(std::clamp(static_cast<int>(NumVal(*parsed, "preferred_https_port", 47984)), 1, 65535));
            cfg.preferred_rtsp_port =
                static_cast<std::uint16_t>(std::clamp(static_cast<int>(NumVal(*parsed, "preferred_rtsp_port", 48010)), 1, 65535));
            cfg.preferred_rom_port =
                static_cast<std::uint16_t>(std::clamp(static_cast<int>(NumVal(*parsed, "preferred_rom_port", 47970)), 1, 65535));
            cfg.auto_optimize = BoolVal(*parsed, "auto_optimize", true);
            cfg.isolate_virtual_display = BoolVal(*parsed, "isolate_virtual_display", true);
            cfg.mute_host_audio = BoolVal(*parsed, "mute_host_audio", true);
            cfg.serve_lan_roms = BoolVal(*parsed, "serve_lan_roms", true);
            cfg.expose_steam_library = BoolVal(*parsed, "expose_steam_library", true);
            const int ver = static_cast<int>(NumVal(*parsed, "config_version", 1));
            cfg.auto_approve_lan_pin = BoolVal(*parsed, "auto_approve_lan_pin", true);
            cfg.enable_parent_lan_bridge = BoolVal(*parsed, "enable_parent_lan_bridge", true);
            cfg.enable_internet_streaming = BoolVal(*parsed, "enable_internet_streaming", true);
            cfg.config_version = ver;
            if (ver < 2) {
                cfg.auto_approve_lan_pin = true;
                cfg.config_version = 2;
                dirty = true;
            }
            cfg.max_bitrate_kbps =
                std::clamp(static_cast<int>(NumVal(*parsed, "max_bitrate_kbps", 120000)), 5000, 250000);
            cfg.target_fps_cap = std::clamp(static_cast<int>(NumVal(*parsed, "target_fps_cap", 120)), 30, 240);
            cfg.preferred_codec = ToLower(Trim(parsed->String("preferred_codec")));
            if (cfg.preferred_codec.empty()) {
                cfg.preferred_codec = "auto";
            }
            cfg.fec_percentage = std::clamp(static_cast<int>(NumVal(*parsed, "fec_percentage", 15)), 0, 50);
            if (const JsonValue* subs = parsed->Find("extra_parent_subnets");
                subs && subs->kind == JsonValue::Kind::Array) {
                for (const JsonValue& item : subs->items) {
                    if (item.kind == JsonValue::Kind::String) {
                        const std::string s = Trim(item.string);
                        if (!s.empty()) {
                            cfg.extra_parent_subnets.push_back(s);
                        }
                    }
                }
            }
        } else {
            dirty = true;
        }
    } else {
        dirty = true;
    }

    if (cfg.host_name.empty()) {
        cfg.host_name = DefaultComputerName();
        dirty = true;
    }
    if (cfg.unique_id.empty()) {
        cfg.unique_id = NewUuidString();
        dirty = true;
    }
    if (dirty && !user_data_dir.empty()) {
        (void)SaveHostConfig(user_data_dir, cfg);
    }
    return cfg;
}

Status SaveHostConfig(const std::filesystem::path& user_data_dir, const HostConfig& cfg) {
    std::error_code ec;
    std::filesystem::create_directories(HostDir(user_data_dir), ec);
    const JsonValue root = JsonObject({
        {"host_name", JsonString(cfg.host_name)},
        {"unique_id", JsonString(cfg.unique_id)},
        {"preferred_http_port", JsonNumber(cfg.preferred_http_port)},
        {"preferred_https_port", JsonNumber(cfg.preferred_https_port)},
        {"preferred_rtsp_port", JsonNumber(cfg.preferred_rtsp_port)},
        {"preferred_rom_port", JsonNumber(cfg.preferred_rom_port)},
        {"auto_optimize", JsonBool(cfg.auto_optimize)},
        {"isolate_virtual_display", JsonBool(cfg.isolate_virtual_display)},
        {"mute_host_audio", JsonBool(cfg.mute_host_audio)},
        {"serve_lan_roms", JsonBool(cfg.serve_lan_roms)},
        {"expose_steam_library", JsonBool(cfg.expose_steam_library)},
        {"auto_approve_lan_pin", JsonBool(cfg.auto_approve_lan_pin)},
        {"enable_parent_lan_bridge", JsonBool(cfg.enable_parent_lan_bridge)},
        {"enable_internet_streaming", JsonBool(cfg.enable_internet_streaming)},
        {"config_version", JsonNumber(cfg.config_version)},
        {"max_bitrate_kbps", JsonNumber(cfg.max_bitrate_kbps)},
        {"target_fps_cap", JsonNumber(cfg.target_fps_cap)},
        {"preferred_codec", JsonString(cfg.preferred_codec)},
        {"fec_percentage", JsonNumber(cfg.fec_percentage)},
        {"extra_parent_subnets",
         [&] {
             JsonValue arr;
             arr.kind = JsonValue::Kind::Array;
             for (const std::string& s : cfg.extra_parent_subnets) {
                 arr.items.push_back(JsonString(s));
             }
             return arr;
         }()},
    });
    if (!WriteFileAtomic(HostConfigPath(user_data_dir), WriteJson(root) + "\n")) {
        return Status::Fail("Could not write host_config.json.");
    }
    return {};
}

} // namespace den::host
