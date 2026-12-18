// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "den/system/diagnostics.h"

#include <algorithm>
#include <chrono>
#include <string>

#include "den/base/files.h"
#include "den/base/json.h"
#include "den/base/log.h"
#include "den/base/zip_writer.h"
#include "den/store/settings.h"
#include "den/system/info.h"

namespace den::system {

namespace {

bool IsSensitiveKey(const std::string& key) {
    const std::string lower = ToLower(key);
    for (const char* token : {"token", "secret", "password", "passwd", "api_key", "_key", "auth",
                              "cert", "private", "pin", "cookie", "session"}) {
        if (lower.find(token) != std::string::npos) {
            return true;
        }
    }
    return false;
}

std::string RedactHomePath(const std::string& value, const std::string& data_dir_str) {
    std::string out = value;
    if (!data_dir_str.empty()) {
        std::size_t pos = 0;
        while ((pos = out.find(data_dir_str, pos)) != std::string::npos) {
            out.replace(pos, data_dir_str.size(), "<DATA_DIR>");
            pos += 10;
        }
    }
    return out;
}

JsonValue RedactJson(const JsonValue& in, const std::string& data_dir_str) {
    if (in.kind == JsonValue::Kind::String) {
        return JsonString(RedactHomePath(in.string, data_dir_str));
    }
    if (in.kind == JsonValue::Kind::Array) {
        JsonValue arr = JsonArray();
        for (const JsonValue& item : in.items) {
            arr.items.push_back(RedactJson(item, data_dir_str));
        }
        return arr;
    }
    if (in.kind == JsonValue::Kind::Object) {
        JsonValue obj = JsonObject();
        for (const auto& [k, v] : in.members) {
            if (IsSensitiveKey(k)) {
                obj.members.emplace_back(k, JsonString("<redacted>"));
            } else {
                obj.members.emplace_back(k, RedactJson(v, data_dir_str));
            }
        }
        return obj;
    }
    return in;
}

} // namespace

Result<std::filesystem::path> ExportDiagnostics(const std::filesystem::path& data_dir,
                                                const store::Settings* settings,
                                                const std::filesystem::path& output_zip) {
    const auto stamp = std::chrono::duration_cast<std::chrono::seconds>(
                           std::chrono::system_clock::now().time_since_epoch())
                           .count();
    const std::filesystem::path target =
        output_zip.empty()
            ? (data_dir / "diagnostics" / ("emuden-diagnostics-" + std::to_string(stamp) + ".zip"))
            : output_zip;

    ZipWriter zip(target);
    const std::string data_dir_str = PathToUtf8(data_dir);

    std::string sys_text = "Version: " + Describe() + "\n";
    sys_text += "Verbose logging: " + std::string(log::MinimumLevel() == log::Level::Debug ? "on" : "off") + "\n";
    sys_text += "Notes: ROMs, saves, states, BIOS files, keys, and tokens are excluded.\n";
    if (const Status st = zip.AddText("system.txt", sys_text); !st) {
        return st;
    }

    const std::filesystem::path log_file = log::CurrentFile().empty() ? (data_dir / "log.txt") : log::CurrentFile();
    if (auto txt = ReadTextFile(log_file)) {
        (void)zip.AddText("log.txt", RedactHomePath(*txt, data_dir_str));
    }
    std::filesystem::path prev_log = log_file;
    prev_log.replace_filename("log.prev.txt");
    if (auto txt = ReadTextFile(prev_log)) {
        (void)zip.AddText("log.prev.txt", RedactHomePath(*txt, data_dir_str));
    }

    if (settings != nullptr) {
        const JsonValue redacted = RedactJson(settings->StoredValues(), data_dir_str);
        (void)zip.AddText("settings_redacted.json", WriteJson(redacted));
    }

    if (const Status fin = zip.Finish(); !fin) {
        return fin;
    }
    return target;
}

} // namespace den::system
