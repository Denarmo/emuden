// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "den/streaming/types.h"

#include <algorithm>
#include <cctype>
#include <format>

#include "den/base/files.h"
#include "den/base/json.h"

namespace den::streaming {

namespace {

double NumberField(const JsonValue& obj, std::string_view key, double fallback) {
    const JsonValue* v = obj.Find(key);
    return (v && v->kind == JsonValue::Kind::Number) ? v->number : fallback;
}

bool BoolField(const JsonValue& obj, std::string_view key, bool fallback) {
    const JsonValue* v = obj.Find(key);
    return (v && v->kind == JsonValue::Kind::Bool) ? v->boolean : fallback;
}

JsonValue HostToJson(const HostProfile& host) {
    std::vector<JsonValue> app_items;
    app_items.reserve(host.apps.size());
    for (const RemoteApp& app : host.apps) {
        app_items.push_back(JsonObject({
            {"id", JsonNumber(app.id)},
            {"title", JsonString(app.title)},
            {"hdr_supported", JsonBool(app.hdr_supported)},
            {"is_steam", JsonBool(app.is_steam)},
            {"steam_appid", JsonString(app.steam_appid)},
            {"has_cover", JsonBool(app.has_cover)},
        }));
    }
    return JsonObject({
        {"id", JsonString(host.id)},
        {"name", JsonString(host.name)},
        {"address", JsonString(host.address)},
        {"http_port", JsonNumber(host.http_port)},
        {"https_port", JsonNumber(host.https_port)},
        {"mac", JsonString(host.mac)},
        {"unique_id", JsonString(host.unique_id)},
        {"paired", JsonBool(host.paired)},
        {"supports_apollo_virtual_display", JsonBool(host.supports_apollo_virtual_display)},
        {"virtual_display", JsonBool(host.virtual_display)},
        {"is_emuden_host", JsonBool(host.is_emuden_host)},
        {"rom_port", JsonNumber(host.rom_port)},
        {"gpu_name", JsonString(host.gpu_name)},
        {"optimal_summary", JsonString(host.optimal_summary)},
        {"app_id", JsonNumber(host.default_app_id)},
        {"app_name", JsonString(host.default_app_name)},
        {"client_cert_fingerprint", JsonString(host.client_cert_fingerprint)},
        {"server_cert_pem", JsonString(host.server_cert_pem)},
        {"last_rtt_ms", JsonNumber(host.last_rtt_ms)},
        {"last_tier", JsonString(host.last_tier)},
        {"apps", JsonArray(std::move(app_items))},
    });
}

Result<HostProfile> HostFromJson(const JsonValue& obj) {
    if (obj.kind != JsonValue::Kind::Object) {
        return Status::Fail("Host profile must be a JSON object.");
    }
    HostProfile host;
    host.id = Trim(obj.String("id"));
    host.name = Trim(obj.String("name"));
    host.address = Trim(obj.String("address"));
    if (host.address.empty()) {
        host.address = Trim(obj.String("host"));
    }
    if (host.address.empty()) {
        return Status::Fail("Host profile is missing an address.");
    }
    if (host.name.empty()) {
        host.name = host.address;
    }
    if (host.id.empty()) {
        host.id = std::format("{:016x}", Fnv1a(FNV_OFFSET, host.address.data(), host.address.size()));
    }
    const int http_port = static_cast<int>(NumberField(obj, "http_port", 47989.0));
    const int https_port = static_cast<int>(NumberField(obj, "https_port", 47984.0));
    host.http_port = static_cast<std::uint16_t>(std::clamp(http_port, 1, 65535));
    host.https_port = static_cast<std::uint16_t>(std::clamp(https_port, 1, 65535));
    host.mac = Trim(obj.String("mac"));
    host.unique_id = Trim(obj.String("unique_id"));
    host.paired = BoolField(obj, "paired", false);
    host.supports_apollo_virtual_display = BoolField(obj, "supports_apollo_virtual_display", false);
    host.virtual_display = BoolField(obj, "virtual_display", true);
    host.is_emuden_host = BoolField(obj, "is_emuden_host", false);
    const int rom_port = static_cast<int>(NumberField(obj, "rom_port", 0.0));
    host.rom_port = (rom_port > 0 && rom_port <= 65535) ? static_cast<std::uint16_t>(rom_port) : 0;
    host.gpu_name = Trim(obj.String("gpu_name"));
    host.optimal_summary = Trim(obj.String("optimal_summary"));
    host.default_app_id = static_cast<int>(NumberField(obj, "app_id", 0.0));
    host.default_app_name = Trim(obj.String("app_name"));
    if (host.default_app_name.empty()) {
        host.default_app_name = "Desktop";
    }
    host.client_cert_fingerprint = Trim(obj.String("client_cert_fingerprint"));
    host.server_cert_pem = obj.String("server_cert_pem");
    host.last_rtt_ms = NumberField(obj, "last_rtt_ms", -1.0);
    host.last_tier = Trim(obj.String("last_tier"));
    if (const JsonValue* apps = obj.Find("apps"); apps && apps->kind == JsonValue::Kind::Array) {
        for (const JsonValue& entry : apps->items) {
            if (entry.kind != JsonValue::Kind::Object) {
                continue;
            }
            RemoteApp app;
            app.id = static_cast<int>(NumberField(entry, "id", 0.0));
            app.title = Trim(entry.String("title"));
            app.hdr_supported = BoolField(entry, "hdr_supported", false);
            app.is_steam = BoolField(entry, "is_steam", false);
            app.steam_appid = Trim(entry.String("steam_appid"));
            app.has_cover = BoolField(entry, "has_cover", false);
            if (app.id != 0 && !app.title.empty()) {
                host.apps.push_back(std::move(app));
            }
        }
    }
    return host;
}

std::string SanitizeFilename(std::string_view name) {
    std::string out;
    out.reserve(name.size());
    for (const char c : name) {
        const auto u = static_cast<unsigned char>(c);
        if (std::isalnum(u) || c == '-' || c == '_' || c == ' ' || c == '.') {
            out += c;
        } else {
            out += '_';
        }
    }
    out = Trim(out);
    while (!out.empty() && (out.back() == '.' || out.back() == ' ')) {
        out.pop_back();
    }
    if (out.empty()) {
        out = "pc-host";
    }
    return out;
}

} // namespace

std::string ToString(Codec codec) {
    switch (codec) {
    case Codec::Auto:
        return "auto";
    case Codec::Av1:
        return "av1";
    case Codec::Hevc:
        return "hevc";
    case Codec::H264:
        return "h264";
    case Codec::DenWave:
        return "denwave";
    }
    return "auto";
}

std::string ToString(QualityPreset preset) {
    switch (preset) {
    case QualityPreset::Auto:
        return "auto";
    case QualityPreset::UltraLan:
        return "ultra_lan";
    case QualityPreset::Balanced:
        return "balanced";
    case QualityPreset::LowLatency:
        return "low_latency";
    case QualityPreset::Cellular:
        return "cellular";
    }
    return "auto";
}

std::string ToString(FramePacingMode mode) {
    switch (mode) {
    case FramePacingMode::WarpLowLatency:
        return "warp_low_latency";
    case FramePacingMode::Balanced:
        return "balanced";
    case FramePacingMode::Smooth:
        return "smooth";
    }
    return "warp_low_latency";
}

std::string ToString(AudioMode mode) {
    switch (mode) {
    case AudioMode::Stereo:
        return "stereo";
    case AudioMode::Surround51:
        return "surround51";
    case AudioMode::Surround71:
        return "surround71";
    }
    return "stereo";
}

std::string ToString(TrackpadMode mode) {
    switch (mode) {
    case TrackpadMode::Natural:
        return "natural";
    case TrackpadMode::Direct:
        return "direct";
    case TrackpadMode::Off:
        return "off";
    }
    return "natural";
}

std::string ToString(UpscalerMode mode) {
    switch (mode) {
    case UpscalerMode::Auto:
        return "auto";
    case UpscalerMode::Off:
        return "off";
    case UpscalerMode::Fsr1Sharp:
        return "fsr1_sharp";
    case UpscalerMode::Fsr1Smooth:
        return "fsr1_smooth";
    case UpscalerMode::Neural:
        return "neural";
    }
    return "auto";
}

std::string ToString(NetworkTier tier) {
    switch (tier) {
    case NetworkTier::UltraLan:
        return "ultra_lan";
    case NetworkTier::GoodWifi:
        return "good_wifi";
    case NetworkTier::FastWan:
        return "fast_wan";
    case NetworkTier::BalancedWan:
        return "balanced_wan";
    case NetworkTier::Constrained:
        return "constrained";
    case NetworkTier::Cellular:
        return "cellular";
    }
    return "good_wifi";
}

std::string TierLabel(NetworkTier tier) {
    switch (tier) {
    case NetworkTier::UltraLan:
        return "Ultra LAN";
    case NetworkTier::GoodWifi:
        return "Fast Wi-Fi";
    case NetworkTier::FastWan:
        return "Fast Internet";
    case NetworkTier::BalancedWan:
        return "Balanced WAN";
    case NetworkTier::Constrained:
        return "Constrained Wi-Fi";
    case NetworkTier::Cellular:
        return "Cellular / High Loss";
    }
    return "Fast Wi-Fi";
}

Codec ParseCodec(std::string_view text) {
    const std::string lower = ToLower(Trim(text));
    if (lower == "av1") {
        return Codec::Av1;
    }
    if (lower == "hevc" || lower == "h265" || lower == "h.265") {
        return Codec::Hevc;
    }
    if (lower == "h264" || lower == "avc" || lower == "h.264") {
        return Codec::H264;
    }
    if (lower == "denwave" || lower == "wavelet" || lower == "dwv1") {
        return Codec::DenWave;
    }
    return Codec::Auto;
}

QualityPreset ParseQualityPreset(std::string_view text) {
    const std::string lower = ToLower(Trim(text));
    if (lower == "ultra_lan") {
        return QualityPreset::UltraLan;
    }
    if (lower == "balanced") {
        return QualityPreset::Balanced;
    }
    if (lower == "low_latency") {
        return QualityPreset::LowLatency;
    }
    if (lower == "cellular") {
        return QualityPreset::Cellular;
    }
    return QualityPreset::Auto;
}

FramePacingMode ParseFramePacingMode(std::string_view text) {
    const std::string lower = ToLower(Trim(text));
    if (lower == "balanced") {
        return FramePacingMode::Balanced;
    }
    if (lower == "smooth") {
        return FramePacingMode::Smooth;
    }
    return FramePacingMode::WarpLowLatency;
}

AudioMode ParseAudioMode(std::string_view text) {
    const std::string lower = ToLower(Trim(text));
    if (lower == "surround51" || lower == "5.1") {
        return AudioMode::Surround51;
    }
    if (lower == "surround71" || lower == "7.1") {
        return AudioMode::Surround71;
    }
    return AudioMode::Stereo;
}

TrackpadMode ParseTrackpadMode(std::string_view text) {
    const std::string lower = ToLower(Trim(text));
    if (lower == "direct") {
        return TrackpadMode::Direct;
    }
    if (lower == "off" || lower == "touch" || lower == "direct_touch") {
        return TrackpadMode::Off;
    }
    return TrackpadMode::Natural;
}

UpscalerMode ParseUpscalerMode(std::string_view text) {
    const std::string lower = ToLower(Trim(text));
    if (lower == "off" || lower == "none" || lower == "bilinear") {
        return UpscalerMode::Off;
    }
    if (lower == "fsr1_sharp" || lower == "fsr1" || lower == "fsr") {
        return UpscalerMode::Fsr1Sharp;
    }
    if (lower == "fsr1_smooth") {
        return UpscalerMode::Fsr1Smooth;
    }
    if (lower == "neural" || lower == "cnn" || lower == "fsrcnnx") {
        return UpscalerMode::Neural;
    }
    return UpscalerMode::Auto;
}

int AudioChannelCount(AudioMode mode) {
    switch (mode) {
    case AudioMode::Stereo:
        return 2;
    case AudioMode::Surround51:
        return 6;
    case AudioMode::Surround71:
        return 8;
    }
    return 2;
}

std::string SerializeHostProfile(const HostProfile& host) {
    return WriteJson(HostToJson(host)) + "\n";
}

Result<HostProfile> ParseHostProfile(std::string_view json_text) {
    const std::optional<JsonValue> parsed = ParseJson(json_text);
    if (!parsed) {
        return Status::Fail("Invalid JSON in .artemis host profile.");
    }
    return HostFromJson(*parsed);
}

std::vector<HostProfile> LoadHostStore(const std::filesystem::path& file) {
    const std::optional<std::string> text = ReadTextFile(file);
    if (!text) {
        return {};
    }
    const std::optional<JsonValue> parsed = ParseJson(*text);
    if (!parsed || parsed->kind != JsonValue::Kind::Object) {
        return {};
    }
    const JsonValue* list = parsed->Find("hosts");
    if (!list || list->kind != JsonValue::Kind::Array) {
        return {};
    }
    std::vector<HostProfile> hosts;
    for (const JsonValue& item : list->items) {
        if (auto parsed_host = HostFromJson(item)) {
            hosts.push_back(parsed_host.take());
        }
    }
    return hosts;
}

Status SaveHostStore(const std::filesystem::path& file, const std::vector<HostProfile>& hosts) {
    std::error_code ec;
    if (file.has_parent_path()) {
        std::filesystem::create_directories(file.parent_path(), ec);
    }
    std::vector<JsonValue> items;
    items.reserve(hosts.size());
    for (const HostProfile& host : hosts) {
        items.push_back(HostToJson(host));
    }
    const JsonValue root = JsonObject({{"version", JsonNumber(1)}, {"hosts", JsonArray(std::move(items))}});
    if (!WriteFileAtomic(file, WriteJson(root) + "\n")) {
        return Status::Fail("Could not write Artemis host store.");
    }
    return {};
}

Result<std::filesystem::path> WriteHostShortcutFile(const std::filesystem::path& dir, const HostProfile& host) {
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    const std::string stem = SanitizeFilename(host.name.empty() ? host.address : host.name);
    const std::filesystem::path file = dir / PathFromUtf8(stem + ".artemis");
    if (!WriteFileAtomic(file, SerializeHostProfile(host))) {
        return Status::Fail("Could not write .artemis host shortcut file.");
    }
    return file;
}

std::vector<PairedPcTab> BuildPairedPcTabs(const std::vector<HostProfile>& hosts) {
    std::vector<PairedPcTab> tabs;
    for (const HostProfile& host : hosts) {
        if (!host.paired) {
            continue;
        }
        PairedPcTab tab;
        tab.host_id = host.id;
        tab.label = !host.name.empty() ? host.name : host.address;
        tab.address = host.address;
        tab.supports_apollo_virtual_display = host.supports_apollo_virtual_display;
        tab.is_emuden_host = host.is_emuden_host;
        tab.rom_port = host.rom_port;
        tab.last_rtt_ms = host.last_rtt_ms;
        tab.apps = host.apps;
        tabs.push_back(std::move(tab));
    }
    return tabs;
}

} // namespace den::streaming
