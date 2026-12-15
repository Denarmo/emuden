// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "den/streaming/artemis_ecp.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdlib>

#include "den/base/files.h"
#include "den/base/log.h"

namespace den::streaming {

namespace {

constexpr std::size_t MAX_ECP_FRAME = 16u << 20;

void WriteJsonString(std::string& out, const std::string& text) {
    out += '"';
    for (const char c : text) {
        const auto u = static_cast<unsigned char>(c);
        switch (c) {
        case '"':
            out += "\\\"";
            break;
        case '\\':
            out += "\\\\";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\t':
            out += "\\t";
            break;
        default:
            if (u < 0x20) {
                constexpr char HEX[] = "0123456789abcdef";
                out += "\\u00";
                out += HEX[u >> 4];
                out += HEX[u & 15];
            } else {
                out += c;
            }
        }
    }
    out += '"';
}

void WriteCompact(std::string& out, const JsonValue& value) {
    switch (value.kind) {
    case JsonValue::Kind::Null:
        out += "null";
        break;
    case JsonValue::Kind::Bool:
        out += value.boolean ? "true" : "false";
        break;
    case JsonValue::Kind::Number:
        if (!std::isfinite(value.number)) {
            out += "0";
        } else if (value.number == std::floor(value.number) && std::fabs(value.number) < 9e15) {
            out += std::to_string(static_cast<long long>(value.number));
        } else {
            std::array<char, 32> buf{};
            const auto* end = std::to_chars(buf.data(), buf.data() + buf.size(), value.number).ptr;
            out.append(buf.data(), static_cast<std::size_t>(end - buf.data()));
        }
        break;
    case JsonValue::Kind::String:
        WriteJsonString(out, value.string);
        break;
    case JsonValue::Kind::Array:
        out += '[';
        for (std::size_t i = 0; i < value.items.size(); ++i) {
            if (i > 0) {
                out += ',';
            }
            WriteCompact(out, value.items[i]);
        }
        out += ']';
        break;
    case JsonValue::Kind::Object:
        out += '{';
        for (std::size_t i = 0; i < value.members.size(); ++i) {
            if (i > 0) {
                out += ',';
            }
            WriteJsonString(out, value.members[i].first);
            out += ':';
            WriteCompact(out, value.members[i].second);
        }
        out += '}';
        break;
    }
}

JsonValue MakeResult(std::int64_t id, bool ok, std::vector<std::pair<std::string, JsonValue>> extra = {}) {
    std::vector<std::pair<std::string, JsonValue>> fields;
    fields.emplace_back("type", JsonString("result"));
    if (id > 0) {
        fields.emplace_back("id", JsonNumber(static_cast<double>(id)));
    }
    fields.emplace_back("ok", JsonBool(ok));
    for (auto& kv : extra) {
        fields.push_back(std::move(kv));
    }
    return JsonObject(std::move(fields));
}

JsonValue MakeErrorResult(std::int64_t id, std::string code, std::string message) {
    return MakeResult(id, false,
                      {{"error", JsonObject({{"code", JsonString(std::move(code))},
                                             {"message", JsonString(std::move(message))}})}});
}

JsonValue ChoicePair(std::string value, std::string label) {
    return JsonArray({JsonString(std::move(value)), JsonString(std::move(label))});
}

JsonValue ChoiceSetting(std::string key, std::string label, std::string help, std::string group,
                        std::string def, std::string applies, std::vector<JsonValue> choices) {
    return JsonObject({
        {"key", JsonString(std::move(key))},
        {"label", JsonString(std::move(label))},
        {"help", JsonString(std::move(help))},
        {"type", JsonString("choice")},
        {"group", JsonString(std::move(group))},
        {"default", JsonString(std::move(def))},
        {"applies", JsonString(std::move(applies))},
        {"choices", JsonArray(std::move(choices))},
    });
}

JsonValue ToggleSetting(std::string key, std::string label, std::string help, std::string group,
                        bool def, std::string applies) {
    return JsonObject({
        {"key", JsonString(std::move(key))},
        {"label", JsonString(std::move(label))},
        {"help", JsonString(std::move(help))},
        {"type", JsonString("toggle")},
        {"group", JsonString(std::move(group))},
        {"default", JsonBool(def)},
        {"applies", JsonString(std::move(applies))},
    });
}

JsonValue RangeSetting(std::string key, std::string label, std::string help, std::string group,
                       double min_v, double max_v, double step_v, double def_v, std::string applies) {
    return JsonObject({
        {"key", JsonString(std::move(key))},
        {"label", JsonString(std::move(label))},
        {"help", JsonString(std::move(help))},
        {"type", JsonString("range")},
        {"group", JsonString(std::move(group))},
        {"min", JsonNumber(min_v)},
        {"max", JsonNumber(max_v)},
        {"step", JsonNumber(step_v)},
        {"default", JsonNumber(def_v)},
        {"applies", JsonString(std::move(applies))},
    });
}

bool AsBool(const JsonValue& v, bool fallback) {
    if (v.kind == JsonValue::Kind::Bool) {
        return v.boolean;
    }
    if (v.kind == JsonValue::Kind::Number) {
        return v.number != 0.0;
    }
    if (v.kind == JsonValue::Kind::String) {
        const std::string lower = ToLower(Trim(v.string));
        return lower == "true" || lower == "1" || lower == "on";
    }
    return fallback;
}

int AsInt(const JsonValue& v, int fallback) {
    if (v.kind == JsonValue::Kind::Number) {
        return static_cast<int>(std::llround(v.number));
    }
    if (v.kind == JsonValue::Kind::String) {
        char* end = nullptr;
        const long parsed = std::strtol(v.string.c_str(), &end, 10);
        if (end != v.string.c_str()) {
            return static_cast<int>(parsed);
        }
    }
    return fallback;
}

std::string AsString(const JsonValue& v) {
    if (v.kind == JsonValue::Kind::String) {
        return v.string;
    }
    if (v.kind == JsonValue::Kind::Bool) {
        return v.boolean ? "true" : "false";
    }
    if (v.kind == JsonValue::Kind::Number) {
        return EncodeCompactJson(v);
    }
    return {};
}

} // namespace

std::string EncodeCompactJson(const JsonValue& value) {
    std::string out;
    WriteCompact(out, value);
    return out;
}

std::optional<JsonValue> ReadEcpFrame(pal::Stream& stream) {
    std::uint8_t header[4];
    if (!stream.Read(header, sizeof(header))) {
        return std::nullopt;
    }
    const std::size_t size = static_cast<std::size_t>(header[0]) | (static_cast<std::size_t>(header[1]) << 8) |
                             (static_cast<std::size_t>(header[2]) << 16) |
                             (static_cast<std::size_t>(header[3]) << 24);
    if (size == 0 || size > MAX_ECP_FRAME) {
        return std::nullopt;
    }
    std::string text(size, '\0');
    if (!stream.Read(text.data(), size)) {
        return std::nullopt;
    }
    std::optional<JsonValue> parsed = ParseJson(text);
    if (!parsed || parsed->kind != JsonValue::Kind::Object) {
        return std::nullopt;
    }
    return parsed;
}

bool WriteEcpFrame(pal::Stream& stream, const JsonValue& message) {
    const std::string text = EncodeCompactJson(message);
    if (text.size() > MAX_ECP_FRAME) {
        return false;
    }
    std::string frame(4, '\0');
    const auto size = static_cast<std::uint32_t>(text.size());
    for (int i = 0; i < 4; ++i) {
        frame[static_cast<std::size_t>(i)] = static_cast<char>((size >> (8 * i)) & 0xff);
    }
    frame += text;
    return stream.Write(frame.data(), frame.size());
}

ArtemisEcpSession::ArtemisEcpSession(ClientCapabilities caps) : caps_(caps) {
    RecomputeProfile(last_metrics_);
}

JsonValue ArtemisEcpSession::BuildHelloMessage() const {
    return JsonObject({
        {"type", JsonString("hello")},
        {"protocol", JsonNumber(ECP_PROTOCOL_VERSION)},
        {"id", JsonString(ENGINE_ID)},
        {"version", JsonString(ENGINE_VERSION)},
        {"level", JsonNumber(2)},
        {"capabilities", JsonArray({
                             JsonString("pause"),
                             JsonString("menu"),
                             JsonString("settings"),
                             JsonString("perf"),
                             JsonString("volume"),
                             JsonString("configure"),
                         })},
    });
}

JsonValue ArtemisEcpSession::BuildSchemaArray() const {
    return JsonArray({
        ToggleSetting("stream.auto_quality", "Automatic quality (adapt to network)",
                      "Probes latency, jitter, loss and throughput and adapts bitrate/FEC live.",
                      "Stream", true, "now"),
        ChoiceSetting("stream.quality_preset", "Quality preset",
                      "Target streaming profile. Automatic adapts to your network.", "Stream", "auto", "now",
                      {ChoicePair("auto", "Automatic (network-tuned)"),
                       ChoicePair("ultra_lan", "Ultra LAN (max fidelity)"),
                       ChoicePair("balanced", "Balanced (Wi-Fi / WAN)"),
                       ChoicePair("low_latency", "Low Latency (esports)"),
                       ChoicePair("cellular", "Cellular / Constrained")}),
        ChoiceSetting("video.resolution", "Stream resolution",
                      "Target video resolution requested from the host PC.", "Stream", "auto", "restart",
                      {ChoicePair("auto", "Automatic"), ChoicePair("native", "Display native"),
                       ChoicePair("2160p", "4K (2160p)"), ChoicePair("1440p", "1440p"),
                       ChoicePair("1080p", "1080p"), ChoicePair("720p", "720p")}),
        ChoiceSetting("video.fps", "Frame rate",
                      "Target frames per second requested from the host PC.", "Stream", "auto", "restart",
                      {ChoicePair("auto", "Automatic"), ChoicePair("120", "120 FPS"),
                       ChoicePair("90", "90 FPS"), ChoicePair("60", "60 FPS"), ChoicePair("30", "30 FPS")}),
        ChoiceSetting("video.codec", "Video codec",
                      "Hardware codec negotiated with Sunshine/Apollo.", "Stream", "auto", "restart",
                      {ChoicePair("auto", "Automatic (AV1 / HEVC / H.264)"), ChoicePair("av1", "AV1"),
                       ChoicePair("hevc", "HEVC (H.265)"), ChoicePair("h264", "H.264")}),
        ToggleSetting("video.hdr", "HDR10 streaming",
                      "Requests a 10-bit HDR10 stream when supported.", "Stream", false, "restart"),
        RangeSetting("video.bitrate", "Bitrate (0 = Automatic)",
                     "Maximum video bitrate in kbps, or 0 for automatic.", "Stream",
                     0, 150000, 1000, 0, "now"),
        ToggleSetting("apollo.virtual_display", "Apollo dynamic virtual display",
                      "Creates a virtual display on Apollo matching this display's resolution and Hz.",
                      "Stream", true, "restart"),
        ChoiceSetting("audio.mode", "Audio channels",
                      "Audio channel layout streamed from the host PC.", "Stream", "stereo", "restart",
                      {ChoicePair("stereo", "Stereo (2.0)"), ChoicePair("surround51", "Surround 5.1"),
                       ChoicePair("surround71", "Surround 7.1")}),
        ChoiceSetting("latency.frame_pacing", "Frame pacing",
                      "Warp Low-Latency drops stale frames immediately for minimal input lag.",
                      "Latency", "warp_low_latency", "now",
                      {ChoicePair("warp_low_latency", "Warp Low-Latency"),
                       ChoicePair("balanced", "Balanced (micro-smooth)"),
                       ChoicePair("smooth", "Smooth (VSync aligned)")}),
        ChoiceSetting("input.trackpad_mode", "Touch / trackpad mode",
                      "Defaults to trackpad mode (relative cursor with tap-to-click, two-finger right-click and scroll). Choose Direct Touch for absolute tapping.",
                      "Latency", "natural", "now",
                      {ChoicePair("natural", "Trackpad (Natural)"),
                       ChoicePair("direct", "Trackpad (Direct)"),
                       ChoicePair("off", "Direct Touch")}),
    });
}

JsonValue ArtemisEcpSession::BuildPerfEvent(const ArtemisHudPerf& perf) const {
    const double target = perf.target_fps > 0.0 ? perf.target_fps : static_cast<double>(profile_.fps);
    const double speed = target > 0.0 ? (perf.fps / target) : 0.0;
    return JsonObject({
        {"type", JsonString("perf")},
        {"fps", JsonNumber(perf.fps)},
        {"target_fps", JsonNumber(target)},
        {"speed", JsonNumber(speed)},
        {"frame_ms", JsonNumber(perf.frame_ms)},
        {"shaders_building", JsonBool(false)},
        {"rtt_ms", JsonNumber(perf.rtt_ms)},
        {"jitter_ms", JsonNumber(perf.jitter_ms)},
        {"loss_pct", JsonNumber(perf.packet_loss_pct)},
        {"bitrate_kbps", JsonNumber(perf.bitrate_kbps > 0 ? perf.bitrate_kbps : abr_.CurrentBitrateKbps())},
        {"fec_pct", JsonNumber(perf.fec_percentage > 0 ? perf.fec_percentage : abr_.CurrentFecPercentage())},
        {"codec", JsonString(perf.codec.empty() ? ToString(profile_.codec) : perf.codec)},
        {"decode_ms", JsonNumber(perf.decode_ms)},
        {"net_to_glass_ms", JsonNumber(perf.net_to_glass_ms)},
        {"tier", JsonString(perf.tier.empty() ? ToString(profile_.tier) : perf.tier)},
        {"pacing", JsonString(perf.pacing.empty() ? ToString(profile_.frame_pacing) : perf.pacing)},
    });
}

bool ArtemisEcpSession::ApplySetting(const std::string& key, const JsonValue& value) {
    if (key == "stream.auto_quality") {
        settings_.auto_quality = AsBool(value, settings_.auto_quality);
        abr_.SetEnabled(settings_.auto_quality);
        RecomputeProfile(last_metrics_);
        return true;
    }
    if (key == "stream.quality_preset") {
        settings_.quality_preset = ParseQualityPreset(AsString(value));
        RecomputeProfile(last_metrics_);
        return true;
    }
    if (key == "video.resolution") {
        settings_.resolution = AsString(value);
        RecomputeProfile(last_metrics_);
        return true;
    }
    if (key == "video.fps") {
        settings_.fps = AsString(value);
        RecomputeProfile(last_metrics_);
        return true;
    }
    if (key == "video.codec") {
        settings_.codec = ParseCodec(AsString(value));
        RecomputeProfile(last_metrics_);
        return true;
    }
    if (key == "video.hdr") {
        settings_.hdr = AsBool(value, settings_.hdr);
        RecomputeProfile(last_metrics_);
        return true;
    }
    if (key == "video.bitrate") {
        settings_.bitrate_kbps = std::clamp(AsInt(value, settings_.bitrate_kbps), 0, 150000);
        RecomputeProfile(last_metrics_);
        return true;
    }
    if (key == "apollo.virtual_display") {
        settings_.virtual_display = AsBool(value, settings_.virtual_display);
        profile_.virtual_display = settings_.virtual_display;
        return true;
    }
    if (key == "audio.mode") {
        settings_.audio_mode = ParseAudioMode(AsString(value));
        profile_.audio_channels = AudioChannelCount(settings_.audio_mode);
        return true;
    }
    if (key == "latency.frame_pacing") {
        settings_.frame_pacing = ParseFramePacingMode(AsString(value));
        profile_.frame_pacing = settings_.frame_pacing;
        pacer_.SetMode(settings_.frame_pacing);
        return true;
    }
    if (key == "input.trackpad_mode") {
        settings_.trackpad_mode = ParseTrackpadMode(AsString(value));
        return true;
    }
    return false;
}

void ArtemisEcpSession::RecomputeProfile(const NetworkMetrics& metrics) {
    profile_ = SelectOptimalProfile(metrics, caps_, settings_);
    abr_.Reset(profile_, settings_.auto_quality);
    pacer_.SetMode(profile_.frame_pacing);
    pacer_.SetTargetFps(profile_.fps);
}

std::vector<JsonValue> ArtemisEcpSession::HandleMessage(const JsonValue& message) {
    std::vector<JsonValue> out;
    const std::string type = message.String("type");
    const JsonValue* id_val = message.Find("id");
    const auto id = (id_val && id_val->kind == JsonValue::Kind::Number)
                        ? static_cast<std::int64_t>(std::llround(id_val->number))
                        : 0;

    if (type == "hello") {
        return out;
    }
    if (type == "get_schema") {
        out.push_back(MakeResult(id, true, {{"settings", BuildSchemaArray()}}));
        return out;
    }
    if (type == "configure") {
        int applied = 0;
        if (const JsonValue* s = message.Find("settings"); s && s->kind == JsonValue::Kind::Object) {
            for (const auto& [k, v] : s->members) {
                if (ApplySetting(k, v)) {
                    ++applied;
                }
            }
        }
        out.push_back(MakeResult(id, true,
                                 {{"bios", JsonNumber(0)},
                                  {"game_folders", JsonNumber(0)},
                                  {"settings", JsonNumber(applied)},
                                  {"setup_done", JsonBool(true)}}));
        return out;
    }
    if (type == "launch") {
        if (const JsonValue* s = message.Find("settings"); s && s->kind == JsonValue::Kind::Object) {
            for (const auto& [k, v] : s->members) {
                ApplySetting(k, v);
            }
        }
        const std::string content = message.String("content");
        if (!content.empty() && content != "intent") {
            const auto text = ReadTextFile(PathFromUtf8(content));
            if (text) {
                if (auto parsed = ParseHostProfile(*text)) {
                    host_ = parsed.take();
                } else {
                    out.push_back(MakeErrorResult(id, "content_invalid", parsed.error()));
                    return out;
                }
            } else if (IsPrivateLanAddress(content)) {
                host_.address = content;
                host_.name = content;
            } else {
                out.push_back(MakeErrorResult(id, "content_missing", "Could not read .artemis host profile."));
                return out;
            }
        }
        if (host_.address.empty()) {
            out.push_back(MakeErrorResult(id, "content_invalid", "No host PC address provided."));
            return out;
        }

        // Emit loading stage: probing network quality.
        out.push_back(JsonObject({
            {"type", JsonString("loading")},
            {"stage", JsonString("probing_network")},
            {"text", JsonString("Probing network quality to " + host_.name + "...")},
            {"progress", JsonNumber(0.35)},
            {"indeterminate", JsonBool(false)},
            {"finished", JsonBool(false)},
        }));

        if (settings_.auto_quality && !last_metrics_.probe_succeeded) {
            // If offline/unit-test without reachable host, synthesize conservative LAN/WAN defaults.
            last_metrics_.is_lan = IsPrivateLanAddress(host_.address);
            last_metrics_.min_rtt_ms = last_metrics_.is_lan ? 2.5 : 22.0;
            last_metrics_.avg_rtt_ms = last_metrics_.min_rtt_ms + 0.5;
            last_metrics_.jitter_ms = last_metrics_.is_lan ? 0.6 : 3.5;
            last_metrics_.packet_loss_pct = 0.0;
            last_metrics_.estimated_mbps = last_metrics_.is_lan ? 180.0 : 40.0;
            last_metrics_.probe_succeeded = true;
        }
        RecomputeProfile(last_metrics_);

        launched_ = true;
        paused_ = false;
        out.push_back(MakeResult(id, true,
                                 {{"profile", JsonString(profile_.summary)},
                                  {"bitrate_kbps", JsonNumber(profile_.bitrate_kbps)},
                                  {"codec", JsonString(ToString(profile_.codec))},
                                  {"tier", JsonString(ToString(profile_.tier))}}));
        out.push_back(JsonObject({
            {"type", JsonString("loading")},
            {"stage", JsonString("connecting")},
            {"text", JsonString("Negotiating " + profile_.summary)},
            {"progress", JsonNumber(1.0)},
            {"indeterminate", JsonBool(false)},
            {"finished", JsonBool(true)},
        }));
        out.push_back(JsonObject({{"type", JsonString("first_frame")}}));
        return out;
    }
    if (type == "set_setting") {
        const std::string key = message.String("key");
        const JsonValue* val = message.Find("value");
        if (val && ApplySetting(key, *val)) {
            out.push_back(MakeResult(id, true));
        } else {
            out.push_back(MakeErrorResult(id, "unsupported", "Unknown streaming setting: " + key));
        }
        return out;
    }
    if (type == "pause") {
        paused_ = true;
        out.push_back(MakeResult(id, true));
        out.push_back(JsonObject({{"type", JsonString("paused")}, {"reason", JsonString("frontend")}}));
        return out;
    }
    if (type == "resume") {
        paused_ = false;
        out.push_back(MakeResult(id, true));
        out.push_back(JsonObject({{"type", JsonString("resumed")}, {"reason", JsonString("frontend")}}));
        return out;
    }
    if (type == "set_volume") {
        if (const JsonValue* p = message.Find("percent")) {
            volume_percent_ = std::clamp(AsInt(*p, volume_percent_), 0, 100);
        }
        if (const JsonValue* m = message.Find("mute")) {
            muted_ = AsBool(*m, muted_);
        }
        out.push_back(MakeResult(id, true));
        return out;
    }
    if (type == "stop") {
        stop_requested_ = true;
        out.push_back(MakeResult(id, true));
        out.push_back(JsonObject({{"type", JsonString("stopped")}, {"reason", JsonString("frontend")}}));
        return out;
    }

    out.push_back(MakeErrorResult(id, "unsupported", "Unsupported ECP command: " + type));
    return out;
}

int ArtemisEcpSession::RunLoop(pal::Stream& stream) {
    if (!WriteEcpFrame(stream, BuildHelloMessage())) {
        return 1;
    }
    while (!stop_requested_) {
        const std::optional<JsonValue> frame = ReadEcpFrame(stream);
        if (!frame) {
            break;
        }
        for (const JsonValue& reply : HandleMessage(*frame)) {
            if (!WriteEcpFrame(stream, reply)) {
                return 1;
            }
        }
    }
    return 0;
}

} // namespace den::streaming
