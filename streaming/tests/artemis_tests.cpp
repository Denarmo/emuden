// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Unit tests for EmuDEN's Artemis PC Streaming engine:
// - Adaptive internet-quality tier selection across LAN / Wi-Fi / WAN / Constrained / Cellular
// - Mid-stream GCC/AIMD congestion control (cut on loss/RTT spike, decode guard, IDR cooldown, ramp-up)
// - Artemis Warp vs Balanced vs Smooth frame pacing and stale-frame drop latency stats
// - GF(256) multi-shard Cauchy FEC encoding, packet reordering, erasure recovery, and NACK/IDR triggers
// - Moonlight / Sunshine / Apollo XML parsing, Apollo virtual display launch URLs, RTSP/SDP, mDNS
// - Gamepad/mouse/keyboard/rumble packet codec and Artemis Natural trackpad acceleration
// - .artemis host profile JSON serialization and ECP Level 2 session handshake

#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include "den/base/files.h"
#include "den/base/hash.h"
#include "den/base/json.h"
#include "den/platform/artemis_crypto.h"
#include "den/platform/net.h"
#include "den/platform/pal.h"
#include "den/streaming/artemis_ecp.h"
#include "den/streaming/denwave.h"
#include "den/streaming/fec_reassembler.h"
#include "den/streaming/frame_pacer.h"
#include "den/streaming/gdrive_rendezvous.h"
#include "den/streaming/moonlight_protocol.h"
#include "den/streaming/network_quality.h"
#include "den/streaming/reverse_bridge.h"
#include "den/streaming/stream_session.h"
#include "den/streaming/stun.h"
#include "den/streaming/udp_reliable.h"
#include "den/streaming/types.h"

using Catch::Approx;
using namespace den::streaming;

namespace {

NetworkMetrics MakeMetrics(double min_rtt, double jitter, double loss, double mbps, bool lan) {
    NetworkMetrics m;
    m.min_rtt_ms = min_rtt;
    m.avg_rtt_ms = min_rtt + jitter * 0.5;
    m.p95_rtt_ms = min_rtt + jitter * 1.5;
    m.jitter_ms = jitter;
    m.packet_loss_pct = loss;
    m.estimated_mbps = mbps;
    m.samples_sent = 10;
    m.samples_received = static_cast<int>(std::lround(10.0 * (1.0 - loss / 100.0)));
    m.is_lan = lan;
    m.probe_succeeded = true;
    return m;
}

ClientCapabilities Handheld120HzHdrCaps() {
    ClientCapabilities caps;
    caps.display_width = 1920;
    caps.display_height = 1080;
    caps.display_refresh_hz = 120;
    caps.supports_hdr = true;
    caps.supports_av1 = true;
    caps.supports_hevc = true;
    caps.supports_h264 = true;
    caps.is_handheld = true;
    caps.is_metered = false;
    return caps;
}

} // namespace

TEST_CASE("network quality: computes RTT, jitter, loss and LAN locality from samples") {
    CHECK(IsPrivateLanAddress("192.168.1.50"));
    CHECK(IsPrivateLanAddress("10.0.0.12"));
    CHECK(IsPrivateLanAddress("172.20.4.9"));
    CHECK(IsPrivateLanAddress("127.0.0.1"));
    CHECK_FALSE(IsPrivateLanAddress("8.8.8.8"));
    CHECK_FALSE(IsPrivateLanAddress("not-an-ip"));

    const NetworkMetrics m = ComputeMetricsFromSamples({2.0, 2.5, 2.2, -1.0, 3.0}, 1024, 0.05, true);
    CHECK(m.probe_succeeded);
    CHECK(m.samples_sent == 5);
    CHECK(m.samples_received == 4);
    CHECK(m.packet_loss_pct == Approx(20.0));
    CHECK(m.min_rtt_ms == Approx(2.0));
    CHECK(m.avg_rtt_ms == Approx(2.425));
    CHECK(m.jitter_ms > 0.0);
    CHECK(m.estimated_mbps > 0.5);
}

TEST_CASE("network quality: selects optimal initial profiles across LAN, Wi-Fi, WAN and cellular tiers") {
    const ClientCapabilities caps = Handheld120HzHdrCaps();
    const StreamSettings auto_settings; // auto_quality = true

    // 1. Ultra LAN (Gigabit / Wi-Fi 6E): native 1080p@120, AV1, high bitrate, Warp Low-Latency, 10% FEC, HDR off by default.
    const ResolvedStreamProfile lan =
        SelectOptimalProfile(MakeMetrics(1.8, 0.4, 0.0, 220.0, true), caps, auto_settings);
    CHECK(lan.tier == NetworkTier::UltraLan);
    CHECK(lan.width == 1920);
    CHECK(lan.height == 1080);
    CHECK(lan.fps == 120);
    CHECK(lan.codec == Codec::Av1);
    CHECK_FALSE(lan.hdr);
    CHECK(lan.bitrate_kbps >= 60000);
    CHECK(lan.fec_percentage == 10);
    CHECK(lan.frame_pacing == FramePacingMode::WarpLowLatency);

    // 2. Good Wi-Fi (including 6-12 ms LAN Wi-Fi): matches screen refresh (120 FPS), AV1/HEVC, moderate bitrate, 15% FEC, Warp, HDR off.
    const ResolvedStreamProfile wifi =
        SelectOptimalProfile(MakeMetrics(6.5, 2.1, 0.2, 65.0, true), caps, auto_settings);
    CHECK(wifi.tier == NetworkTier::GoodWifi);
    CHECK(wifi.fps == 120);
    CHECK(wifi.bitrate_kbps >= 25000);
    CHECK(wifi.bitrate_kbps < lan.bitrate_kbps);
    CHECK(wifi.fec_percentage == 15);
    CHECK(wifi.frame_pacing == FramePacingMode::WarpLowLatency);
    CHECK_FALSE(wifi.hdr);

    // 2a. Clean low-jitter Wi-Fi LAN (6.5 ms RTT, 0.3 ms jitter, 0% loss) avoids the old 35 Mbps bottleneck.
    const NetworkMetrics clean_wifi_m = ComputeMetricsFromSamples({6.5, 6.8, 6.4, 6.7, 6.6}, 0, 0.04, true);
    CHECK(clean_wifi_m.estimated_mbps >= 140.0);
    const ResolvedStreamProfile clean_wifi = SelectOptimalProfile(clean_wifi_m, caps, auto_settings);
    CHECK(clean_wifi.tier == NetworkTier::GoodWifi);
    CHECK(clean_wifi.width == 1920);
    CHECK(clean_wifi.height == 1080);
    CHECK(clean_wifi.fps == 120);
    CHECK(clean_wifi.bitrate_kbps >= 60000);
    CHECK(clean_wifi.frame_pacing == FramePacingMode::WarpLowLatency);

    // 2b. 144 Hz display follows panel refresh on LAN while WAN caps at 60 FPS and Cellular at 30 FPS.
    ClientCapabilities caps144 = caps;
    caps144.display_refresh_hz = 144;
    CHECK(SelectOptimalProfile(MakeMetrics(6.5, 1.5, 0.0, 85.0, true), caps144, auto_settings).fps == 144);
    CHECK(SelectOptimalProfile(MakeMetrics(42.0, 9.0, 1.5, 18.0, false), caps144, auto_settings).fps == 60);

    // 2c. Explicit HDR setting enables HDR only when supported by display.
    StreamSettings hdr_settings = auto_settings;
    hdr_settings.hdr = true;
    CHECK(SelectOptimalProfile(MakeMetrics(1.8, 0.4, 0.0, 220.0, true), caps, hdr_settings).hdr);
    ClientCapabilities sdr_caps = caps;
    sdr_caps.supports_hdr = false;
    CHECK_FALSE(SelectOptimalProfile(MakeMetrics(1.8, 0.4, 0.0, 220.0, true), sdr_caps, hdr_settings).hdr);

    // 3. Balanced WAN: 1080p@60, lower bitrate, Balanced pacing, 20% FEC, SDR.
    const ResolvedStreamProfile wan =
        SelectOptimalProfile(MakeMetrics(42.0, 9.0, 1.5, 18.0, false), caps, auto_settings);
    CHECK(wan.tier == NetworkTier::BalancedWan);
    CHECK(wan.fps == 60);
    CHECK(wan.bitrate_kbps <= 16000);
    CHECK(wan.fec_percentage == 20);
    CHECK(wan.frame_pacing == FramePacingMode::Balanced);
    CHECK_FALSE(wan.hdr);

    // 4. Cellular / High loss: 720p@30, low bitrate, Smooth pacing, 30% FEC, HEVC/H264.
    const ResolvedStreamProfile cell =
        SelectOptimalProfile(MakeMetrics(145.0, 32.0, 7.5, 4.0, false), caps, auto_settings);
    CHECK(cell.tier == NetworkTier::Cellular);
    CHECK(cell.height == 720);
    CHECK(cell.fps == 30);
    CHECK(cell.bitrate_kbps <= 6000);
    CHECK(cell.fec_percentage == 30);
    CHECK(cell.frame_pacing == FramePacingMode::Smooth);
    CHECK(cell.codec == Codec::Hevc);

    // 5. Manual overrides respected when auto_quality is off.
    StreamSettings manual;
    manual.auto_quality = false;
    manual.resolution = "1440p";
    manual.fps = "60";
    manual.codec = Codec::H264;
    manual.bitrate_kbps = 32000;
    manual.frame_pacing = FramePacingMode::Smooth;
    const ResolvedStreamProfile custom =
        SelectOptimalProfile(MakeMetrics(2.0, 0.3, 0.0, 200.0, true), caps, manual);
    CHECK(custom.width == 2560);
    CHECK(custom.height == 1440);
    CHECK(custom.fps == 60);
    CHECK(custom.codec == Codec::H264);
    CHECK(custom.bitrate_kbps == 32000);
    CHECK(custom.frame_pacing == FramePacingMode::Smooth);
}

TEST_CASE("network quality: mid-stream AIMD controller cuts on congestion, recovers on clean link, guards IDR cooldown") {
    ResolvedStreamProfile initial;
    initial.fps = 60;
    initial.bitrate_kbps = 40000;
    initial.min_bitrate_kbps = 6000;
    initial.max_bitrate_kbps = 60000;
    initial.fec_percentage = 12;
    initial.frame_pacing = FramePacingMode::WarpLowLatency;

    AdaptiveBitrateController abr(initial, true);

    // Warm up baseline RTT on clean window.
    StreamTelemetry t;
    t.timestamp_s = 1.0;
    t.rtt_ms = 5.0;
    t.jitter_ms = 0.8;
    t.packet_loss_pct = 0.0;
    t.decode_ms = 4.0;
    auto d1 = abr.Update(t);
    CHECK_FALSE(d1.congested);
    CHECK(d1.target_bitrate_kbps == 40000);

    // Second clean window triggers smooth additive ramp-up.
    t.timestamp_s = 1.5;
    auto d2 = abr.Update(t);
    CHECK_FALSE(d2.congested);
    CHECK(d2.bitrate_changed);
    CHECK(d2.target_bitrate_kbps > 40000);
    const int ramped_bitrate = d2.target_bitrate_kbps;

    // Sudden packet loss + RTT spike triggers immediate multiplicative cut and FEC boost.
    t.timestamp_s = 2.0;
    t.rtt_ms = 35.0;
    t.jitter_ms = 18.0;
    t.packet_loss_pct = 6.0;
    t.unrecoverable_frames = 1;
    auto d3 = abr.Update(t);
    CHECK(d3.congested);
    CHECK(d3.bitrate_changed);
    CHECK(d3.target_bitrate_kbps < ramped_bitrate);
    CHECK(d3.target_fec_percentage > 12);
    CHECK(d3.request_idr);

    // Immediate second loss within IDR cooldown does not storm IDR requests.
    t.timestamp_s = 2.5;
    auto d4 = abr.Update(t);
    CHECK_FALSE(d4.request_idr);
    CHECK(d4.recommended_pacing == FramePacingMode::Balanced); // 2nd congested window softens Warp -> Balanced

    // Clean recovery windows ramp bitrate back up and lower FEC toward baseline.
    t.packet_loss_pct = 0.0;
    t.unrecoverable_frames = 0;
    t.rtt_ms = 5.5;
    t.jitter_ms = 1.0;
    const int cut_bitrate = d4.target_bitrate_kbps;
    const int boosted_fec = d4.target_fec_percentage;
    for (int i = 0; i < 6; ++i) {
        t.timestamp_s += 0.5;
        abr.Update(t);
    }
    CHECK(abr.CurrentBitrateKbps() > cut_bitrate);
    CHECK(abr.CurrentFecPercentage() < boosted_fec);
}

TEST_CASE("frame pacer: Warp drops stale frames immediately while Balanced and Smooth pace cadence") {
    // 1. Warp Low-Latency: pushing 3 frames before present drops 2 stale frames and presents only the newest.
    FramePacer warp(FramePacingMode::WarpLowLatency, 60);
    CHECK(warp.PushDecoded({1, 3.0, 10.0, 2.5, true}) == 0);
    CHECK(warp.PushDecoded({2, 3.0, 18.0, 2.5, false}) == 1);
    CHECK(warp.PushDecoded({3, 3.0, 26.0, 2.5, false}) == 1);
    const auto presented = warp.PopForPresent(27.0);
    REQUIRE(presented.has_value());
    CHECK(presented->frame_index == 3);
    const PacerStats ws = warp.Stats();
    CHECK(ws.frames_dropped_stale == 2);
    CHECK(ws.frames_presented == 1);
    CHECK(ws.queue_depth == 0);
    CHECK(ws.avg_queue_ms == Approx(1.0));
    CHECK(ws.estimated_net_to_glass_ms == Approx(6.5));

    // 2. Balanced: holds 1 frame when called well before half-interval (8.33ms at 60 FPS), then presents.
    FramePacer balanced(FramePacingMode::Balanced, 60);
    balanced.PushDecoded({1, 4.0, 0.0, 3.0, true});
    REQUIRE(balanced.PopForPresent(1.0).has_value());
    balanced.PushDecoded({2, 4.0, 3.0, 3.0, false});
    CHECK_FALSE(balanced.PopForPresent(4.0).has_value()); // only 3 ms since last present (< 8.33 ms)
    CHECK(balanced.NextPresentDelayMs(4.0) > 4.0);
    const auto b2 = balanced.PopForPresent(10.0);
    REQUIRE(b2.has_value());
    CHECK(b2->frame_index == 2);

    // 3. Smooth: paces to ~90% of 16.67ms frame interval.
    FramePacer smooth(FramePacingMode::Smooth, 60);
    smooth.PushDecoded({1, 5.0, 0.0, 3.0, true});
    REQUIRE(smooth.PopForPresent(0.0).has_value());
    smooth.PushDecoded({2, 5.0, 10.0, 3.0, false});
    CHECK_FALSE(smooth.PopForPresent(12.0).has_value());
    REQUIRE(smooth.PopForPresent(16.0).has_value());
}

TEST_CASE("fec reassembler: recovers multiple lost shards via GF(256) parity, handles reorder, triggers IDR on overload") {
    // Prepare 5 data shards of 64 bytes each + 2 Cauchy parity shards.
    std::vector<std::vector<std::uint8_t>> data(5, std::vector<std::uint8_t>(64));
    for (std::size_t s = 0; s < data.size(); ++s) {
        for (std::size_t b = 0; b < 64; ++b) {
            data[s][b] = static_cast<std::uint8_t>((s * 37 + b * 13 + 7) & 0xff);
        }
    }
    const auto parity = EncodeFecParity(data, 2);
    REQUIRE(parity.size() == 2);

    // Frame 10: drop data shards #1 and #3 (2 lost packets!), deliver out-of-order + both parity shards.
    FecReassembler reassembler(2);
    ReassemblerOutput out;
    auto send = [&](std::uint32_t frame, std::uint16_t idx, std::uint16_t seq, const std::vector<std::uint8_t>& buf) {
        VideoPacket p;
        p.frame_index = frame;
        p.packet_index = idx;
        p.total_data_packets = 5;
        p.total_parity_packets = 2;
        p.sequence_number = seq;
        p.timestamp_us = frame * 16667ULL;
        p.is_idr = (frame == 10);
        p.payload = buf;
        return reassembler.PushPacket(p);
    };

    CHECK(send(10, 4, 104, data[4]).frames.empty());
    CHECK(send(10, 0, 100, data[0]).frames.empty()); // reordered!
    CHECK(send(10, 2, 102, data[2]).frames.empty());
    CHECK(send(10, 5, 105, parity[0]).frames.empty());
    out = send(10, 6, 106, parity[1]); // 5th shard of 5 -> recovers shards 1 and 3!

    REQUIRE(out.frames.size() == 1);
    CHECK(out.frames[0].frame_index == 10);
    CHECK(out.frames[0].recovered_via_fec);
    CHECK(out.frames[0].recovered_packets == 2);
    REQUIRE(out.frames[0].data.size() == 5 * 64);
    for (std::size_t s = 0; s < 5; ++s) {
        for (std::size_t b = 0; b < 64; ++b) {
            REQUIRE(out.frames[0].data[s * 64 + b] == data[s][b]);
        }
    }
    CHECK(reassembler.Stats().packets_reordered >= 1);
    CHECK(reassembler.Stats().packets_recovered_fec == 2);

    // Frame 11: unrecoverable loss (only 2 shards arrive), then frames 12..14 arrive -> triggers NACK + IDR.
    send(11, 0, 110, data[0]);
    send(11, 2, 112, data[2]);
    // Push frame 14 (past reorder window of 2) -> drops frame 11 and demands IDR + NACKs.
    const ReassemblerOutput dropped = send(14, 0, 140, data[0]);
    CHECK(dropped.needs_idr);
    CHECK(dropped.nack_sequences.size() == 3); // missing data shards 1, 3, 4
    CHECK(reassembler.Stats().frames_dropped_unrecoverable == 1);
}

TEST_CASE("moonlight protocol: parses Apollo/Sunshine XML, builds virtual-display launch URL, RTSP, mDNS & input") {
    const std::string serverinfo_xml =
        "<root status_code=\"200\">"
        "<hostname>DenPC</hostname>"
        "<uniqueid>AABBCCDDEEFF</uniqueid>"
        "<mac>AA:BB:CC:DD:EE:FF</mac>"
        "<appversion>7.1.431.0</appversion>"
        "<HttpsPort>47984</HttpsPort>"
        "<ServerCodecModeSupport>197376</ServerCodecModeSupport>"
        "<PairStatus>1</PairStatus>"
        "<VirtualDisplay>1</VirtualDisplay>"
        "</root>";
    auto info = ParseServerInfoXml(serverinfo_xml);
    REQUIRE(info.ok());
    CHECK(info->hostname == "DenPC");
    CHECK(info->paired);
    CHECK(info->supports_hevc);
    CHECK(info->supports_av1);
    CHECK(info->supports_hdr);
    CHECK(info->supports_apollo_virtual_display);

    const std::string applist_xml =
        "<root status_code=\"200\">"
        "<App><ID>881448767</ID><AppTitle>Desktop</AppTitle><IsHdrSupported>1</IsHdrSupported></App>"
        "<App><ID>1042</ID><AppTitle>Steam Big Picture</AppTitle><IsHdrSupported>1</IsHdrSupported></App>"
        "<App><ID>2321490</ID><AppTitle>Tom Clancy&apos;s D&amp;D</AppTitle><IsHdrSupported>1</IsHdrSupported></App>"
        "</root>";
    auto apps = ParseAppListXml(applist_xml);
    REQUIRE(apps.ok());
    REQUIRE(apps->size() == 3);
    CHECK((*apps)[0].title == "Desktop");
    CHECK((*apps)[1].id == 1042);
    CHECK((*apps)[2].title == "Tom Clancy's D&D");

    HostProfile host;
    host.name = "DenPC";
    host.address = "192.168.1.50";
    LaunchParams lp;
    lp.app_id = 881448767;
    lp.profile.width = 1920;
    lp.profile.height = 1080;
    lp.profile.fps = 120;
    lp.profile.hdr = true;
    lp.profile.virtual_display = true;
    lp.profile.audio_channels = 6;
    lp.ri_key_hex = "0123456789abcdef0123456789abcdef";
    const std::string url = BuildLaunchUrl(host, "1122334455667788", lp);
    CHECK(url.find("virtualDisplay=1") != std::string::npos);
    CHECK(url.find("mode=1920x1080x120") != std::string::npos);
    CHECK(url.find("hdrMode=1") != std::string::npos);
    CHECK(url.find("scaleFactor=100") != std::string::npos);
    CHECK(url.find("sops=0") != std::string::npos);
    CHECK(url.find("corever=0") != std::string::npos);
    CHECK(url.find("uuid=") != std::string::npos);

    // RTSP request + SDP + response parsing.
    const std::string sdp = BuildArtemisSdp(lp.profile, "192.168.1.99");
    CHECK(sdp.find("x-nv-vqos[0].fec.enable:1") != std::string::npos);
    CHECK(sdp.find("x-nv-vqos[0].bitStreamFormat:1") != std::string::npos); // default Codec::Hevc
    ResolvedStreamProfile h264_prof = lp.profile;
    h264_prof.codec = Codec::H264;
    CHECK(BuildArtemisSdp(h264_prof, "192.168.1.99").find("x-nv-vqos[0].bitStreamFormat:0") != std::string::npos);
    const std::string req = BuildRtspRequest("ANNOUNCE", "rtsp://192.168.1.50:48010", 3, {}, sdp);
    CHECK(req.starts_with("ANNOUNCE rtsp://192.168.1.50:48010 RTSP/1.0\r\n"));
    CHECK(req.find("Content-length: ") != std::string::npos);
    CHECK(req.find("Content-Length:") == std::string::npos);
    auto rtsp = ParseRtspResponse("RTSP/1.0 200 OK\r\nCSeq: 3\r\nSession: DEADBEEF\r\n\r\nok");
    REQUIRE(rtsp.ok());
    CHECK(rtsp->status_code == 200);
    CHECK(rtsp->headers.at("session") == "DEADBEEF");
    CHECK(rtsp->body == "ok");

    // mDNS query build + synthetic response parse (PTR + SRV + A + Apollo TXT).
    const auto query = BuildMdnsNvStreamQuery(0x1234);
    CHECK(query.size() > 20);
    std::vector<std::uint8_t> resp = {
        0x00, 0x00, 0x84, 0x00, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x00,
    };
    auto add_name = [&](std::string_view n) {
        std::size_t pos = 0;
        while (pos < n.size()) {
            std::size_t dot = n.find('.', pos);
            if (dot == std::string_view::npos) {
                dot = n.size();
            }
            resp.push_back(static_cast<std::uint8_t>(dot - pos));
            for (std::size_t i = pos; i < dot; ++i) {
                resp.push_back(static_cast<std::uint8_t>(n[i]));
            }
            pos = dot + 1;
        }
        resp.push_back(0);
    };
    auto add_u16 = [&](std::uint16_t v) {
        resp.push_back(static_cast<std::uint8_t>(v >> 8));
        resp.push_back(static_cast<std::uint8_t>(v & 0xff));
    };
    auto add_u32 = [&](std::uint32_t v) {
        add_u16(static_cast<std::uint16_t>(v >> 16));
        add_u16(static_cast<std::uint16_t>(v & 0xffff));
    };
    // SRV record: DenPC._nvstream._tcp.local -> denpc.local:47989
    add_name("DenPC._nvstream._tcp.local");
    add_u16(33); add_u16(1); add_u32(120);
    const std::size_t srv_len_pos = resp.size();
    add_u16(0);
    const std::size_t srv_start = resp.size();
    add_u16(0); add_u16(0); add_u16(47989);
    add_name("denpc.local");
    const std::uint16_t srv_len = static_cast<std::uint16_t>(resp.size() - srv_start);
    resp[srv_len_pos] = static_cast<std::uint8_t>(srv_len >> 8);
    resp[srv_len_pos + 1] = static_cast<std::uint8_t>(srv_len & 0xff);
    // A record: denpc.local -> 192.168.1.50
    add_name("denpc.local");
    add_u16(1); add_u16(1); add_u32(120); add_u16(4);
    resp.insert(resp.end(), {192, 168, 1, 50});
    // TXT record: apollo=1
    add_name("DenPC._nvstream._tcp.local");
    add_u16(16); add_u16(1); add_u32(120); add_u16(9);
    resp.push_back(8);
    for (char c : std::string_view("apollo=1")) {
        resp.push_back(static_cast<std::uint8_t>(c));
    }
    const auto found = ParseMdnsNvStreamResponse(resp);
    REQUIRE(found.size() == 1);
    CHECK(found[0].name == "DenPC");
    CHECK(found[0].address == "192.168.1.50");
    CHECK(found[0].is_apollo);

    // Input encoding (exact Moonlight Gen5 34-byte layout) & Artemis Natural trackpad velocity curve.
    GamepadInputState gp;
    gp.controller_number = 0;
    gp.active_gamepad_mask = 1;
    gp.button_flags = 0x00021000u; // A (0x1000) in buttonFlags + high bit (0x0002) in buttonFlags2
    gp.left_trigger = 200;
    gp.right_trigger = 155;
    gp.left_stick_x = 12345;
    gp.left_stick_y = -23456;
    gp.right_stick_x = -4321;
    gp.right_stick_y = 22222;
    const std::vector<std::uint8_t> gp_raw = EncodeGamepadPacket(gp);
    REQUIRE(gp_raw.size() == 34);
    auto u16_le = [&](std::size_t off) -> std::uint16_t {
        return static_cast<std::uint16_t>(gp_raw[off] | (static_cast<std::uint16_t>(gp_raw[off + 1]) << 8));
    };
    auto i16_le = [&](std::size_t off) -> std::int16_t {
        return static_cast<std::int16_t>(u16_le(off));
    };
    CHECK(gp_raw[0] == 0x00);
    CHECK(gp_raw[1] == 0x00);
    CHECK(gp_raw[2] == 0x00);
    CHECK(gp_raw[3] == 30);
    CHECK(u16_le(4) == 0x000Cu);
    CHECK(u16_le(6) == 0x0000u);
    CHECK(u16_le(8) == 0x001Au);
    CHECK(u16_le(10) == 0);
    CHECK(u16_le(12) == 1);
    CHECK(u16_le(14) == 0x0014u);
    CHECK(u16_le(16) == 0x1000u);
    CHECK(gp_raw[18] == 200);
    CHECK(gp_raw[19] == 155);
    CHECK(i16_le(20) == 12345);
    CHECK(i16_le(22) == -23456);
    CHECK(i16_le(24) == -4321);
    CHECK(i16_le(26) == 22222);
    CHECK(u16_le(28) == 0x009Cu);
    CHECK(u16_le(30) == 0x0002u);
    CHECK(u16_le(32) == 0x0055u);
    CHECK(EncodeMouseMovePacket(12, -5).size() == 12);
    CHECK(EncodeKeyboardPacket(0x41, true, 0).size() == 14);

    const std::vector<std::uint8_t> rumble_pkt = {0x00, 0x01, 0x0A, 0x00, 0, 0, 0, 0, 0x01, 0x00, 0x34, 0x12, 0x78, 0x56};
    const auto rumble = ParseRumblePacket(rumble_pkt);
    REQUIRE(rumble.has_value());
    CHECK(rumble->controller_number == 1);
    CHECK(rumble->low_freq_motor == 0x1234);
    CHECK(rumble->high_freq_motor == 0x5678);

    TrackpadAccumulator acc_nat, acc_dir;
    const MouseDelta slow_nat = ApplyArtemisTrackpad(TrackpadMode::Natural, 4.0, 0.0, 0.016, acc_nat);
    const MouseDelta fast_nat = ApplyArtemisTrackpad(TrackpadMode::Natural, 40.0, 0.0, 0.016, acc_nat);
    const MouseDelta fast_dir = ApplyArtemisTrackpad(TrackpadMode::Direct, 40.0, 0.0, 0.016, acc_dir);
    CHECK(slow_nat.dx >= 4);
    CHECK(fast_nat.dx > fast_dir.dx); // Natural accelerates faster swipes
    CHECK(ApplyArtemisTrackpad(TrackpadMode::Off, 40.0, 20.0, 0.016, acc_dir).dx == 0);
}

TEST_CASE("host profile and ECP level 2 session: serialization, schema, launch, live set_setting, perf HUD") {
    HostProfile host;
    host.id = "gaming-pc";
    host.name = "Gaming Rig";
    host.address = "192.168.1.77";
    host.paired = true;
    host.supports_apollo_virtual_display = true;
    host.last_rtt_ms = 2.1;
    host.last_tier = "ultra_lan";

    const std::string json = SerializeHostProfile(host);
    auto parsed = ParseHostProfile(json);
    REQUIRE(parsed.ok());
    CHECK(parsed->name == "Gaming Rig");
    CHECK(parsed->address == "192.168.1.77");
    CHECK(parsed->paired);
    CHECK(parsed->supports_apollo_virtual_display);

    const auto tmp_dir = std::filesystem::temp_directory_path() / "emuden-artemis-test";
    std::filesystem::remove_all(tmp_dir);
    auto shortcut = WriteHostShortcutFile(tmp_dir, host);
    REQUIRE(shortcut.ok());
    CHECK(den::IsRegularFile(*shortcut));
    REQUIRE(SaveHostStore(tmp_dir / "hosts.json", {host}).ok);
    const auto loaded = LoadHostStore(tmp_dir / "hosts.json");
    REQUIRE(loaded.size() == 1);
    CHECK(loaded[0].address == "192.168.1.77");

    // ECP Level 2 session flow.
    ArtemisEcpSession session(Handheld120HzHdrCaps());
    const den::JsonValue hello = session.BuildHelloMessage();
    CHECK(hello.String("id") == "io.github.denarmo.artemis");
    CHECK(hello.Find("level")->number == 2.0);

    const auto schema_replies = session.HandleMessage(
        den::JsonObject({{"type", den::JsonString("get_schema")}, {"id", den::JsonNumber(1)}}));
    REQUIRE(schema_replies.size() == 1);
    CHECK(schema_replies[0].Find("settings")->items.size() == 11);

    const auto launch_replies = session.HandleMessage(den::JsonObject({
        {"type", den::JsonString("launch")},
        {"id", den::JsonNumber(2)},
        {"content", den::JsonString(den::PathToUtf8(*shortcut))},
        {"settings", den::JsonObject({{"stream.auto_quality", den::JsonBool(true)}})},
    }));
    REQUIRE(launch_replies.size() >= 3);
    CHECK(session.Launched());
    CHECK(session.ActiveHost().address == "192.168.1.77");
    CHECK(launch_replies.back().String("type") == "first_frame");

    // Live setting update: switch frame pacing to balanced and disable auto_quality.
    const auto set_replies = session.HandleMessage(den::JsonObject({
        {"type", den::JsonString("set_setting")},
        {"id", den::JsonNumber(3)},
        {"key", den::JsonString("latency.frame_pacing")},
        {"value", den::JsonString("balanced")},
    }));
    REQUIRE(set_replies.size() == 1);
    CHECK(set_replies[0].Find("ok")->boolean);
    CHECK(session.ActiveProfile().frame_pacing == FramePacingMode::Balanced);

    ArtemisHudPerf hud;
    hud.fps = 119.8;
    hud.rtt_ms = 2.1;
    hud.decode_ms = 1.9;
    hud.net_to_glass_ms = 5.2;
    const den::JsonValue perf = session.BuildPerfEvent(hud);
    CHECK(perf.String("type") == "perf");
    CHECK(perf.Find("rtt_ms")->number == Approx(2.1));
    CHECK(perf.Find("net_to_glass_ms")->number == Approx(5.2));

    session.HandleMessage(den::JsonObject({{"type", den::JsonString("pause")}, {"id", den::JsonNumber(4)}}));
    CHECK(session.Paused());
    session.HandleMessage(den::JsonObject({{"type", den::JsonString("resume")}, {"id", den::JsonNumber(5)}}));
    CHECK_FALSE(session.Paused());
    session.HandleMessage(den::JsonObject({{"type", den::JsonString("stop")}, {"id", den::JsonNumber(6)}}));
    CHECK(session.StopRequested());

    std::filesystem::remove_all(tmp_dir);
}

TEST_CASE("artemis crypto: real RSA-2048 X.509 PEM generation, AES-128-ECB, RSA sign/verify, and identity persistence") {
    auto kp = den::pal::artemis::GenerateClientCertAndKey("NVIDIA GameStream Client");
    REQUIRE(kp.ok());
    CHECK(kp->cert_pem.starts_with("-----BEGIN CERTIFICATE-----\n"));
    CHECK(kp->cert_pem.find("-----END CERTIFICATE-----") != std::string::npos);
    CHECK(kp->key_pem.starts_with("-----BEGIN PRIVATE KEY-----\n"));
    CHECK(kp->cert_der_sha256.size() == 64);

    auto der = den::pal::artemis::PemToDer(kp->cert_pem);
    REQUIRE(der.ok());
    CHECK(der->size() > 600);
    CHECK((*der)[0] == 0x30u);

    auto cert_sig = den::pal::artemis::ExtractX509CertSignature(kp->cert_pem);
    REQUIRE(cert_sig.ok());
    CHECK(cert_sig->size() == 256); // 2048-bit RSA signature

    // RSA-SHA256 sign + verify round-trip + tamper detection.
    const std::vector<std::uint8_t> secret = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    auto sig = den::pal::artemis::RsaSha256Sign(kp->key_pem, secret);
    REQUIRE(sig.ok());
    CHECK(sig->size() == 256);
    auto verified = den::pal::artemis::RsaSha256VerifyCert(kp->cert_pem, secret, *sig);
    REQUIRE(verified.ok());
    CHECK(*verified);

    std::vector<std::uint8_t> tampered = secret;
    tampered[0] ^= 0xffu;
    auto verified_bad = den::pal::artemis::RsaSha256VerifyCert(kp->cert_pem, tampered, *sig);
    REQUIRE(verified_bad.ok());
    CHECK_FALSE(*verified_bad);

    // AES-128-ECB + SHA-256 salted PIN key derivation round-trip (16B and 48B blocks).
    const std::vector<std::uint8_t> salt = {0x10, 0x20, 0x30, 0x40, 0x50, 0x60, 0x70, 0x80,
                                            0x90, 0xa0, 0xb0, 0xc0, 0xd0, 0xe0, 0xf0, 0x01};
    std::vector<std::uint8_t> salted_pin = salt;
    for (char c : std::string_view("4829")) {
        salted_pin.push_back(static_cast<std::uint8_t>(c));
    }
    auto hash_bytes = HexToBytes(den::Sha256Hex(salted_pin.data(), salted_pin.size()));
    REQUIRE(hash_bytes.ok());
    REQUIRE(hash_bytes->size() == 32);
    const std::span<const std::uint8_t> aes_key(hash_bytes->data(), 16);

    std::vector<std::uint8_t> plain48(48);
    for (std::size_t i = 0; i < plain48.size(); ++i) {
        plain48[i] = static_cast<std::uint8_t>((i * 19 + 5) & 0xffu);
    }
    auto cipher48 = den::pal::artemis::Aes128EcbEncrypt(aes_key, plain48);
    REQUIRE(cipher48.ok());
    CHECK(*cipher48 != plain48);
    auto roundtrip48 = den::pal::artemis::Aes128EcbDecrypt(aes_key, *cipher48);
    REQUIRE(roundtrip48.ok());
    CHECK(*roundtrip48 == plain48);

    // LoadOrCreateClientIdentity persists real cert/key and replaces legacy fake PEMs automatically.
    const auto tmp_dir = std::filesystem::temp_directory_path() / "emuden-artemis-id-test";
    std::filesystem::remove_all(tmp_dir);
    std::filesystem::create_directories(tmp_dir);
    REQUIRE(den::WriteFileAtomic(tmp_dir / "client.pem",
                                 "-----BEGIN CERTIFICATE-----\ndeadbeef\n-----END CERTIFICATE-----\n"));
    REQUIRE(den::WriteFileAtomic(tmp_dir / "client.key", "fake"));

    auto id1 = LoadOrCreateClientIdentity(tmp_dir);
    REQUIRE(id1.ok());
    CHECK(den::pal::artemis::ExtractX509CertSignature(id1->cert_pem).ok());
    auto id2 = LoadOrCreateClientIdentity(tmp_dir);
    REQUIRE(id2.ok());
    CHECK(id2->cert_pem == id1->cert_pem);
    CHECK(id2->key_pem == id1->key_pem);
    CHECK(id2->unique_id == id1->unique_id);
    std::filesystem::remove_all(tmp_dir);
}

TEST_CASE("moonlight pairing: full 5-stage crypto handshake, applist fetch, and wrong-PIN unpair cleanup") {
    auto server_kp = den::pal::artemis::GenerateClientCertAndKey("Apollo-Host");
    REQUIRE(server_kp.ok());
    auto server_cert_sig = den::pal::artemis::ExtractX509CertSignature(server_kp->cert_pem);
    REQUIRE(server_cert_sig.ok());

    auto client_kp = den::pal::artemis::GenerateClientCertAndKey("NVIDIA GameStream Client");
    REQUIRE(client_kp.ok());
    ClientIdentity client_id;
    client_id.cert_pem = client_kp->cert_pem;
    client_id.key_pem = client_kp->key_pem;
    client_id.fingerprint_sha256 = client_kp->cert_der_sha256;
    client_id.unique_id = client_kp->cert_der_sha256.substr(0, 16);

    auto query_param = [](std::string_view url, std::string_view key) -> std::string {
        const std::string needle = std::string(key) + "=";
        const std::size_t q = url.find('?');
        if (q == std::string_view::npos) {
            return {};
        }
        std::size_t pos = q + 1;
        while (pos < url.size()) {
            std::size_t amp = url.find('&', pos);
            if (amp == std::string_view::npos) {
                amp = url.size();
            }
            const std::string_view kv = url.substr(pos, amp - pos);
            if (kv.starts_with(needle)) {
                return std::string(kv.substr(needle.size()));
            }
            pos = amp + 1;
        }
        return {};
    };

    auto run_mock_host = [&](std::string server_pin, bool& unpair_called, int& stage1_timeout) {
        struct MockState {
            std::string client_cert_pem;
            std::array<std::uint8_t, 16> aes_key{};
            std::vector<std::uint8_t> server_challenge;
            std::vector<std::uint8_t> server_secret;
            std::vector<std::uint8_t> client_challenge;
            std::vector<std::uint8_t> expected_client_hash;
            bool stage4_ok = false;
            bool stage5_ok = false;
        };
        auto st = std::make_shared<MockState>();

        PairingTransport transport;
        transport.http_get = [&, st, server_pin](const std::string& url, int timeout_s) -> den::pal::HttpResponse {
            den::pal::HttpResponse resp;
            resp.status = 200;
            if (url.find("/serverinfo") != std::string::npos) {
                resp.body = "<root status_code=\"200\"><hostname>DenPC</hostname><uniqueid>HOST1234</uniqueid>"
                            "<mac>AA:BB:CC:DD:EE:FF</mac><appversion>7.1.431.0</appversion>"
                            "<HttpsPort>47984</HttpsPort><PairStatus>0</PairStatus><VirtualDisplay>1</VirtualDisplay>"
                            "</root>";
                return resp;
            }
            if (url.find("/unpair") != std::string::npos) {
                unpair_called = true;
                resp.body = "<root status_code=\"200\"/>";
                return resp;
            }
            const std::string phrase = query_param(url, "phrase");
            if (phrase == "getservercert") {
                stage1_timeout = timeout_s;
                auto cc = HexToBytes(query_param(url, "clientcert"));
                auto salt = HexToBytes(query_param(url, "salt"));
                REQUIRE(cc.ok());
                REQUIRE(salt.ok());
                st->client_cert_pem.assign(reinterpret_cast<const char*>(cc->data()), cc->size());

                std::vector<std::uint8_t> sp = *salt;
                for (char c : server_pin) {
                    sp.push_back(static_cast<std::uint8_t>(c));
                }
                auto h = HexToBytes(den::Sha256Hex(sp.data(), sp.size()));
                REQUIRE(h.ok());
                std::memcpy(st->aes_key.data(), h->data(), 16);

                const std::span<const std::uint8_t> spem(
                    reinterpret_cast<const std::uint8_t*>(server_kp->cert_pem.data()), server_kp->cert_pem.size());
                resp.body = "<root status_code=\"200\"><paired>1</paired><plaincert>" + BytesToHex(spem) +
                            "</plaincert></root>";
                return resp;
            }
            if (const std::string cchal_hex = query_param(url, "clientchallenge"); !cchal_hex.empty()) {
                auto enc = HexToBytes(cchal_hex);
                REQUIRE(enc.ok());
                auto dec = den::pal::artemis::Aes128EcbDecrypt(st->aes_key, *enc);
                REQUIRE(dec.ok());
                st->client_challenge = *dec;
                st->server_challenge = *den::pal::artemis::RandomBytes(16);
                st->server_secret = *den::pal::artemis::RandomBytes(16);

                std::vector<std::uint8_t> in;
                in.insert(in.end(), st->client_challenge.begin(), st->client_challenge.end());
                in.insert(in.end(), server_cert_sig->begin(), server_cert_sig->end());
                in.insert(in.end(), st->server_secret.begin(), st->server_secret.end());
                auto sresp_hash = HexToBytes(den::Sha256Hex(in.data(), in.size()));
                REQUIRE(sresp_hash.ok());

                std::vector<std::uint8_t> payload = *sresp_hash;
                payload.insert(payload.end(), st->server_challenge.begin(), st->server_challenge.end());
                auto enc_payload = den::pal::artemis::Aes128EcbEncrypt(st->aes_key, payload);
                REQUIRE(enc_payload.ok());
                resp.body = "<root status_code=\"200\"><paired>1</paired><challengeresponse>" +
                            BytesToHex(*enc_payload) + "</challengeresponse></root>";
                return resp;
            }
            if (const std::string sresp_hex = query_param(url, "serverchallengeresp"); !sresp_hex.empty()) {
                auto enc = HexToBytes(sresp_hex);
                REQUIRE(enc.ok());
                auto dec = den::pal::artemis::Aes128EcbDecrypt(st->aes_key, *enc);
                REQUIRE(dec.ok());
                st->expected_client_hash = *dec;

                auto sig = den::pal::artemis::RsaSha256Sign(server_kp->key_pem, st->server_secret);
                REQUIRE(sig.ok());
                std::vector<std::uint8_t> secret_blob = st->server_secret;
                secret_blob.insert(secret_blob.end(), sig->begin(), sig->end());
                resp.body = "<root status_code=\"200\"><paired>1</paired><pairingsecret>" +
                            BytesToHex(secret_blob) + "</pairingsecret></root>";
                return resp;
            }
            if (const std::string csec_hex = query_param(url, "clientpairingsecret"); !csec_hex.empty()) {
                auto blob = HexToBytes(csec_hex);
                REQUIRE(blob.ok());
                REQUIRE(blob->size() > 16);
                const std::span<const std::uint8_t> csec(blob->data(), 16);
                const std::span<const std::uint8_t> csig(blob->data() + 16, blob->size() - 16);
                auto ok = den::pal::artemis::RsaSha256VerifyCert(st->client_cert_pem, csec, csig);
                REQUIRE(ok.ok());
                REQUIRE(*ok);

                auto ccert_sig = den::pal::artemis::ExtractX509CertSignature(st->client_cert_pem);
                REQUIRE(ccert_sig.ok());
                std::vector<std::uint8_t> in = st->server_challenge;
                in.insert(in.end(), ccert_sig->begin(), ccert_sig->end());
                in.insert(in.end(), csec.begin(), csec.end());
                auto calc = HexToBytes(den::Sha256Hex(in.data(), in.size()));
                REQUIRE(calc.ok());
                REQUIRE(*calc == st->expected_client_hash);

                st->stage4_ok = true;
                resp.body = "<root status_code=\"200\"><paired>1</paired></root>";
                return resp;
            }
            resp.status = 404;
            return resp;
        };

        transport.mtls_get = [&, st](const den::pal::artemis::MutualTlsRequest& req)
            -> den::pal::artemis::MutualTlsResponse {
            den::pal::artemis::MutualTlsResponse r;
            REQUIRE(req.client_cert_pem == client_id.cert_pem);
            REQUIRE(req.client_key_pem == client_id.key_pem);
            REQUIRE(req.pinned_server_cert_pem == server_kp->cert_pem);
            r.status = 200;
            if (req.url.find("phrase=pairchallenge") != std::string::npos) {
                REQUIRE(st->stage4_ok);
                st->stage5_ok = true;
                r.body = "<root status_code=\"200\"><paired>1</paired></root>";
            } else if (req.url.find("/applist") != std::string::npos) {
                REQUIRE(st->stage5_ok);
                r.body = "<root status_code=\"200\">"
                         "<App><ID>881448767</ID><AppTitle>Desktop</AppTitle><IsHdrSupported>1</IsHdrSupported></App>"
                         "<App><ID>1001</ID><AppTitle>Steam Big Picture</AppTitle><IsHdrSupported>1</IsHdrSupported></App>"
                         "<App><ID>2002</ID><AppTitle>Cyberpunk 2077</AppTitle><IsHdrSupported>1</IsHdrSupported></App>"
                         "</root>";
            } else {
                r.status = 404;
            }
            return r;
        };
        return transport;
    };

    HostProfile target;
    target.id = "denpc";
    target.name = "192.168.1.50";
    target.address = "192.168.1.50";

    // 1. Happy path: matching PIN "7391" completes all 5 stages + fetches /applist.
    bool unpair_ok_path = false;
    int s1_timeout = 0;
    const PairingTransport ok_transport = run_mock_host("7391", unpair_ok_path, s1_timeout);
    auto paired = PairWithHost(target, client_id, "7391", {}, &ok_transport);
    REQUIRE(paired.ok());
    CHECK(s1_timeout == 60);
    CHECK_FALSE(unpair_ok_path);
    CHECK(paired->host.paired);
    CHECK(paired->host.name == "DenPC");
    CHECK(paired->host.supports_apollo_virtual_display);
    CHECK(paired->host.server_cert_pem == server_kp->cert_pem);
    REQUIRE(paired->apps.size() == 3);
    CHECK(paired->apps[0].title == "Desktop");
    CHECK(paired->apps[1].title == "Steam Big Picture");
    CHECK(paired->apps[2].title == "Cyberpunk 2077");
    CHECK(paired->host.apps.size() == 3);

    // 2. Wrong PIN: host entered "9999" while client expects "7391" -> fails and calls /unpair!
    bool unpair_bad_pin = false;
    int s1_timeout_bad = 0;
    const PairingTransport bad_transport = run_mock_host("9999", unpair_bad_pin, s1_timeout_bad);
    auto rejected = PairWithHost(target, client_id, "7391", {}, &bad_transport);
    CHECK_FALSE(rejected.ok());
    CHECK(unpair_bad_pin);
    CHECK(rejected.error().find("PIN") != std::string::npos);
}

TEST_CASE("paired PC tabs and default trackpad touch routing") {
    // Paired-PC tab model exposes ONLY paired PCs with their apps; unpaired PCs remain hidden in setup.
    HostProfile paired_pc;
    paired_pc.id = "pc-1";
    paired_pc.name = "My-PC";
    paired_pc.address = "192.168.1.50";
    paired_pc.paired = true;
    paired_pc.supports_apollo_virtual_display = true;
    paired_pc.apps = {{1, "Desktop", false}, {2, "Steam Big Picture", true}};

    HostProfile unpaired_pc;
    unpaired_pc.id = "pc-2";
    unpaired_pc.name = "Office-PC";
    unpaired_pc.address = "192.168.1.60";
    unpaired_pc.paired = false;

    const std::string serialized = SerializeHostProfile(paired_pc);
    auto reparsed = ParseHostProfile(serialized);
    REQUIRE(reparsed.ok());
    REQUIRE(reparsed->apps.size() == 2);
    CHECK(reparsed->apps[1].title == "Steam Big Picture");
    CHECK(reparsed->apps[1].hdr_supported);

    const std::vector<PairedPcTab> tabs = BuildPairedPcTabs({paired_pc, unpaired_pc});
    REQUIRE(tabs.size() == 1);
    CHECK(tabs[0].host_id == "pc-1");
    CHECK(tabs[0].label == "My-PC");
    CHECK(tabs[0].apps.size() == 2);

    // Default touchscreen mode is Trackpad (Natural), NOT Direct Touch!
    const StreamSettings default_settings;
    CHECK(default_settings.trackpad_mode == TrackpadMode::Natural);
    CHECK(ParseTrackpadMode("direct_touch") == TrackpadMode::Off);
    CHECK(ParseTrackpadMode("touch") == TrackpadMode::Off);

    TouchInputRouter router;
    CHECK(router.IsTrackpadMode());
    CHECK(router.Mode() == TrackpadMode::Natural);

    // 1. Single-finger drag -> relative mouse move (not absolute).
    CHECK(router.OnTouchDown(1, 100.0, 100.0, 1.00).empty());
    const auto drag = router.OnTouchMove(1, 125.0, 110.0, 1.02);
    REQUIRE(drag.size() == 1);
    CHECK(drag[0].kind == RoutedInputAction::Kind::RelativeMove);
    CHECK(drag[0].dx > 0);
    CHECK(drag[0].dy > 0);
    CHECK(drag[0].packet.size() == 12);
    CHECK(router.OnTouchUp(1, 125.0, 110.0, 1.04).empty());

    // 2. Single-finger tap -> left click (down + up).
    CHECK(router.OnTouchDown(1, 200.0, 200.0, 2.00).empty());
    const auto tap = router.OnTouchUp(1, 201.0, 200.0, 2.08);
    REQUIRE(tap.size() == 2);
    CHECK(tap[0].kind == RoutedInputAction::Kind::ButtonDown);
    CHECK(tap[0].button == 1);
    CHECK(tap[1].kind == RoutedInputAction::Kind::ButtonUp);
    CHECK(tap[1].button == 1);

    // 3. Tap-then-drag -> click-and-drag (left down on 2nd touch, relative moves, left up on release).
    const auto cd_down = router.OnTouchDown(1, 202.0, 201.0, 2.20);
    REQUIRE(cd_down.size() == 1);
    CHECK(cd_down[0].kind == RoutedInputAction::Kind::ButtonDown);
    CHECK(cd_down[0].button == 1);
    const auto cd_move = router.OnTouchMove(1, 230.0, 201.0, 2.22);
    REQUIRE(cd_move.size() == 1);
    CHECK(cd_move[0].kind == RoutedInputAction::Kind::RelativeMove);
    const auto cd_up = router.OnTouchUp(1, 230.0, 201.0, 2.30);
    REQUIRE(cd_up.size() == 1);
    CHECK(cd_up[0].kind == RoutedInputAction::Kind::ButtonUp);
    CHECK(cd_up[0].button == 1);

    // 4. Two-finger tap -> right click (button 3).
    CHECK(router.OnTouchDown(1, 300.0, 300.0, 3.00).empty());
    CHECK(router.OnTouchDown(2, 340.0, 300.0, 3.02).empty());
    CHECK(router.OnTouchUp(1, 301.0, 300.0, 3.08).empty());
    const auto rclick = router.OnTouchUp(2, 341.0, 300.0, 3.10);
    REQUIRE(rclick.size() == 2);
    CHECK(rclick[0].kind == RoutedInputAction::Kind::ButtonDown);
    CHECK(rclick[0].button == 3);
    CHECK(rclick[1].kind == RoutedInputAction::Kind::ButtonUp);
    CHECK(rclick[1].button == 3);

    // 5. Two-finger vertical drag -> scroll wheel (no spurious right click on release).
    CHECK(router.OnTouchDown(1, 400.0, 400.0, 4.00).empty());
    CHECK(router.OnTouchDown(2, 440.0, 400.0, 4.01).empty());
    const auto scroll = router.OnTouchMove(1, 400.0, 460.0, 4.05);
    REQUIRE(scroll.size() == 1);
    CHECK(scroll[0].kind == RoutedInputAction::Kind::Scroll);
    CHECK(scroll[0].scroll != 0);
    CHECK(scroll[0].packet.size() == 14);
    CHECK(router.OnTouchUp(1, 400.0, 460.0, 4.10).empty());
    CHECK(router.OnTouchUp(2, 440.0, 400.0, 4.12).empty());

    // 6. Explicit Direct Touch mode emits native multi-touch packets (0x55000001).
    router.SetMode(TrackpadMode::Off);
    CHECK_FALSE(router.IsTrackpadMode());
    router.SetReferenceSize(1920, 1080);
    const auto t1_down = router.OnTouchDown(1, 960.0, 540.0, 5.00);
    REQUIRE(t1_down.size() == 1);
    CHECK(t1_down[0].kind == RoutedInputAction::Kind::TouchDown);
    CHECK(t1_down[0].pointer_id == 1u);
    CHECK(t1_down[0].norm_x == Catch::Approx(0.5f).margin(0.001f));
    CHECK(t1_down[0].norm_y == Catch::Approx(0.5f).margin(0.001f));
    REQUIRE(t1_down[0].packet.size() == 36);
    CHECK(t1_down[0].packet[4] == 0x01);
    CHECK(t1_down[0].packet[7] == 0x55);
    CHECK(t1_down[0].packet[8] == static_cast<std::uint8_t>(TouchEventType::Down));

    // Second simultaneous finger tracks independently.
    const auto t2_down = router.OnTouchDown(2, 480.0, 270.0, 5.02);
    REQUIRE(t2_down.size() == 1);
    CHECK(t2_down[0].kind == RoutedInputAction::Kind::TouchDown);
    CHECK(t2_down[0].pointer_id == 2u);

    const auto t1_move = router.OnTouchMove(1, 1000.0, 600.0, 5.04);
    REQUIRE(t1_move.size() == 1);
    CHECK(t1_move[0].kind == RoutedInputAction::Kind::TouchMove);
    CHECK(t1_move[0].packet[8] == static_cast<std::uint8_t>(TouchEventType::Move));

    const auto t2_cancel = router.OnTouchCancel(2, 480.0, 270.0, 5.05);
    REQUIRE(t2_cancel.size() == 1);
    CHECK(t2_cancel[0].kind == RoutedInputAction::Kind::TouchCancel);
    CHECK(t2_cancel[0].packet[8] == static_cast<std::uint8_t>(TouchEventType::Cancel));

    const auto cancel_all = router.CancelAllTouches();
    REQUIRE(cancel_all.size() == 1);
    CHECK(cancel_all[0].kind == RoutedInputAction::Kind::TouchCancel);
    CHECK(cancel_all[0].packet[8] == static_cast<std::uint8_t>(TouchEventType::CancelAll));
    CHECK(router.CancelAllTouches().empty());

    const auto t3_down = router.OnTouchDown(3, 500.0, 320.0, 5.10);
    REQUIRE(t3_down.size() == 1);
    const auto t3_up = router.OnTouchUp(3, 500.0, 320.0, 5.15);
    REQUIRE(t3_up.size() == 1);
    CHECK(t3_up[0].kind == RoutedInputAction::Kind::TouchUp);
    CHECK(t3_up[0].packet[8] == static_cast<std::uint8_t>(TouchEventType::Up));
}

TEST_CASE("touch, utf8 text, and text-input focus wire codecs") {
    const auto touch_pkt = EncodeTouchPacket(TouchEventType::Move, 7u, 1.5f, -0.25f, 0.8f, 12.0f, 8.0f, 45u);
    REQUIRE(touch_pkt.size() == 36);
    CHECK(touch_pkt[3] == 32);
    CHECK(touch_pkt[4] == 0x01);
    CHECK(touch_pkt[7] == 0x55);
    CHECK(touch_pkt[8] == static_cast<std::uint8_t>(TouchEventType::Move));

    CHECK(EncodeUtf8TextPacket("").empty());
    const auto utf8_pkt = EncodeUtf8TextPacket("caf\xC3\xA9");
    REQUIRE(utf8_pkt.size() == 13);
    CHECK(utf8_pkt[3] == 9);
    CHECK(utf8_pkt[4] == 0x17);
    CHECK(utf8_pkt[8] == 'c');
    CHECK(utf8_pkt[12] == 0xA9);

    TextInputFocusEvent ev;
    ev.active = true;
    ev.has_rect = true;
    ev.is_password = true;
    ev.user_triggered = true;
    ev.focus_seq = 42;
    ev.norm_left = 0.25f;
    ev.norm_top = 0.60f;
    ev.norm_right = 0.75f;
    ev.norm_bottom = 0.68f;
    const auto state_pkt = EncodeTextInputStatePacket(ev);
    REQUIRE(state_pkt.size() == 20);
    const auto parsed = ParseTextInputStatePacket(state_pkt);
    REQUIRE(parsed.has_value());
    CHECK(parsed->active);
    CHECK(parsed->has_rect);
    CHECK(parsed->is_password);
    CHECK(parsed->user_triggered);
    CHECK(parsed->focus_seq == 42);
    CHECK(parsed->norm_left == Catch::Approx(0.25f).margin(0.001f));
    CHECK(parsed->norm_top == Catch::Approx(0.60f).margin(0.001f));
    CHECK(parsed->norm_right == Catch::Approx(0.75f).margin(0.001f));
    CHECK(parsed->norm_bottom == Catch::Approx(0.68f).margin(0.001f));
    CHECK_FALSE(ParseTextInputStatePacket({}).has_value());
}

TEST_CASE("apollo live streaming protocol: serverinfo VD, SDP keys, cancel, ENet/AES-GCM, RTP/NV_VIDEO_PACKET & FEC") {
    // 1. ParseServerInfoXml detects VirtualDisplayCapable & VirtualDisplayDriverReady
    const std::string apollo_xml =
        "<root status_code=\"200\">"
        "<hostname>ApolloRig</hostname>"
        "<uniqueid>DEADBEEF</uniqueid>"
        "<HttpsPort>47984</HttpsPort>"
        "<PairStatus>1</PairStatus>"
        "<VirtualDisplayCapable>1</VirtualDisplayCapable>"
        "<VirtualDisplayDriverReady>1</VirtualDisplayDriverReady>"
        "</root>";
    auto si = ParseServerInfoXml(apollo_xml);
    REQUIRE(si.ok());
    CHECK(si->virtual_display_capable);
    CHECK(si->virtual_display_driver_ready);
    CHECK(si->supports_apollo_virtual_display);

    // 2. BuildArtemisSdp includes every mandatory Apollo cmd_announce key + bitStreamFormat
    ResolvedStreamProfile hevc_prof;
    hevc_prof.width = 2560;
    hevc_prof.height = 1440;
    hevc_prof.fps = 120;
    hevc_prof.codec = Codec::Hevc;
    hevc_prof.hdr = true;
    hevc_prof.bitrate_kbps = 65000;
    hevc_prof.fec_percentage = 15;
    hevc_prof.audio_channels = 2;
    const std::string sdp_hevc = BuildArtemisSdp(hevc_prof, "192.168.1.40");
    for (std::string_view required : {
             "x-nv-audio.surround.numChannels:2",
             "x-nv-audio.surround.channelMask:3",
             "x-nv-audio.surround.AudioQuality:1",
             "x-nv-aqos.packetDuration:5",
             "x-nv-general.featureFlags:135",
             "x-ml-general.featureFlags:0",
             "x-ss-general.encryptionEnabled:1",
             "x-nv-general.useReliableUdp:13",
             "x-nv-video[0].clientViewportWd:2560",
             "x-nv-video[0].clientViewportHt:1440",
             "x-nv-video[0].maxFPS:120",
             "x-nv-video[0].packetSize:1392",
             "x-nv-video[0].videoEncoderSlicesPerFrame:1",
             "x-nv-video[0].maxNumReferenceFrames:1",
             "x-nv-video[0].dynamicRangeMode:1",
             "x-nv-video[0].encoderCscMode:",
             "x-nv-vqos[0].bitStreamFormat:1",
             "x-nv-vqos[0].bw.maximumBitrateKbps:65000",
             "x-ml-video.configuredBitrateKbps:65000",
             "x-nv-vqos[0].fec.enable:1",
             "x-nv-vqos[0].fec.minRequiredFecPackets:2",
             "x-nv-vqos[0].qosTrafficType:5",
             "x-nv-aqos.qosTrafficType:4",
         }) {
        CHECK(sdp_hevc.find(required) != std::string::npos);
    }
    ResolvedStreamProfile av1_prof = hevc_prof;
    av1_prof.codec = Codec::Av1;
    CHECK(BuildArtemisSdp(av1_prof, "192.168.1.40").find("x-nv-vqos[0].bitStreamFormat:2") != std::string::npos);

    // 3. LaunchStreamSession & CancelStreamSession via mutual-TLS transport
    HostProfile host;
    host.address = "192.168.1.50";
    host.https_port = 47984;
    ClientIdentity id;
    id.unique_id = "0123456789abcdef";
    id.cert_pem = "CERT";
    id.key_pem = "KEY";

    std::string seen_launch_url;
    std::string seen_cancel_url;
    PairingTransport mock_t;
    mock_t.mtls_get = [&](const den::pal::artemis::MutualTlsRequest& req) {
        den::pal::artemis::MutualTlsResponse r;
        r.status = 200;
        if (req.url.find("/launch?") != std::string::npos) {
            seen_launch_url = req.url;
            r.body = "<root status_code=\"200\"><gamesession>1</gamesession>"
                     "<sessionUrl0>rtsp://192.168.1.50:48010</sessionUrl0></root>";
        } else if (req.url.find("/cancel?") != std::string::npos) {
            seen_cancel_url = req.url;
            r.body = "<root status_code=\"200\"><cancel>1</cancel></root>";
        }
        return r;
    };

    LaunchParams lp;
    lp.app_id = 881448767;
    lp.profile = hevc_prof;
    lp.profile.virtual_display = true;
    lp.ri_key_hex = "00112233445566778899aabbccddeeff";
    auto launched = LaunchStreamSession(host, id, lp, &mock_t);
    REQUIRE(launched.ok());
    CHECK(launched->game_session);
    CHECK(launched->rtsp_session_url == "rtsp://192.168.1.50:48010");
    CHECK(seen_launch_url.find("virtualDisplay=1") != std::string::npos);

    auto cancelled = CancelStreamSession(host, id, &mock_t);
    REQUIRE(cancelled.ok);
    CHECK(seen_cancel_url.find("/cancel?uniqueid=0123456789abcdef&uuid=") != std::string::npos);

    // 4. SS_PING packet layout
    const auto ping = BuildSsPingPacket("0123456789ABCDEF", 42);
    REQUIRE(ping.size() == 20);
    CHECK(std::string(reinterpret_cast<const char*>(ping.data()), 16) == "0123456789ABCDEF");
    CHECK(ping[16] == 0);
    CHECK(ping[19] == 42);
    CHECK(BuildSsPingPacket("", 1) == std::vector<std::uint8_t>{0x50, 0x49, 0x4E, 0x47});

    // 5. AES-128-GCM + Sunshine encrypted control framing (0x0001 -> 0x0206 input / 0x0302 IDR / 0x0307 START_B)
    const std::array<std::uint8_t, 16> key = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
                                              0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff};
    GamepadInputState gp;
    gp.button_flags = 0x1000;
    const auto gp_pkt = EncodeGamepadPacket(gp);
    const auto enc_ctrl = BuildEncryptedControlMessage(key, 7, 0x0206u, gp_pkt, false);
    REQUIRE(enc_ctrl.size() == 8 + 16 + 4 + gp_pkt.size());
    CHECK(enc_ctrl[0] == 0x01);
    CHECK(enc_ctrl[1] == 0x00);
    const std::uint16_t enc_len = static_cast<std::uint16_t>(enc_ctrl[2] | (enc_ctrl[3] << 8));
    CHECK(enc_len == 4 + 16 + 4 + gp_pkt.size());

    std::array<std::uint8_t, 16> iv16{};
    iv16[0] = 7;
    std::vector<std::uint8_t> decrypted_ctrl;
    REQUIRE(Aes128GcmDecrypt(key, iv16,
                             std::span<const std::uint8_t>(enc_ctrl).subspan(24),
                             std::span<const std::uint8_t>(enc_ctrl).subspan(8, 16),
                             decrypted_ctrl));
    REQUIRE(decrypted_ctrl.size() == 4 + gp_pkt.size());
    CHECK(decrypted_ctrl[0] == 0x06);
    CHECK(decrypted_ctrl[1] == 0x02);
    CHECK(std::vector<std::uint8_t>(decrypted_ctrl.begin() + 4, decrypted_ctrl.end()) == gp_pkt);

    const auto enc_idr = BuildEncryptedControlMessage(key, 8, 0x0302u, std::array<std::uint8_t, 2>{0, 0}, true);
    CHECK(enc_idr.size() == 8 + 16 + 4 + 2);
    const auto enc_start_b = BuildEncryptedControlMessage(key, 9, 0x0307u, std::array<std::uint8_t, 1>{0}, false);
    CHECK(enc_start_b.size() == 8 + 16 + 4 + 1);

    // SS_ENC_CONTROL_V2 (enc_v2=true): 12-byte IV {seq_le32, 0..0, 'C', 'C'} with multi-byte seq
    const std::uint32_t v2_seq = 0x12345678u;
    const std::array<std::uint8_t, 1> start_b_payload = {0x00};
    const auto enc_v2_pkt = BuildEncryptedControlMessage(key, v2_seq, 0x0307u, start_b_payload, true);
    REQUIRE(enc_v2_pkt.size() == 8 + 16 + 4 + 1);
    CHECK(enc_v2_pkt[4] == 0x78u);
    CHECK(enc_v2_pkt[5] == 0x56u);
    CHECK(enc_v2_pkt[6] == 0x34u);
    CHECK(enc_v2_pkt[7] == 0x12u);
    const std::array<std::uint8_t, 12> iv12_cc = {0x78, 0x56, 0x34, 0x12, 0, 0, 0, 0, 0, 0, 'C', 'C'};
    std::vector<std::uint8_t> dec_v2;
    REQUIRE(Aes128GcmDecrypt(key, iv12_cc,
                             std::span<const std::uint8_t>(enc_v2_pkt).subspan(24),
                             std::span<const std::uint8_t>(enc_v2_pkt).subspan(8, 16),
                             dec_v2));
    REQUIRE(dec_v2.size() == 5);
    CHECK(dec_v2[0] == 0x07u);
    CHECK(dec_v2[1] == 0x03u);
    CHECK(dec_v2[2] == 0x01u);
    CHECK(dec_v2[3] == 0x00u);
    CHECK(dec_v2[4] == 0x00u);

    // Legacy enc_v2=false encodes all 4 LE bytes of seq in the 16-byte IV
    const std::uint32_t v1_seq = 0x01020304u;
    const auto enc_v1_pkt = BuildEncryptedControlMessage(key, v1_seq, 0x0200u, {}, false);
    REQUIRE(enc_v1_pkt.size() == 8 + 16 + 4);
    const std::array<std::uint8_t, 16> iv16_le = {0x04, 0x03, 0x02, 0x01, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    std::vector<std::uint8_t> dec_v1;
    REQUIRE(Aes128GcmDecrypt(key, iv16_le,
                             std::span<const std::uint8_t>(enc_v1_pkt).subspan(24),
                             std::span<const std::uint8_t>(enc_v1_pkt).subspan(8, 16),
                             dec_v1));
    REQUIRE(dec_v1.size() == 4);
    CHECK(dec_v1[0] == 0x00u);
    CHECK(dec_v1[1] == 0x02u);

    // 6. ENet v1.3 handshake + reliable command framing
    const auto enet_conn = BuildEnetConnectPacket(0x12345678u, 0xAABBCCDDu, 500);
    REQUIRE(enet_conn.size() == 52);
    CHECK(enet_conn[4] == 0x82u); // CONNECT | ACKNOWLEDGE

    // Synthesize server VERIFY_CONNECT reply
    std::vector<std::uint8_t> vc(48, 0);
    vc[0] = 0x80; vc[1] = 0x00; vc[2] = 0x01; vc[3] = 0xF4; // peerID=0 + SENT_TIME, sentTime=500
    vc[4] = 0x83; vc[5] = 0xFF; vc[6] = 0x00; vc[7] = 0x01; // VERIFY_CONNECT|ACK, rseq=1
    vc[8] = 0x00; vc[9] = 0x02;                             // server_peer_id = 2
    vc[10] = 0x01; vc[11] = 0x02;                           // incoming_session=1, outgoing_session=2
    EnetVerifyConnectInfo vc_info{};
    REQUIRE(ParseEnetVerifyConnect(vc, vc_info));
    CHECK(vc_info.server_peer_id == 2);
    CHECK(vc_info.outgoing_session_id == 2);
    CHECK(vc_info.reliable_seq == 1);

    const auto enet_ack = BuildEnetAckPacket(vc_info.server_peer_id, vc_info.outgoing_session_id, 0xFF,
                                             vc_info.reliable_seq, vc_info.header_sent_time, 505);
    REQUIRE(enet_ack.size() == 12);
    CHECK(enet_ack[0] == 0xA0); // 0x8000 | (2 << 12) | 2 = 0xA002
    CHECK(enet_ack[1] == 0x02);
    const auto enet_rel = BuildEnetSendReliablePacket(2, 2, 0, 2, 510, enc_ctrl);
    CHECK(enet_rel.size() == 10 + enc_ctrl.size());
    CHECK(BuildEnetDisconnectPacket(2, 2, 3, 520).size() == 12);

    // 7. NV_VIDEO_PACKET + RTP + FRAME_HEADER single-shard, multi-shard & nanors FEC reassembly
    auto build_apollo_shard = [](std::uint32_t frame_idx,
                                 std::uint16_t rtp_seq,
                                 std::uint8_t block_idx,
                                 std::uint8_t block_count,
                                 std::uint16_t shard_idx,
                                 std::uint16_t data_shards,
                                 std::uint8_t fec_pct,
                                 std::uint8_t flags,
                                 const std::vector<std::uint8_t>& payload) {
        std::vector<std::uint8_t> pkt(32 + payload.size(), 0);
        pkt[0] = 0x90; // RTP v2 + FLAG_EXTENSION
        pkt[2] = static_cast<std::uint8_t>(rtp_seq >> 8);
        pkt[3] = static_cast<std::uint8_t>(rtp_seq & 0xFF);
        // NV_VIDEO_PACKET at offset 16
        const std::uint32_t spi = static_cast<std::uint32_t>(rtp_seq) << 8;
        pkt[16] = static_cast<std::uint8_t>(spi & 0xFF);
        pkt[17] = static_cast<std::uint8_t>((spi >> 8) & 0xFF);
        pkt[18] = static_cast<std::uint8_t>((spi >> 16) & 0xFF);
        pkt[19] = static_cast<std::uint8_t>((spi >> 24) & 0xFF);
        pkt[20] = static_cast<std::uint8_t>(frame_idx & 0xFF);
        pkt[21] = static_cast<std::uint8_t>((frame_idx >> 8) & 0xFF);
        pkt[22] = static_cast<std::uint8_t>((frame_idx >> 16) & 0xFF);
        pkt[23] = static_cast<std::uint8_t>((frame_idx >> 24) & 0xFF);
        pkt[24] = flags;
        pkt[26] = 0x10;
        pkt[27] = static_cast<std::uint8_t>((block_idx << 4) | ((block_count - 1) << 6));
        const std::uint32_t fec_info = (static_cast<std::uint32_t>(shard_idx) << 12) |
                                       (static_cast<std::uint32_t>(data_shards) << 22) |
                                       (static_cast<std::uint32_t>(fec_pct) << 4);
        pkt[28] = static_cast<std::uint8_t>(fec_info & 0xFF);
        pkt[29] = static_cast<std::uint8_t>((fec_info >> 8) & 0xFF);
        pkt[30] = static_cast<std::uint8_t>((fec_info >> 16) & 0xFF);
        pkt[31] = static_cast<std::uint8_t>((fec_info >> 24) & 0xFF);
        std::memcpy(pkt.data() + 32, payload.data(), payload.size());
        return pkt;
    };

    ApolloVideoDepacketizer dep(Codec::Av1, 2);
    bool needs_idr = false;

    // 7a. Single-shard IDR frame with 8-byte FRAME_HEADER and lastPayloadLen trimming
    std::vector<std::uint8_t> single_payload = {
        0x01, 15, 0, 2, 14, 0, 0, 0,             // FRAME_HEADER: type=1, latency=15 (1.5ms), frameType=2(IDR), lastPayloadLen=14
        0x12, 0x34, 0x56, 0x78, 0x9A, 0xBC,     // 6 bytes of AV1 OBU payload
        0x00, 0x00, 0x00, 0x00                  // trailing FEC zero-padding to trim
    };
    const auto single_pkt = build_apollo_shard(1, 100, 0, 1, 0, 1, 0, 0x07, single_payload);
    auto out1 = dep.PushDatagram(single_pkt, needs_idr);
    CHECK_FALSE(needs_idr);
    REQUIRE(out1.size() == 1);
    CHECK(out1[0].frame_index == 1);
    CHECK(out1[0].is_idr);
    CHECK(out1[0].host_latency_tenth_ms == 15);
    CHECK(out1[0].bitstream == std::vector<std::uint8_t>{0x12, 0x34, 0x56, 0x78, 0x9A, 0xBC});

    // 7b. Multi-shard frame with 1 lost data shard recovered via nanors GF(256) parity!
    std::vector<std::vector<std::uint8_t>> data_shards(3);
    data_shards[0] = build_apollo_shard(2, 101, 0, 1, 0, 3, 50, 0x05,
                                        {0x01, 0, 0, 1, 4, 0, 0, 0, 0xAA, 0xBB, 0xCC, 0xDD});
    data_shards[1] = build_apollo_shard(2, 102, 0, 1, 1, 3, 50, 0x01,
                                        {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0x00, 0x11, 0x22});
    data_shards[2] = build_apollo_shard(2, 103, 0, 1, 2, 3, 50, 0x03,
                                        {0xDE, 0xAD, 0xBE, 0xEF, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00});
    const auto parity = EncodeNanoRsParity(data_shards, 2);
    REQUIRE(parity.size() == 2);

    // Stamp parity shards with RTP + NV_VIDEO_PACKET headers just like Apollo stream.cpp does
    std::vector<std::uint8_t> parity0 = parity[0];
    std::vector<std::uint8_t> parity1 = parity[1];
    auto stamp_parity = [&](std::vector<std::uint8_t>& p, std::uint16_t seq, std::uint16_t idx) {
        p[0] = 0x90;
        p[2] = static_cast<std::uint8_t>(seq >> 8);
        p[3] = static_cast<std::uint8_t>(seq & 0xFF);
        p[20] = 2; p[21] = 0; p[22] = 0; p[23] = 0;
        p[27] = 0x00;
        const std::uint32_t fi = (static_cast<std::uint32_t>(idx) << 12) | (3u << 22) | (50u << 4);
        p[28] = static_cast<std::uint8_t>(fi & 0xFF);
        p[29] = static_cast<std::uint8_t>((fi >> 8) & 0xFF);
        p[30] = static_cast<std::uint8_t>((fi >> 16) & 0xFF);
        p[31] = static_cast<std::uint8_t>((fi >> 24) & 0xFF);
    };
    stamp_parity(parity0, 104, 3);
    stamp_parity(parity1, 105, 4);

    // Drop data_shards[1] completely; feed shard 0, shard 2, and parity0!
    CHECK(dep.PushDatagram(data_shards[0], needs_idr).empty());
    CHECK(dep.PushDatagram(data_shards[2], needs_idr).empty());
    auto out2 = dep.PushDatagram(parity0, needs_idr);
    REQUIRE(out2.size() == 1);
    CHECK(out2[0].frame_index == 2);
    CHECK_FALSE(out2[0].is_idr);
    CHECK(out2[0].recovered_via_fec);
    CHECK(out2[0].recovered_shards == 1);
    const std::vector<std::uint8_t> expected2 = {
        0xAA, 0xBB, 0xCC, 0xDD,
        0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0x00, 0x11, 0x22,
        0xDE, 0xAD, 0xBE, 0xEF
    };
    CHECK(out2[0].bitstream == expected2);
}

TEST_CASE("artemis streaming: stateless RTSP transactions and app_id == 0 fallback resolution") {
    // 1. Per-transaction RTSP exchange (fresh TCP socket per command, with and without Content-Length).
    den::pal::net::SetLoopbackOnly(true);
    auto listener_res = den::pal::net::ListenTcp(0);
    REQUIRE(listener_res.ok());
    auto listener = listener_res.take();
    const std::uint16_t rtsp_port = listener->Port();
    REQUIRE(rtsp_port != 0);

    std::thread server_thread([&] {
        auto accept_and_read = [&](double timeout_s = 3.0) -> std::unique_ptr<den::pal::net::TcpConnection> {
            const double deadline = den::pal::NowSeconds() + timeout_s;
            std::unique_ptr<den::pal::net::TcpConnection> conn;
            while (den::pal::NowSeconds() < deadline) {
                conn = listener->Accept();
                if (conn) {
                    break;
                }
                den::pal::SleepMs(1);
            }
            if (!conn) {
                return nullptr;
            }
            std::string req;
            std::array<std::uint8_t, 1024> buf{};
            while (den::pal::NowSeconds() < deadline && req.find("\r\n\r\n") == std::string::npos) {
                const long n = conn->Receive(buf);
                if (n > 0) {
                    req.append(reinterpret_cast<const char*>(buf.data()), static_cast<std::size_t>(n));
                } else if (n < 0) {
                    break;
                } else {
                    den::pal::SleepMs(1);
                }
            }
            return conn;
        };
        auto send_all = [&](den::pal::net::TcpConnection& c, std::string_view text) {
            std::size_t off = 0;
            while (off < text.size()) {
                const long n = c.Send(std::span<const std::uint8_t>(
                    reinterpret_cast<const std::uint8_t*>(text.data() + off), text.size() - off));
                if (n > 0) {
                    off += static_cast<std::size_t>(n);
                } else if (n < 0) {
                    break;
                } else {
                    den::pal::SleepMs(1);
                }
            }
        };

        // Tx 1: Content-Length present (keeps socket briefly open to prove Content-Length stops read immediately)
        if (auto c1 = accept_and_read()) {
            send_all(*c1, "RTSP/1.0 200 OK\r\nCSeq: 1\r\nContent-Length: 5\r\n\r\nhello");
            den::pal::SleepMs(40);
        }
        // Tx 2: No Content-Length + Content-Type: application/sdp + split body + clean EOF
        if (auto c2 = accept_and_read()) {
            send_all(*c2, "RTSP/1.0 200 OK\r\nCSeq: 2\r\nContent-Type: application/sdp\r\n\r\n");
            den::pal::SleepMs(5);
            send_all(*c2, "v=0\r\na=x-ss-general.encryptionEnabled:1\r\n");
        }
        // Tx 3: No Content-Length + empty body + clean EOF (Apollo OPTIONS/SETUP style)
        if (auto c3 = accept_and_read()) {
            send_all(*c3,
                     "RTSP/1.0 200 OK\r\nCSeq: 3\r\nSession: DEADBEEFCAFE;timeout = 90\r\n"
                     "Transport: server_port=48000\r\n\r\n");
        }
        // Tx 4: No Content-Length + Content-Type: application/sdp + short idle without immediate close
        if (auto c4 = accept_and_read()) {
            send_all(*c4, "RTSP/1.0 200 OK\r\nCSeq: 4\r\nContent-Type: application/sdp\r\n\r\nv=0\r\ns=idle\r\n");
            den::pal::SleepMs(350);
        }
    });

    const std::string base = std::format("rtsp://127.0.0.1:{}", rtsp_port);
    auto r1 = SendRtspTransaction("127.0.0.1", rtsp_port, BuildRtspRequest("OPTIONS", base, 1), 3000);
    REQUIRE(r1.ok());
    CHECK(r1->status_code == 200);
    CHECK(r1->headers.at("cseq") == "1");
    CHECK(r1->body == "hello");

    auto r2 = SendRtspTransaction("127.0.0.1", rtsp_port, BuildRtspRequest("DESCRIBE", base, 2), 3000);
    REQUIRE(r2.ok());
    CHECK(r2->status_code == 200);
    CHECK(r2->body == "v=0\r\na=x-ss-general.encryptionEnabled:1\r\n");

    auto r3 = SendRtspTransaction("127.0.0.1", rtsp_port,
                                  BuildRtspRequest("SETUP", base + "/streamid=audio/0/0", 3), 3000);
    REQUIRE(r3.ok());
    CHECK(r3->status_code == 200);
    CHECK(r3->headers.at("session") == "DEADBEEFCAFE;timeout = 90");
    CHECK(r3->body.empty());

    const double t4_start = den::pal::NowSeconds();
    auto r4 = SendRtspTransaction("127.0.0.1", rtsp_port, BuildRtspRequest("DESCRIBE", base, 4), 5000);
    const double t4_elapsed = den::pal::NowSeconds() - t4_start;
    REQUIRE(r4.ok());
    CHECK(r4->status_code == 200);
    CHECK(r4->body == "v=0\r\ns=idle\r\n");
    CHECK(t4_elapsed < 1.5);

    server_thread.join();

    // 2. Unsigned 32-bit app ID parsing & URL formatting.
    const std::string big_id_xml =
        "<root status_code=\"200\">"
        "<App><ID>3000000000</ID><AppTitle>BigIdApp</AppTitle><IsHdrSupported>0</IsHdrSupported></App>"
        "</root>";
    auto big_apps = ParseAppListXml(big_id_xml);
    REQUIRE(big_apps.ok());
    REQUIRE(big_apps->size() == 1);

    HostProfile host;
    host.address = "192.168.1.50";
    host.https_port = 47984;
    ClientIdentity id;
    id.unique_id = "0123456789abcdef";
    id.cert_pem = "CERT";
    id.key_pem = "KEY";

    LaunchParams big_lp;
    big_lp.app_id = (*big_apps)[0].id;
    big_lp.ri_key_hex = "00112233445566778899aabbccddeeff";
    CHECK(BuildLaunchUrl(host, id.unique_id, big_lp).find("appid=3000000000") != std::string::npos);

    // 3. app_id == 0 fallback resolution & 404 recovery via /applist.
    const std::vector<RemoteApp> sample_apps = {
        {881448767, "Desktop", true},
        {1001, "Steam Big Picture", true},
        {2002, "Cyberpunk 2077", true},
    };
    CHECK(ResolveAppIdFromList(sample_apps, "cyberpunk 2077") == 2002);
    CHECK(ResolveAppIdFromList(sample_apps, "Missing Game") == 881448767);
    CHECK(ResolveAppIdFromList({}, "Desktop") == 0);

    int applist_calls = 0;
    std::vector<std::string> launch_urls;
    PairingTransport mock_t;
    mock_t.mtls_get = [&](const den::pal::artemis::MutualTlsRequest& req) {
        den::pal::artemis::MutualTlsResponse r;
        r.status = 200;
        if (req.url.find("/applist?") != std::string::npos) {
            ++applist_calls;
            r.body = "<root status_code=\"200\">"
                     "<App><ID>881448767</ID><AppTitle>Desktop</AppTitle><IsHdrSupported>1</IsHdrSupported></App>"
                     "<App><ID>1001</ID><AppTitle>Steam Big Picture</AppTitle><IsHdrSupported>1</IsHdrSupported></App>"
                     "<App><ID>2002</ID><AppTitle>Cyberpunk 2077</AppTitle><IsHdrSupported>1</IsHdrSupported></App>"
                     "</root>";
        } else if (req.url.find("/launch?") != std::string::npos) {
            launch_urls.push_back(req.url);
            if (req.url.find("appid=999999") != std::string::npos) {
                r.body = "<root status_code=\"404\" status_message=\"Cannot find requested application\">"
                         "<gamesession>0</gamesession></root>";
            } else {
                r.body = "<root status_code=\"200\"><gamesession>1</gamesession>"
                         "<sessionUrl0>rtsp://192.168.1.50:48010</sessionUrl0></root>";
            }
        }
        return r;
    };

    // 3a. app_id == 0 resolves app_title via /applist before calling /launch.
    LaunchParams lp_zero;
    lp_zero.app_id = 0;
    lp_zero.ri_key_hex = "00112233445566778899aabbccddeeff";
    auto res_zero = LaunchOrResolveStreamSession(host, id, lp_zero, "Cyberpunk 2077", 0, &mock_t);
    REQUIRE(res_zero.ok());
    CHECK(applist_calls == 1);
    CHECK(lp_zero.app_id == 2002);
    REQUIRE(launch_urls.size() == 1);
    CHECK(launch_urls[0].find("appid=2002") != std::string::npos);

    // 3b. app_id == 0 with unmatched title falls back to "Desktop".
    LaunchParams lp_desktop;
    lp_desktop.app_id = 0;
    lp_desktop.ri_key_hex = "00112233445566778899aabbccddeeff";
    auto res_desktop = LaunchOrResolveStreamSession(host, id, lp_desktop, "NotInstalled", 0, &mock_t);
    REQUIRE(res_desktop.ok());
    CHECK(lp_desktop.app_id == 881448767);

    // 3c. Stale app_id returns 404 -> recovers via /applist and retries /launch with real ID.
    launch_urls.clear();
    LaunchParams lp_stale;
    lp_stale.app_id = 999999;
    lp_stale.ri_key_hex = "00112233445566778899aabbccddeeff";
    auto res_stale = LaunchOrResolveStreamSession(host, id, lp_stale, "Steam Big Picture", 0, &mock_t);
    REQUIRE(res_stale.ok());
    CHECK(lp_stale.app_id == 1001);
    REQUIRE(launch_urls.size() == 2);
    CHECK(launch_urls[0].find("appid=999999") != std::string::npos);
    CHECK(launch_urls[1].find("appid=1001") != std::string::npos);
}

TEST_CASE("artemis streaming: CancelStreamSession timeout/status and Stop() retry on launch-attempted session") {
    HostProfile host;
    host.id = "pc-cancel-test";
    host.name = "CancelRig";
    host.address = "127.0.0.1";
    host.http_port = 1;
    host.https_port = 47984;

    ClientIdentity id;
    id.unique_id = "0123456789abcdef";
    id.cert_pem = "CERT";
    id.key_pem = "KEY";

    // 1. CancelStreamSession checks HTTP/XML status and uses a 12-second timeout.
    int seen_timeout = 0;
    PairingTransport cancel_t;
    cancel_t.mtls_get = [&](const den::pal::artemis::MutualTlsRequest& req) {
        seen_timeout = req.timeout_seconds;
        den::pal::artemis::MutualTlsResponse r;
        r.status = 200;
        r.body = "<root status_code=\"503\" status_message=\"Busy\"/>";
        return r;
    };
    const den::Status xml_fail = CancelStreamSession(host, id, &cancel_t);
    CHECK_FALSE(xml_fail.ok);
    CHECK(seen_timeout == 12);
    CHECK(xml_fail.error == "Busy");

    // 2. StreamSession::Stop() sends /cancel even when /launch failed (launch_attempted_ == true),
    //    and retries once after 250 ms if the first /cancel fails.
    const auto tmp_dir = std::filesystem::temp_directory_path() / "emuden-artemis-cancel-retry-test";
    std::filesystem::remove_all(tmp_dir);
    std::filesystem::create_directories(tmp_dir);

    std::atomic<bool> launch_called{false};
    std::atomic<int> cancel_calls{0};
    PairingTransport session_t;
    session_t.mtls_get = [&](const den::pal::artemis::MutualTlsRequest& req) {
        den::pal::artemis::MutualTlsResponse r;
        if (req.url.find("/launch?") != std::string::npos || req.url.find("/resume?") != std::string::npos) {
            launch_called.store(true, std::memory_order_release);
            r.status = 500;
            r.error = "Simulated mid-launch abort";
            return r;
        }
        if (req.url.find("/cancel?") != std::string::npos) {
            const int attempt = cancel_calls.fetch_add(1, std::memory_order_acq_rel) + 1;
            if (attempt == 1) {
                r.status = 503;
                r.error = "Transient error";
            } else {
                r.status = 200;
                r.body = "<root status_code=\"200\"><cancel>1</cancel></root>";
            }
            return r;
        }
        r.status = 404;
        return r;
    };

    StreamSessionConfig cfg;
    cfg.host = host;
    cfg.app_id = 1001;
    cfg.app_title = "Desktop";
    cfg.streaming_dir = tmp_dir;
    cfg.client_caps = Handheld120HzHdrCaps();
    cfg.custom_transport = &session_t;

    {
        StreamSession session;
        session.Start(cfg);
        const double deadline = den::pal::NowSeconds() + 15.0;
        while (den::pal::NowSeconds() < deadline &&
               (!launch_called.load(std::memory_order_acquire) ||
                session.State() == StreamState::Connecting)) {
            den::pal::SleepMs(10);
        }
        REQUIRE(launch_called.load(std::memory_order_acquire));

        session.Stop();
        CHECK(session.State() == StreamState::Disconnected);
        CHECK(cancel_calls.load(std::memory_order_acquire) == 2);

        // Stop() is idempotent and does not re-send /cancel.
        session.Stop();
        CHECK(cancel_calls.load(std::memory_order_acquire) == 2);
    }

    std::filesystem::remove_all(tmp_dir);
}

TEST_CASE("artemis streaming: Desktop virtual display cancels stale paused session and launches fresh with sops=1") {
    HostProfile host;
    host.id = "pc-desktop-vd";
    host.name = "DesktopRig";
    host.address = "192.168.1.50";
    host.http_port = 47989;
    host.https_port = 47984;
    host.supports_apollo_virtual_display = true;

    ClientIdentity id;
    id.unique_id = "0123456789abcdef";
    id.cert_pem = "CERT";
    id.key_pem = "KEY";

    // 1. BuildLaunchUrl emits sops=1 and virtualDisplay=1 when configured.
    LaunchParams lp;
    lp.app_id = 881448767;
    lp.ri_key_hex = "00112233445566778899aabbccddeeff";
    lp.sops = true;
    lp.profile.virtual_display = true;
    const std::string url = BuildLaunchUrl(host, id.unique_id, lp);
    CHECK(url.find("sops=1") != std::string::npos);
    CHECK(url.find("virtualDisplay=1") != std::string::npos);

    // 2. Desktop virtual-display launch with a matching paused current_game_id cancels first and issues /launch (not /resume).
    std::vector<std::string> urls;
    PairingTransport mock_t;
    mock_t.mtls_get = [&](const den::pal::artemis::MutualTlsRequest& req) {
        urls.push_back(req.url);
        den::pal::artemis::MutualTlsResponse r;
        r.status = 200;
        if (req.url.find("/cancel?") != std::string::npos) {
            r.body = "<root status_code=\"200\"><cancel>1</cancel></root>";
        } else if (req.url.find("/launch?") != std::string::npos) {
            r.body = "<root status_code=\"200\"><gamesession>1</gamesession>"
                     "<sessionUrl0>rtsp://192.168.1.50:48010</sessionUrl0></root>";
        } else if (req.url.find("/resume?") != std::string::npos) {
            r.body = "<root status_code=\"200\"><resume>1</resume>"
                     "<sessionUrl0>rtsp://192.168.1.50:48010</sessionUrl0></root>";
        } else {
            r.status = 404;
        }
        return r;
    };

    LaunchParams desktop_lp = lp;
    desktop_lp.resume = false;
    auto desktop_res = LaunchOrResolveStreamSession(host, id, desktop_lp, "Desktop", 881448767, &mock_t);
    REQUIRE(desktop_res.ok());
    REQUIRE(urls.size() == 2);
    CHECK(urls[0].find("/cancel?") != std::string::npos);
    CHECK(urls[1].find("/launch?") != std::string::npos);
    CHECK(urls[1].find("virtualDisplay=1") != std::string::npos);
    CHECK(urls[1].find("sops=1") != std::string::npos);
    CHECK_FALSE(desktop_lp.resume);

    // 3. Non-Desktop games keep /resume when current_game_id matches.
    urls.clear();
    LaunchParams game_lp = lp;
    game_lp.app_id = 2002;
    game_lp.resume = true;
    auto game_res = LaunchOrResolveStreamSession(host, id, game_lp, "Cyberpunk 2077", 2002, &mock_t);
    REQUIRE(game_res.ok());
    REQUIRE(urls.size() == 1);
    CHECK(urls[0].find("/resume?") != std::string::npos);
}

TEST_CASE("artemis streaming: depacketizer IDR recovery gate, gap detection, and UDP receive buffer") {
    auto build_shard = [](std::uint32_t frame_idx, std::uint16_t rtp_seq, std::uint16_t shard_idx,
                          std::uint16_t data_shards, std::uint8_t fec_pct, std::uint8_t flags,
                          const std::vector<std::uint8_t>& payload) {
        std::vector<std::uint8_t> pkt(16 + 16 + payload.size(), 0);
        pkt[0] = 0x90; // RTP v2 + extension
        pkt[2] = static_cast<std::uint8_t>(rtp_seq >> 8);
        pkt[3] = static_cast<std::uint8_t>(rtp_seq & 0xFF);
        pkt[20] = static_cast<std::uint8_t>(frame_idx & 0xFF);
        pkt[21] = static_cast<std::uint8_t>((frame_idx >> 8) & 0xFF);
        pkt[22] = static_cast<std::uint8_t>((frame_idx >> 16) & 0xFF);
        pkt[23] = static_cast<std::uint8_t>((frame_idx >> 24) & 0xFF);
        pkt[24] = flags;
        pkt[27] = 0x00;
        const std::uint32_t fi = (static_cast<std::uint32_t>(shard_idx) << 12) |
                                 (static_cast<std::uint32_t>(data_shards) << 22) |
                                 (static_cast<std::uint32_t>(fec_pct) << 4);
        pkt[28] = static_cast<std::uint8_t>(fi & 0xFF);
        pkt[29] = static_cast<std::uint8_t>((fi >> 8) & 0xFF);
        pkt[30] = static_cast<std::uint8_t>((fi >> 16) & 0xFF);
        pkt[31] = static_cast<std::uint8_t>((fi >> 24) & 0xFF);
        std::memcpy(pkt.data() + 32, payload.data(), payload.size());
        return pkt;
    };
    auto make_payload = [](bool is_idr, std::uint8_t tag) {
        return std::vector<std::uint8_t>{0x01, 10, 0, static_cast<std::uint8_t>(is_idr ? 2 : 1), 12, 0, 0, 0,
                                          tag,  0xAA, 0xBB, 0xCC};
    };

    ApolloVideoDepacketizer dep(Codec::H264, 2);
    bool needs_idr = false;

    // 1. P-frame arriving before the initial IDR must be suppressed and signal needs_idr.
    CHECK(dep.WaitingForIdr());
    CHECK(dep.PushDatagram(build_shard(1, 10, 0, 1, 0, 0x07, make_payload(false, 0x01)), needs_idr).empty());
    CHECK(needs_idr);
    CHECK(dep.WaitingForIdr());

    // 2. Non-RTP datagram (e.g. SS_PING) is safely ignored.
    const std::vector<std::uint8_t> non_rtp(32, 0x00);
    CHECK(dep.PushDatagram(non_rtp, needs_idr).empty());
    CHECK_FALSE(needs_idr);

    // 3. Initial IDR clears gate and emits frame 2.
    auto out_idr = dep.PushDatagram(build_shard(2, 11, 0, 1, 0, 0x07, make_payload(true, 0x02)), needs_idr);
    CHECK_FALSE(needs_idr);
    CHECK_FALSE(dep.WaitingForIdr());
    REQUIRE(out_idr.size() == 1);
    CHECK(out_idr[0].frame_index == 2);
    CHECK(out_idr[0].is_idr);

    // 4. Complete missing-frame gap (frame 3 has zero packets at all): P-frames 4..6 wait up to reorder
    // window, then trigger IDR request and suppress P-frames until frame 7 IDR arrives.
    CHECK(dep.PushDatagram(build_shard(4, 13, 0, 1, 0, 0x07, make_payload(false, 0x04)), needs_idr).empty());
    CHECK_FALSE(needs_idr);
    CHECK(dep.PushDatagram(build_shard(5, 14, 0, 1, 0, 0x07, make_payload(false, 0x05)), needs_idr).empty());
    CHECK_FALSE(needs_idr);
    CHECK(dep.PushDatagram(build_shard(6, 15, 0, 1, 0, 0x07, make_payload(false, 0x06)), needs_idr).empty());
    CHECK(needs_idr);
    CHECK(dep.WaitingForIdr());

    auto out_idr2 = dep.PushDatagram(build_shard(7, 16, 0, 1, 0, 0x07, make_payload(true, 0x07)), needs_idr);
    CHECK_FALSE(needs_idr);
    CHECK_FALSE(dep.WaitingForIdr());
    REQUIRE(out_idr2.size() == 1);
    CHECK(out_idr2[0].frame_index == 7);
    CHECK(out_idr2[0].is_idr);

    // 5. Partial incomplete frame (frame 8 missing shard 1 with no parity) followed by frames 9..11
    // drops frame 8 and suppresses P-frames 9..11 until frame 12 IDR.
    CHECK(dep.PushDatagram(build_shard(8, 17, 0, 2, 0, 0x05, make_payload(false, 0x08)), needs_idr).empty());
    CHECK(dep.PushDatagram(build_shard(9, 19, 0, 1, 0, 0x07, make_payload(false, 0x09)), needs_idr).empty());
    CHECK(dep.PushDatagram(build_shard(10, 20, 0, 1, 0, 0x07, make_payload(false, 0x0A)), needs_idr).empty());
    CHECK(dep.PushDatagram(build_shard(11, 21, 0, 1, 0, 0x07, make_payload(false, 0x0B)), needs_idr).empty());
    CHECK(needs_idr);
    CHECK(dep.WaitingForIdr());

    auto out_idr3 = dep.PushDatagram(build_shard(12, 22, 0, 1, 0, 0x07, make_payload(true, 0x0C)), needs_idr);
    REQUIRE(out_idr3.size() == 1);
    CHECK(out_idr3[0].frame_index == 12);
    CHECK_FALSE(dep.WaitingForIdr());

    // 6. Decoder RequestRecovery() suppresses P-frames until next IDR.
    dep.RequestRecovery();
    CHECK(dep.WaitingForIdr());
    CHECK(dep.PushDatagram(build_shard(13, 23, 0, 1, 0, 0x07, make_payload(false, 0x0D)), needs_idr).empty());
    CHECK(needs_idr);
    auto out_idr4 = dep.PushDatagram(build_shard(14, 24, 0, 1, 0, 0x07, make_payload(true, 0x0E)), needs_idr);
    REQUIRE(out_idr4.size() == 1);
    CHECK(out_idr4[0].frame_index == 14);
    CHECK_FALSE(dep.WaitingForIdr());

    // 7. Mismatched FEC shard counts in the same BlockSlot are ignored without crashing.
    CHECK(dep.PushDatagram(build_shard(15, 25, 0, 2, 0, 0x05, make_payload(false, 0x0F)), needs_idr).empty());
    CHECK(dep.PushDatagram(build_shard(15, 26, 1, 3, 0, 0x03, {0x11, 0x22, 0x33, 0x44}), needs_idr).empty());

    // 8. UdpSocket::SetReceiveBufferSize succeeds on loopback UDP socket.
    den::pal::net::SetLoopbackOnly(true);
    auto udp_res = den::pal::net::OpenUdp(0, false);
    REQUIRE(udp_res.ok());
    CHECK(udp_res.value()->SetReceiveBufferSize(4 * 1024 * 1024));
}

TEST_CASE("network quality: ProbeHostNetwork warms up connection and keeps exact sample count") {
    den::pal::net::SetLoopbackOnly(true);
    auto listener_res = den::pal::net::ListenTcp(0);
    REQUIRE(listener_res.ok());
    auto listener = std::move(listener_res.value());
    const std::uint16_t port = listener->Port();
    REQUIRE(port != 0);

    std::atomic<bool> srv_ready{false};
    std::atomic<bool> stop_accept{false};
    std::atomic<int> accepted{0};
    std::thread srv([&] {
        std::vector<std::unique_ptr<den::pal::net::TcpConnection>> conns;
        srv_ready.store(true);
        while (!stop_accept.load()) {
            while (auto c = listener->Accept()) {
                ++accepted;
                conns.push_back(std::move(c));
            }
            std::this_thread::yield();
        }
        while (auto c = listener->Accept()) {
            ++accepted;
            conns.push_back(std::move(c));
        }
    });
    while (!srv_ready.load()) {
        std::this_thread::yield();
    }

    ProbeConfig cfg;
    cfg.host_address = "127.0.0.1";
    cfg.port = port;
    cfg.probe_count = 4;
    cfg.timeout_ms = 1200;
    const NetworkMetrics m = ProbeHostNetwork(cfg);

    stop_accept.store(true);
    srv.join();

    CHECK(m.probe_succeeded);
    CHECK(m.is_lan);
    CHECK(m.samples_sent == 4);
    CHECK(m.samples_received == 4);
    CHECK(m.packet_loss_pct == Approx(0.0));
    CHECK(accepted.load() >= 5);
}

TEST_CASE("reverse bridge: frame codec, punch detection, and private IPv4 helpers") {
    const std::vector<std::uint8_t> payload = {'h', 'e', 'l', 'l', 'o'};
    const std::vector<std::uint8_t> f1 = EncodeBridgeFrame(BridgeFrameType::Hello, 0, payload);
    const std::vector<std::uint8_t> f2 = EncodeBridgeOpenFrame(7, 47989);
    const std::vector<std::uint8_t> f3 = EncodeBridgeWindowFrame(7, 65536);

    std::vector<std::uint8_t> stream;
    // Partial feed should return false cleanly without consuming bytes.
    stream.insert(stream.end(), f1.begin(), f1.begin() + 4);
    BridgeFrame out;
    bool proto_err = false;
    CHECK_FALSE(TryDecodeBridgeFrame(stream, out, &proto_err));
    CHECK_FALSE(proto_err);
    CHECK(stream.size() == 4);

    stream.insert(stream.end(), f1.begin() + 4, f1.end());
    stream.insert(stream.end(), f2.begin(), f2.end());
    stream.insert(stream.end(), f3.begin(), f3.end());

    REQUIRE(TryDecodeBridgeFrame(stream, out, &proto_err));
    CHECK_FALSE(proto_err);
    CHECK(out.type == BridgeFrameType::Hello);
    CHECK(out.stream_id == 0);
    CHECK(out.payload == payload);

    REQUIRE(TryDecodeBridgeFrame(stream, out, &proto_err));
    CHECK(out.type == BridgeFrameType::Open);
    CHECK(out.stream_id == 7);
    REQUIRE(out.payload.size() == 2);
    CHECK(((static_cast<std::uint16_t>(out.payload[0]) << 8) | out.payload[1]) == 47989);

    REQUIRE(TryDecodeBridgeFrame(stream, out, &proto_err));
    CHECK(out.type == BridgeFrameType::Window);
    CHECK(out.stream_id == 7);
    CHECK(stream.empty());

    // Oversized / invalid length flags protocol error and clears buffer.
    std::vector<std::uint8_t> bad = {static_cast<std::uint8_t>(BridgeFrameType::Data), 0, 0, 0, 1, 0x7F, 0, 0, 0};
    CHECK_FALSE(TryDecodeBridgeFrame(bad, out, &proto_err));
    CHECK(proto_err);
    CHECK(bad.empty());

    const std::array<std::uint8_t, 15> punch = {'E', 'M', 'U', 'D', 'E', 'N', '_', 'P', 'U', 'N', 'C', 'H', '_', 'V', '1'};
    const std::array<std::uint8_t, 4> ping = {'P', 'I', 'N', 'G'};
    CHECK(IsUdpPunchPacket(punch));
    CHECK_FALSE(IsUdpPunchPacket(ping));

    CHECK(IsPrivateIpv4(den::pal::net::Address::Parse("192.168.1.40")->ip));
    CHECK(IsPrivateIpv4(den::pal::net::Address::Parse("10.0.0.5")->ip));
    CHECK(IsPrivateIpv4(den::pal::net::Address::Parse("172.16.4.2")->ip));
    CHECK_FALSE(IsPrivateIpv4(den::pal::net::Address::Parse("127.0.0.1")->ip));
    CHECK_FALSE(IsPrivateIpv4(den::pal::net::Address::Parse("8.8.8.8")->ip));
    CHECK(IsPrivateOrLoopbackIpv4(den::pal::net::Address::Parse("127.0.0.1")->ip));
}

TEST_CASE("reverse bridge: beacon reply, loopback multiplexing, and 1 MiB flow-controlled transfer") {
    den::pal::net::SetLoopbackOnly(true);
    ReverseHostBridge bridge(0, 0);
    REQUIRE(bridge.Start().ok);
    const std::uint16_t beacon_port = bridge.BeaconPort();
    const std::uint16_t bridge_port = bridge.BridgePort();
    REQUIRE(beacon_port != 0);
    REQUIRE(bridge_port != 0);

    // Verify UDP beacon replies with client bridge_port.
    {
        auto udp_res = den::pal::net::OpenUdp(0, false);
        REQUIRE(udp_res.ok());
        auto udp = std::move(udp_res.value());
        const std::string hello_udp = std::string(kEmudenHostHelloPrefix) + "{\"host_name\":\"TEST-PC\"}";
        REQUIRE(udp->SendTo(den::pal::net::Address::Loopback(beacon_port),
                            std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(hello_udp.data()),
                                                          hello_udp.size())));
        std::string reply_str;
        const double t0 = den::pal::NowSeconds();
        while (den::pal::NowSeconds() - t0 < 2.0) {
            if (auto dg = udp->Receive()) {
                reply_str.assign(reinterpret_cast<const char*>(dg->data.data()), dg->data.size());
                break;
            }
            den::pal::SleepMs(5);
        }
        REQUIRE(reply_str.starts_with(kEmudenClientBridgePrefix));
        const auto parsed = den::ParseJson(reply_str.substr(kEmudenClientBridgePrefix.size()));
        REQUIRE(parsed.has_value());
        const auto* bp = parsed->Find("bridge_port");
        REQUIRE(bp != nullptr);
        CHECK(static_cast<std::uint16_t>(bp->number) == bridge_port);
    }

    // Mock host reverse-bridge peer over loopback sending 1 MiB when stream opens on target_port 47970.
    constexpr std::size_t kTransferBytes = 1024u * 1024u;
    std::atomic<bool> stop_mock{false};
    std::thread mock_host([&] {
        auto conn_res = den::pal::net::ConnectTcp(den::pal::net::Address::Loopback(bridge_port));
        if (!conn_res) {
            return;
        }
        auto conn = std::move(conn_res.value());
        const double wait0 = den::pal::NowSeconds();
        while (!conn->Ready() && den::pal::NowSeconds() - wait0 < 2.0) {
            den::pal::SleepMs(2);
        }
        const std::string hello_json =
            "{\"host_name\":\"PC-DOUBLE-NAT\",\"unique_id\":\"uid-dn-1\",\"address\":\"192.168.68.56\","
            "\"http_port\":47989,\"https_port\":47984,\"rtsp_port\":48010,\"rom_port\":47970,"
            "\"is_emuden_host\":true,\"is_apollo\":true,\"auto_pair_lan\":true}";
        const auto hello_frame = EncodeBridgeFrame(
            BridgeFrameType::Hello, 0,
            std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(hello_json.data()),
                                          hello_json.size()));
        std::size_t off = 0;
        while (off < hello_frame.size()) {
            const long w = conn->Send(std::span<const std::uint8_t>(hello_frame.data() + off, hello_frame.size() - off));
            if (w < 0) return;
            if (w == 0) { den::pal::SleepMs(1); continue; }
            off += static_cast<std::size_t>(w);
        }

        std::vector<std::uint8_t> rx_buf;
        std::array<std::uint8_t, 8192> tmp{};
        std::uint32_t open_sid = 0;
        std::uint32_t send_credit = kBridgeInitialWindowBytes;
        std::size_t total_sent = 0;

        auto send_frame = [&](const std::vector<std::uint8_t>& f) {
            std::size_t fo = 0;
            while (fo < f.size() && !stop_mock.load()) {
                const long w = conn->Send(std::span<const std::uint8_t>(f.data() + fo, f.size() - fo));
                if (w < 0) return false;
                if (w == 0) { den::pal::SleepMs(1); continue; }
                fo += static_cast<std::size_t>(w);
            }
            return !stop_mock.load();
        };

        while (!stop_mock.load()) {
            const long n = conn->Receive(tmp);
            if (n < 0) break;
            if (n > 0) {
                rx_buf.insert(rx_buf.end(), tmp.begin(), tmp.begin() + n);
                BridgeFrame f;
                while (TryDecodeBridgeFrame(rx_buf, f)) {
                    if (f.type == BridgeFrameType::Ping) {
                        send_frame(EncodeBridgeFrame(BridgeFrameType::Pong, 0, f.payload));
                    } else if (f.type == BridgeFrameType::Open && f.stream_id != 0) {
                        open_sid = f.stream_id;
                        send_frame(EncodeBridgeFrame(BridgeFrameType::OpenOk, open_sid));
                    } else if (f.type == BridgeFrameType::Window && f.stream_id == open_sid && f.payload.size() == 4) {
                        send_credit += (static_cast<std::uint32_t>(f.payload[0]) << 24) |
                                       (static_cast<std::uint32_t>(f.payload[1]) << 16) |
                                       (static_cast<std::uint32_t>(f.payload[2]) << 8) |
                                       static_cast<std::uint32_t>(f.payload[3]);
                    }
                }
            }
            if (open_sid != 0 && total_sent < kTransferBytes && send_credit > 0) {
                const std::size_t chunk_sz = std::min<std::size_t>(
                    {kBridgeChunkBytes, kTransferBytes - total_sent, static_cast<std::size_t>(send_credit)});
                std::vector<std::uint8_t> chunk(chunk_sz);
                for (std::size_t i = 0; i < chunk_sz; ++i) {
                    chunk[i] = static_cast<std::uint8_t>((total_sent + i) & 0xFFu);
                }
                send_credit -= static_cast<std::uint32_t>(chunk_sz);
                total_sent += chunk_sz;
                if (!send_frame(EncodeBridgeFrame(BridgeFrameType::Data, open_sid, chunk))) {
                    break;
                }
                if (total_sent == kTransferBytes) {
                    send_frame(EncodeBridgeFrame(BridgeFrameType::Close, open_sid));
                }
            } else {
                den::pal::SleepMs(1);
            }
        }
    });

    HostProfile saved;
    saved.name = "PC-DOUBLE-NAT";
    saved.unique_id = "uid-dn-1";
    saved.address = "192.168.68.56";
    BridgedHostEndpoint ep;
    const double t0 = den::pal::NowSeconds();
    while (den::pal::NowSeconds() - t0 < 3.0) {
        ep = bridge.ResolveHost(saved);
        if (ep.active) {
            break;
        }
        den::pal::SleepMs(10);
    }
    REQUIRE(ep.active);
    CHECK(ep.address == "127.0.0.1");
    CHECK(ep.rom_port != 0);

    const auto list = bridge.ListDiscoveredHosts();
    REQUIRE(list.size() == 1);
    CHECK(list[0].address == "192.168.68.56");
    CHECK(list[0].unique_id == "uid-dn-1");

    auto cli_res = den::pal::net::ConnectTcp("127.0.0.1", ep.rom_port, 3000);
    REQUIRE(cli_res.ok());
    auto cli = cli_res.take();
    cli->SetTimeoutMs(3000);

    std::vector<std::uint8_t> received;
    received.reserve(kTransferBytes);
    std::array<std::uint8_t, 16384> rbuf{};
    while (received.size() < kTransferBytes) {
        const long n = cli->Receive(rbuf);
        REQUIRE(n >= 0);
        if (n == 0) break;
        received.insert(received.end(), rbuf.begin(), rbuf.begin() + n);
    }
    REQUIRE(received.size() == kTransferBytes);
    bool exact_match = true;
    for (std::size_t i = 0; i < kTransferBytes; ++i) {
        if (received[i] != static_cast<std::uint8_t>(i & 0xFFu)) {
            exact_match = false;
            break;
        }
    }
    CHECK(exact_match);

    stop_mock.store(true);
    mock_host.join();
    bridge.Stop();
}

TEST_CASE("udp reliable link: recovers 15% packet loss, reordering, duplicates, and 256 KiB payload") {
    constexpr std::size_t kPayloadBytes = 256u * 1024u;
    std::vector<std::uint8_t> expected(kPayloadBytes);
    for (std::size_t i = 0; i < kPayloadBytes; ++i) {
        expected[i] = static_cast<std::uint8_t>((i * 131u + 17u) & 0xFFu);
    }

    UdpReliableLink a(0x12345678u);
    UdpReliableLink b(0x12345678u);
    a.QueueSend(expected);

    std::vector<std::uint8_t> received;
    double now_s = 1.0;
    std::uint64_t pkt_idx = 0;

    for (int tick = 0; tick < 8000 && received.size() < kPayloadBytes; ++tick) {
        now_s += 0.002;
        auto a_pkts = a.PollOutgoing(now_s);
        // Simulate reordering by delivering odd packets before even, dropping ~15%, and duplicating ~5%.
        std::vector<std::vector<std::uint8_t>> reordered;
        for (std::size_t i = 1; i < a_pkts.size(); i += 2) {
            reordered.push_back(a_pkts[i]);
        }
        for (std::size_t i = 0; i < a_pkts.size(); i += 2) {
            reordered.push_back(a_pkts[i]);
        }
        for (const auto& p : reordered) {
            ++pkt_idx;
            if ((pkt_idx % 7u) == 0u) {
                continue; // Drop ~14.3%
            }
            REQUIRE(b.OnDatagram(p, now_s));
            if ((pkt_idx % 19u) == 0u) {
                REQUIRE(b.OnDatagram(p, now_s)); // Duplicate
            }
        }
        const auto chunk = b.TakeReceived();
        received.insert(received.end(), chunk.begin(), chunk.end());

        auto b_pkts = b.PollOutgoing(now_s);
        for (const auto& p : b_pkts) {
            ++pkt_idx;
            if ((pkt_idx % 7u) == 0u) {
                continue;
            }
            REQUIRE(a.OnDatagram(p, now_s));
        }
    }
    REQUIRE(received.size() == kPayloadBytes);
    CHECK(received == expected);
}

TEST_CASE("reverse bridge: sibling-NAT UDP punch + reliable tunnel + loopback proxy transfer") {
    den::pal::net::SetLoopbackOnly(true);
    ReverseHostBridge bridge(0, 0, 0);
    REQUIRE(bridge.Start().ok);
    const std::uint16_t client_sib_port = bridge.SiblingPort();
    REQUIRE(client_sib_port != 0);

    auto host_udp_res = den::pal::net::OpenUdp(0, false);
    REQUIRE(host_udp_res.ok());
    auto host_udp = host_udp_res.take();
    const std::uint16_t host_sib_port = host_udp->Port();
    REQUIRE(host_sib_port != 0);

    constexpr std::size_t kTransferBytes = 256u * 1024u;
    std::atomic<bool> stop_host{false};
    std::thread mock_host([&] {
        UdpReliableLink link(9001);
        den::pal::net::Address client_addr = den::pal::net::Address::Loopback(client_sib_port);
        bool acked = false;
        bool hello_sent = false;
        std::vector<std::uint8_t> rx_buf;
        std::uint32_t open_sid = 0;
        std::size_t total_sent = 0;
        std::uint32_t credit = kBridgeInitialWindowBytes;

        const std::string punch_msg =
            std::string(kEmudenHostPunchPrefix) +
            "{\"host_name\":\"SIBLING-PC\",\"unique_id\":\"uid-sib-1\",\"address\":\"192.168.68.56\","
            "\"http_port\":47989,\"https_port\":47984,\"rtsp_port\":48010,\"rom_port\":47970,"
            "\"session_id\":9001,\"client_observed_ip\":\"192.168.1.99\",\"auto_pair_lan\":true}";
        host_udp->SendTo(client_addr, std::span<const std::uint8_t>(
                                          reinterpret_cast<const std::uint8_t*>(punch_msg.data()),
                                          punch_msg.size()));

        while (!stop_host.load()) {
            const double now = den::pal::NowSeconds();
            while (auto dg = host_udp->Receive()) {
                client_addr = dg->from;
                if (UdpReliableLink::IsReliablePacket(dg->data)) {
                    link.OnDatagram(dg->data, now);
                    const auto chunk = link.TakeReceived();
                    rx_buf.insert(rx_buf.end(), chunk.begin(), chunk.end());
                } else {
                    const std::string_view txt(reinterpret_cast<const char*>(dg->data.data()), dg->data.size());
                    if (txt.starts_with(kEmudenClientPunchPrefix)) {
                        acked = true;
                    }
                }
            }
            if (acked && !hello_sent) {
                hello_sent = true;
                const std::string hello_json =
                    "{\"host_name\":\"SIBLING-PC\",\"unique_id\":\"uid-sib-1\",\"address\":\"192.168.68.56\","
                    "\"http_port\":47989,\"https_port\":47984,\"rtsp_port\":48010,\"rom_port\":47970,"
                    "\"client_observed_ip\":\"192.168.1.99\",\"auto_pair_lan\":true}";
                link.QueueSend(EncodeBridgeFrame(
                    BridgeFrameType::Hello, 0,
                    std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(hello_json.data()),
                                                  hello_json.size())));
            }
            BridgeFrame f;
            while (TryDecodeBridgeFrame(rx_buf, f)) {
                if (f.type == BridgeFrameType::Ping) {
                    link.QueueSend(EncodeBridgeFrame(BridgeFrameType::Pong, 0, f.payload));
                } else if (f.type == BridgeFrameType::Open && f.stream_id != 0) {
                    open_sid = f.stream_id;
                    link.QueueSend(EncodeBridgeFrame(BridgeFrameType::OpenOk, open_sid));
                } else if (f.type == BridgeFrameType::Window && f.stream_id == open_sid && f.payload.size() == 4) {
                    credit += (static_cast<std::uint32_t>(f.payload[0]) << 24) |
                              (static_cast<std::uint32_t>(f.payload[1]) << 16) |
                              (static_cast<std::uint32_t>(f.payload[2]) << 8) |
                              static_cast<std::uint32_t>(f.payload[3]);
                }
            }
            if (open_sid != 0 && total_sent < kTransferBytes && credit > 0 && link.PendingSendBytes() < 128u * 1024u) {
                const std::size_t take = std::min<std::size_t>(
                    {kBridgeChunkBytes, kTransferBytes - total_sent, static_cast<std::size_t>(credit)});
                std::vector<std::uint8_t> chunk(take);
                for (std::size_t i = 0; i < take; ++i) {
                    chunk[i] = static_cast<std::uint8_t>((total_sent + i) & 0xFFu);
                }
                credit -= static_cast<std::uint32_t>(take);
                total_sent += take;
                link.QueueSend(EncodeBridgeFrame(BridgeFrameType::Data, open_sid, chunk));
                if (total_sent == kTransferBytes) {
                    link.QueueSend(EncodeBridgeFrame(BridgeFrameType::Close, open_sid));
                }
            }
            for (const auto& pkt : link.PollOutgoing(now)) {
                host_udp->SendTo(client_addr, pkt);
            }
            den::pal::SleepMs(1);
        }
    });

    HostProfile saved;
    saved.unique_id = "uid-sib-1";
    saved.address = "192.168.68.56";
    BridgedHostEndpoint ep;
    const double t0 = den::pal::NowSeconds();
    while (den::pal::NowSeconds() - t0 < 3.0) {
        ep = bridge.ResolveHost(saved);
        if (ep.active) {
            break;
        }
        den::pal::SleepMs(10);
    }
    REQUIRE(ep.active);
    CHECK(ep.sibling_nat);
    CHECK(ep.client_lan_ip == "192.168.1.99");
    CHECK(ep.host_punch_ip == "127.0.0.1");
    CHECK(ep.rom_port != 0);

    auto cli_res = den::pal::net::ConnectTcp("127.0.0.1", ep.rom_port, 3000);
    REQUIRE(cli_res.ok());
    auto cli = cli_res.take();
    cli->SetTimeoutMs(3000);
    std::vector<std::uint8_t> rx;
    rx.reserve(kTransferBytes);
    std::array<std::uint8_t, 16384> rbuf{};
    while (rx.size() < kTransferBytes) {
        const long n = cli->Receive(rbuf);
        REQUIRE(n >= 0);
        if (n == 0) break;
        rx.insert(rx.end(), rbuf.begin(), rbuf.begin() + n);
    }
    REQUIRE(rx.size() == kTransferBytes);
    for (std::size_t i = 0; i < kTransferBytes; ++i) {
        REQUIRE(rx[i] == static_cast<std::uint8_t>(i & 0xFFu));
    }

    stop_host.store(true);
    mock_host.join();
    bridge.Stop();
}

TEST_CASE("artemis streaming: StreamSession fails on lost connection and Stop skips blocking /cancel") {
    den::pal::net::SetLoopbackOnly(true);
    const std::filesystem::path tmp_dir =
        std::filesystem::temp_directory_path() / "emuden_stream_keepalive_test";
    std::filesystem::remove_all(tmp_dir);
    std::filesystem::create_directories(tmp_dir);

    auto rtsp_srv_res = den::pal::net::ListenTcp(0);
    REQUIRE(rtsp_srv_res.ok());
    auto rtsp_srv = rtsp_srv_res.take();
    const std::uint16_t rtsp_port = rtsp_srv->Port();

    auto ctrl_udp_res = den::pal::net::OpenUdp(0, true);
    REQUIRE(ctrl_udp_res.ok());
    auto ctrl_udp = ctrl_udp_res.take();
    const std::uint16_t ctrl_port = ctrl_udp->Port();

    auto video_udp_res = den::pal::net::OpenUdp(0, true);
    REQUIRE(video_udp_res.ok());
    auto video_udp = video_udp_res.take();
    const std::uint16_t video_port = video_udp->Port();

    auto audio_udp_res = den::pal::net::OpenUdp(0, true);
    REQUIRE(audio_udp_res.ok());
    auto audio_udp = audio_udp_res.take();
    const std::uint16_t audio_port = audio_udp->Port();

    std::atomic<bool> stop_mock{false};
    std::thread rtsp_thread([&] {
        while (!stop_mock.load(std::memory_order_acquire)) {
            auto c = rtsp_srv->Accept();
            if (!c) {
                den::pal::SleepMs(5);
                continue;
            }
            const double t_wait = den::pal::NowSeconds();
            std::string req;
            std::array<std::uint8_t, 2048> buf{};
            while (req.find("\r\n\r\n") == std::string::npos && (den::pal::NowSeconds() - t_wait) < 2.0) {
                const long n = c->Receive(buf);
                if (n < 0) break;
                if (n == 0) {
                    den::pal::SleepMs(2);
                    continue;
                }
                req.append(reinterpret_cast<const char*>(buf.data()), static_cast<std::size_t>(n));
            }
            const auto sp = req.find(' ');
            const std::string method = sp != std::string::npos ? req.substr(0, sp) : "";
            int cseq = 1;
            if (const auto cp = req.find("CSeq: "); cp != std::string::npos) {
                cseq = std::atoi(req.c_str() + cp + 6);
            }
            std::string resp = "RTSP/1.0 200 OK\r\nCSeq: " + std::to_string(cseq) + "\r\n";
            std::string body;
            if (method == "DESCRIBE") {
                body = "a=rtpmap:97 opus/48000/2\r\n";
                resp += "Content-Type: application/sdp\r\n";
            } else if (method == "SETUP") {
                if (req.find("audio") != std::string::npos) {
                    resp += "Session: S1\r\nTransport: unicast;server_port=" + std::to_string(audio_port) +
                            "\r\nX-SS-Ping-Payload: 454D5544454E4155\r\n";
                } else if (req.find("video") != std::string::npos) {
                    resp += "Session: S1\r\nTransport: unicast;server_port=" + std::to_string(video_port) +
                            "\r\nX-SS-Ping-Payload: 454D5544454E5649\r\n";
                } else {
                    resp += "Session: S1\r\nTransport: unicast;server_port=" + std::to_string(ctrl_port) +
                            "\r\nX-SS-Connect-Data: 1234\r\n";
                }
            }
            resp += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
            std::size_t sent = 0;
            while (sent < resp.size()) {
                const long w = c->Send(std::span<const std::uint8_t>(
                    reinterpret_cast<const std::uint8_t*>(resp.data() + sent), resp.size() - sent));
                if (w < 0) break;
                if (w == 0) {
                    den::pal::SleepMs(2);
                    continue;
                }
                sent += static_cast<std::size_t>(w);
            }
        }
    });

    // Mock ENet server: sends VERIFY_CONNECT on CONNECT, then goes completely silent to simulate lost host.
    std::thread ctrl_thread([&] {
        bool sent_verify = false;
        while (!stop_mock.load(std::memory_order_acquire) && !sent_verify) {
            if (auto dg = ctrl_udp->Receive()) {
                if (dg->data.size() >= 52 && (dg->data[4] & 0x0Fu) == 2u) {
                    const std::uint16_t cli_peer =
                        static_cast<std::uint16_t>((static_cast<std::uint16_t>(dg->data[8]) << 8) | dg->data[9]);
                    const std::uint32_t conn_id =
                        (static_cast<std::uint32_t>(dg->data[44]) << 24) |
                        (static_cast<std::uint32_t>(dg->data[45]) << 16) |
                        (static_cast<std::uint32_t>(dg->data[46]) << 8) |
                        static_cast<std::uint32_t>(dg->data[47]);
                    std::vector<std::uint8_t> vc(48, 0);
                    const std::uint16_t hdr = static_cast<std::uint16_t>(0x8000u | (cli_peer & 0x0FFFu));
                    vc[0] = static_cast<std::uint8_t>(hdr >> 8);
                    vc[1] = static_cast<std::uint8_t>(hdr & 0xFF);
                    vc[4] = 0x83; // VERIFY_CONNECT | ACK
                    vc[5] = 0xFF;
                    vc[7] = 1; // reliable seq = 1
                    vc[8] = 0;
                    vc[9] = 1; // server_peer_id = 1
                    vc[10] = 0x05;
                    vc[11] = 0x78; // mtu = 1400
                    vc[16] = 1; // channel_count = 1
                    vc[42] = 0x80; // packet_throttle_accel
                    vc[43] = 1; // outgoing_session_id = 1
                    vc[44] = static_cast<std::uint8_t>((conn_id >> 24) & 0xFF);
                    vc[45] = static_cast<std::uint8_t>((conn_id >> 16) & 0xFF);
                    vc[46] = static_cast<std::uint8_t>((conn_id >> 8) & 0xFF);
                    vc[47] = static_cast<std::uint8_t>(conn_id & 0xFF);
                    ctrl_udp->SendTo(dg->from, vc);
                    sent_verify = true;
                }
            } else {
                den::pal::SleepMs(5);
            }
        }
    });

    HostProfile host;
    host.id = "pc-lost-conn";
    host.name = "LostPC";
    host.address = "127.0.0.1";
    host.http_port = 47989;
    host.https_port = 47984;
    host.paired = true;

    std::atomic<int> cancel_calls{0};
    PairingTransport mock_t;
    mock_t.http_get = [&](const std::string& url, int) {
        den::pal::HttpResponse r;
        if (url.find("/serverinfo") != std::string::npos) {
            r.status = 200;
            r.body = "<root status_code=\"200\"><hostname>LostPC</hostname>"
                     "<uniqueid>uid-lost</uniqueid><HttpsPort>47984</HttpsPort>"
                     "<PairStatus>1</PairStatus></root>";
        }
        return r;
    };
    mock_t.mtls_get = [&](const den::pal::artemis::MutualTlsRequest& req) {
        den::pal::artemis::MutualTlsResponse r;
        r.status = 200;
        if (req.url.find("/launch?") != std::string::npos) {
            r.body = "<root status_code=\"200\"><gamesession>1</gamesession>"
                     "<sessionUrl0>rtsp://127.0.0.1:" +
                     std::to_string(rtsp_port) + "</sessionUrl0></root>";
        } else if (req.url.find("/cancel?") != std::string::npos) {
            cancel_calls.fetch_add(1, std::memory_order_acq_rel);
            r.body = "<root status_code=\"200\"><cancel>1</cancel></root>";
        } else {
            r.status = 404;
        }
        return r;
    };

    StreamSessionConfig cfg;
    cfg.host = host;
    cfg.app_id = 1001;
    cfg.app_title = "Desktop";
    cfg.streaming_dir = tmp_dir;
    cfg.client_caps = Handheld120HzHdrCaps();
    cfg.keepalive_timeout_seconds = 0.4;
    cfg.custom_transport = &mock_t;

    StreamSession session;
    session.Start(cfg);
    const double deadline = den::pal::NowSeconds() + 6.0;
    StreamStats final_stats;
    while (den::pal::NowSeconds() < deadline) {
        final_stats = session.Stats();
        if (final_stats.state == StreamState::Failed) {
            break;
        }
        den::pal::SleepMs(15);
    }
    REQUIRE(final_stats.state == StreamState::Failed);
    CHECK(final_stats.error.find("lost") != std::string::npos);

    const double t_stop = den::pal::NowSeconds();
    session.Stop();
    CHECK((den::pal::NowSeconds() - t_stop) < 1.0);
    CHECK(cancel_calls.load(std::memory_order_acquire) == 0);

    stop_mock.store(true, std::memory_order_release);
    if (rtsp_thread.joinable()) rtsp_thread.join();
    if (ctrl_thread.joinable()) ctrl_thread.join();
    std::filesystem::remove_all(tmp_dir);
}

TEST_CASE("denwave: lossless 4:4:4 round-trip, temporal skip, motion pan, intra-refresh, corrupt rejection, and SDP") {
    auto make_scene = [](int w, int h, int shift_x, int shift_y, bool bgra) {
        std::vector<std::uint8_t> img(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4u, 255u);
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                const int sx = x + shift_x;
                const int sy = y + shift_y;
                std::uint8_t r = static_cast<std::uint8_t>((sx * 3 + sy) & 0xFF);
                std::uint8_t g = static_cast<std::uint8_t>((sx + sy * 2 + 40) & 0xFF);
                std::uint8_t b = static_cast<std::uint8_t>(((sx ^ sy) + 90) & 0xFF);
                // Crisp 1px red-on-black HUD/text grid to verify full 4:4:4 chroma retention.
                if (x >= 16 && x < 112 && y >= 16 && y < 48) {
                    const bool stroke = ((x % 6) == 0) || ((y % 6) == 0);
                    r = stroke ? 255u : 12u;
                    g = stroke ? 24u : 12u;
                    b = stroke ? 24u : 18u;
                }
                const std::size_t off = (static_cast<std::size_t>(y) * static_cast<std::size_t>(w) +
                                         static_cast<std::size_t>(x)) * 4u;
                if (bgra) {
                    img[off + 0] = b;
                    img[off + 1] = g;
                    img[off + 2] = r;
                    img[off + 3] = 255u;
                } else {
                    img[off + 0] = r;
                    img[off + 1] = g;
                    img[off + 2] = b;
                    img[off + 3] = 255u;
                }
            }
        }
        return img;
    };

    auto psnr_rgb = [](const std::vector<std::uint8_t>& ref_rgba, const std::vector<std::uint8_t>& dec_rgba) {
        double mse = 0.0;
        const std::size_t px = ref_rgba.size() / 4u;
        for (std::size_t i = 0; i < px; ++i) {
            for (int c = 0; c < 3; ++c) {
                const double d = static_cast<double>(ref_rgba[i * 4u + c]) -
                                 static_cast<double>(dec_rgba[i * 4u + c]);
                mse += d * d;
            }
        }
        mse /= static_cast<double>(px * 3u);
        return mse <= 1e-9 ? 99.0 : (10.0 * std::log10((255.0 * 255.0) / mse));
    };

    // 1. Exact lossless 4:4:4 round-trip (fixed_q = 0) for both RGBA and BGRA input.
    {
        const int w = 256;
        const int h = 144;
        const auto ref_rgba = make_scene(w, h, 0, 0, false);
        const auto ref_bgra = make_scene(w, h, 0, 0, true);

        DenWaveEncoder enc;
        DenWaveConfig cfg;
        cfg.width = w;
        cfg.height = h;
        cfg.fps = 60;
        cfg.fixed_q = 0;
        cfg.threads = 2;
        REQUIRE(enc.Init(cfg));

        DenWaveDecoder dec;
        REQUIRE(dec.Init(w, h, 2));

        std::vector<std::uint8_t> bs;
        DenWaveFrameStats st{};
        REQUIRE(enc.EncodeFrame(ref_bgra.data(), w * 4, DenWavePixelOrder::Bgra, true, bs, &st));
        CHECK(st.is_keyframe);
        CHECK(IsDenWaveKeyframe(bs));

        int dw = 0, dh = 0;
        bool is_kf = false;
        std::vector<std::uint8_t> out_rgba;
        REQUIRE(dec.DecodeFrame(bs, dw, dh, out_rgba, &is_kf));
        CHECK(dw == w);
        CHECK(dh == h);
        CHECK(is_kf);
        REQUIRE(out_rgba.size() == ref_rgba.size());

        int max_err = 0;
        for (std::size_t i = 0; i < ref_rgba.size(); ++i) {
            max_err = std::max(max_err, std::abs(static_cast<int>(ref_rgba[i]) - static_cast<int>(out_rgba[i])));
        }
        CHECK(max_err == 0);
    }

    // 2. Lossy temporal skip, diamond motion compensation on pan, cyclic intra-refresh, and rate control.
    {
        const int w = 320;
        const int h = 192;
        DenWaveEncoder enc;
        DenWaveConfig cfg;
        cfg.width = w;
        cfg.height = h;
        cfg.fps = 60;
        cfg.target_bitrate_kbps = 25000;
        cfg.intra_refresh_period = 10;
        cfg.threads = 2;
        REQUIRE(enc.Init(cfg));

        DenWaveDecoder dec;
        REQUIRE(dec.Init(w, h, 2));

        const auto f0 = make_scene(w, h, 0, 0, false);
        std::vector<std::uint8_t> bs0, bs1, bs2;
        DenWaveFrameStats st0{}, st1{}, st2{};
        int dw = 0, dh = 0;
        std::vector<std::uint8_t> dec0, dec1, dec2;

        REQUIRE(enc.EncodeFrame(f0.data(), w * 4, DenWavePixelOrder::Rgba, true, bs0, &st0));
        REQUIRE(dec.DecodeFrame(bs0, dw, dh, dec0));
        CHECK(psnr_rgb(f0, dec0) > 36.0);

        // Identical frame: nearly all tiles skipped (only intra-refresh column refreshes).
        REQUIRE(enc.EncodeFrame(f0.data(), w * 4, DenWavePixelOrder::Rgba, false, bs1, &st1));
        CHECK_FALSE(st1.is_keyframe);
        CHECK(st1.tiles_skipped > (st1.tiles_total * 8) / 10);
        CHECK(bs1.size() < bs0.size() / 4u);
        REQUIRE(dec.DecodeFrame(bs1, dw, dh, dec1));
        CHECK(psnr_rgb(f0, dec1) > 36.0);

        // 4px diagonal pan: motion compensation engages and keeps PSNR crisp.
        const auto f2 = make_scene(w, h, 4, 2, false);
        enc.SetTargetBitrateKbps(35000);
        REQUIRE(enc.EncodeFrame(f2.data(), w * 4, DenWavePixelOrder::Rgba, false, bs2, &st2));
        CHECK(st2.tiles_inter_mv > 0);
        REQUIRE(dec.DecodeFrame(bs2, dw, dh, dec2));
        CHECK(psnr_rgb(f2, dec2) > 35.0);

        // Corrupt / truncated bitstreams are rejected cleanly without crashing.
        CHECK_FALSE(IsDenWaveKeyframe({}));
        std::vector<std::uint8_t> bad_magic = bs0;
        bad_magic[0] = 'X';
        CHECK_FALSE(dec.DecodeFrame(bad_magic, dw, dh, dec2));
        std::vector<std::uint8_t> trunc(bs0.begin(), bs0.begin() + 12);
        CHECK_FALSE(dec.DecodeFrame(trunc, dw, dh, dec2));
    }

    // 3. 1080p multi-threaded smoke test.
    {
        const int w = 1920;
        const int h = 1080;
        std::vector<std::uint8_t> hd(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4u, 255u);
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                const std::size_t off = (static_cast<std::size_t>(y) * static_cast<std::size_t>(w) +
                                         static_cast<std::size_t>(x)) * 4u;
                hd[off + 0] = static_cast<std::uint8_t>((x >> 3) & 0xFF);
                hd[off + 1] = static_cast<std::uint8_t>((y >> 2) & 0xFF);
                hd[off + 2] = static_cast<std::uint8_t>(((x + y) >> 4) & 0xFF);
            }
        }
        DenWaveEncoder enc;
        DenWaveConfig cfg;
        cfg.width = w;
        cfg.height = h;
        cfg.fps = 120;
        cfg.target_bitrate_kbps = 80000;
        REQUIRE(enc.Init(cfg));
        DenWaveDecoder dec;
        REQUIRE(dec.Init(w, h));

        std::vector<std::uint8_t> bs;
        REQUIRE(enc.EncodeFrame(hd.data(), w * 4, DenWavePixelOrder::Rgba, true, bs));
        CHECK(bs.size() < 320u * 1024u);
        int dw = 0, dh = 0;
        std::vector<std::uint8_t> out;
        REQUIRE(dec.DecodeFrame(bs, dw, dh, out));
        CHECK(dw == w);
        CHECK(dh == h);
        CHECK(psnr_rgb(hd, out) > 36.0);
    }

    // 4. SDP signals bitStreamFormat:3 and chromaSamplingType:1 for DenWave.
    ResolvedStreamProfile dw_prof;
    dw_prof.width = 1920;
    dw_prof.height = 1080;
    dw_prof.fps = 120;
    dw_prof.codec = Codec::DenWave;
    dw_prof.bitrate_kbps = 80000;
    const std::string sdp = BuildArtemisSdp(dw_prof, "192.168.1.99");
    CHECK(sdp.find("x-nv-vqos[0].bitStreamFormat:3") != std::string::npos);
    CHECK(sdp.find("x-nv-video[0].encoderCscMode:3") != std::string::npos);
    CHECK(sdp.find("x-ss-video[0].chromaSamplingType:1") != std::string::npos);
    CHECK(ParseCodec("denwave") == Codec::DenWave);
    CHECK(ToString(Codec::DenWave) == "denwave");
}

TEST_CASE("denwave wifi scaling: auto-scales transport resolution by link tier and parses 540p/480p and upscaler modes") {
    const ClientCapabilities caps = Handheld120HzHdrCaps();

    // Upscaler mode round-trip.
    CHECK(ParseUpscalerMode("auto") == UpscalerMode::Auto);
    CHECK(ParseUpscalerMode("off") == UpscalerMode::Off);
    CHECK(ParseUpscalerMode("fsr1_sharp") == UpscalerMode::Fsr1Sharp);
    CHECK(ParseUpscalerMode("fsr1_smooth") == UpscalerMode::Fsr1Smooth);
    CHECK(ParseUpscalerMode("neural") == UpscalerMode::Neural);
    CHECK(ToString(UpscalerMode::Fsr1Sharp) == "fsr1_sharp");
    CHECK(ToString(UpscalerMode::Neural) == "neural");

    // DenWave on Fast Wi-Fi (auto resolution) automatically drops transport to 720p (2.25x fewer pixels) for FSR 1 upscaling.
    StreamSettings dw_auto;
    dw_auto.codec = Codec::DenWave;
    dw_auto.upscaler = UpscalerMode::Auto;

    const ResolvedStreamProfile dw_lan =
        SelectOptimalProfile(MakeMetrics(1.5, 0.3, 0.0, 220.0, true), caps, dw_auto);
    CHECK(dw_lan.codec == Codec::DenWave);
    CHECK(dw_lan.width == 1920);
    CHECK(dw_lan.height == 1080);

    const ResolvedStreamProfile dw_wifi =
        SelectOptimalProfile(MakeMetrics(6.5, 1.8, 0.1, 80.0, true), caps, dw_auto);
    CHECK(dw_wifi.tier == NetworkTier::GoodWifi);
    CHECK(dw_wifi.codec == Codec::DenWave);
    CHECK(dw_wifi.width == 1280);
    CHECK(dw_wifi.height == 720);
    CHECK(dw_wifi.fps == 120);
    CHECK(dw_wifi.bitrate_kbps <= 60000);

    const ResolvedStreamProfile dw_wan =
        SelectOptimalProfile(MakeMetrics(35.0, 6.0, 1.0, 20.0, false), caps, dw_auto);
    CHECK(dw_wan.width == 960);
    CHECK(dw_wan.height == 540);

    const ResolvedStreamProfile dw_constrained =
        SelectOptimalProfile(MakeMetrics(95.0, 20.0, 4.0, 8.0, false), caps, dw_auto);
    CHECK(dw_constrained.width == 854);
    CHECK(dw_constrained.height == 480);

    // Manual 540p and 480p picks with Neural CNN upscaler are preserved.
    StreamSettings manual_540 = dw_auto;
    manual_540.resolution = "540p";
    manual_540.upscaler = UpscalerMode::Neural;
    const ResolvedStreamProfile p540 =
        SelectOptimalProfile(MakeMetrics(6.5, 1.5, 0.0, 90.0, true), caps, manual_540);
    CHECK(p540.width == 960);
    CHECK(p540.height == 540);
    CHECK(p540.upscaler == UpscalerMode::Neural);

    StreamSettings manual_480 = dw_auto;
    manual_480.resolution = "480p";
    manual_480.upscaler = UpscalerMode::Fsr1Smooth;
    const ResolvedStreamProfile p480 =
        SelectOptimalProfile(MakeMetrics(6.5, 1.5, 0.0, 90.0, true), caps, manual_480);
    CHECK(p480.width == 854);
    CHECK(p480.height == 480);
    CHECK(p480.upscaler == UpscalerMode::Fsr1Smooth);
}

TEST_CASE("stun: RFC 5389 binding request/response codec and loopback probe") {
    using namespace den;
    const StunTransactionId txn = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
    const auto req = BuildStunBindingRequest(txn);
    CHECK(IsStunPacket(req));

    const std::uint32_t pub_ip = (203u << 24) | (0u << 16) | (113u << 8) | 42u;
    const auto xor_resp = BuildStunBindingResponse(txn, pub_ip, 51234, true);
    CHECK(IsStunPacket(xor_resp));
    StunMappedAddress mapped{};
    REQUIRE(ParseStunBindingResponse(xor_resp, &txn, mapped));
    CHECK(mapped.ip == pub_ip);
    CHECK(mapped.port == 51234);
    CHECK(mapped.ip_string == "203.0.113.42");

    // Wrong transaction ID must be rejected.
    StunTransactionId wrong_txn = txn;
    wrong_txn[0] ^= 0xFFu;
    CHECK_FALSE(ParseStunBindingResponse(xor_resp, &wrong_txn, mapped));

    // Classic MAPPED-ADDRESS fallback also decodes cleanly.
    const auto plain_resp = BuildStunBindingResponse(txn, pub_ip, 49152, false);
    StunMappedAddress plain_mapped{};
    REQUIRE(ParseStunBindingResponse(plain_resp, &txn, plain_mapped));
    CHECK(plain_mapped.ip == pub_ip);
    CHECK(plain_mapped.port == 49152);

    // End-to-end loopback probe with 2 mock STUN servers reporting different ports -> symmetric NAT detected.
    pal::net::SetLoopbackOnly(true);
    auto s1_res = pal::net::OpenUdp(0, false);
    auto s2_res = pal::net::OpenUdp(0, false);
    auto cli_res = pal::net::OpenUdp(0, false);
    REQUIRE(s1_res.ok());
    REQUIRE(s2_res.ok());
    REQUIRE(cli_res.ok());
    auto s1 = s1_res.take();
    auto s2 = s2_res.take();
    auto cli = cli_res.take();

    std::atomic<bool> stop_srv{false};
    std::thread srv_thread([&] {
        while (!stop_srv.load(std::memory_order_acquire)) {
            if (auto dg = s1->Receive(); dg && IsStunPacket(dg->data) && dg->data.size() >= 20) {
                StunTransactionId rtxn{};
                std::memcpy(rtxn.data(), dg->data.data() + 8, rtxn.size());
                const auto reply = BuildStunBindingResponse(rtxn, pub_ip, 40001, true);
                s1->SendTo(dg->from, reply);
            }
            if (auto dg = s2->Receive(); dg && IsStunPacket(dg->data) && dg->data.size() >= 20) {
                StunTransactionId rtxn{};
                std::memcpy(rtxn.data(), dg->data.data() + 8, rtxn.size());
                const auto reply = BuildStunBindingResponse(rtxn, pub_ip, 40002, true);
                s2->SendTo(dg->from, reply);
            }
            pal::SleepMs(2);
        }
    });

    const std::array<pal::net::Address, 2> servers = {
        pal::net::Address::Loopback(s1->Port()),
        pal::net::Address::Loopback(s2->Port()),
    };
    const StunProbeResult probe = ProbeStunOnUdpSocket(*cli, 800, servers);
    stop_srv.store(true, std::memory_order_release);
    srv_thread.join();

    REQUIRE(probe.ok);
    CHECK(probe.mapped.ip_string == "203.0.113.42");
    CHECK(probe.mapped.port == 40001);
    CHECK(probe.symmetric_nat);
}

TEST_CASE("gdrive rendezvous: serialization, freshness, token refresh, and Drive publish/list/knock") {
    using namespace den;
    // 1. Record serialization and freshness.
    WanHostRecord rec;
    rec.unique_id = "host-ABC-123";
    rec.host_name = "DENA-PC";
    rec.wan_ip = "198.51.100.10";
    rec.wan_port = 47995;
    rec.wan_port_upnp = 47995;
    rec.lan_ip = "192.168.68.56";
    rec.http_port = 47989;
    rec.https_port = 47984;
    rec.rtsp_port = 48010;
    rec.virtual_display = true;
    rec.wan_token = GenerateWanPunchToken();
    rec.nat_type = "cone";
    rec.updated_unix = 1797500000;

    CHECK(rec.wan_token.size() == 32);
    CHECK(ConstantTimeTokenEquals(rec.wan_token, rec.wan_token));
    CHECK_FALSE(ConstantTimeTokenEquals(rec.wan_token, "00000000000000000000000000000000"));

    const auto parsed_rec = ParseWanHostRecord(SerializeWanHostRecord(rec));
    REQUIRE(parsed_rec.has_value());
    CHECK(parsed_rec->unique_id == rec.unique_id);
    CHECK(parsed_rec->wan_ip == rec.wan_ip);
    CHECK(parsed_rec->wan_port == rec.wan_port);
    CHECK(parsed_rec->wan_token == rec.wan_token);
    CHECK(IsWanHostFresh(*parsed_rec, 1797500100, 240));
    CHECK_FALSE(IsWanHostFresh(*parsed_rec, 1797500400, 240));

    const auto ts = ParseRfc3339UnixSeconds("2026-12-21T16:00:00.000Z");
    REQUIRE(ts.has_value());
    CHECK(*ts == 1797868800);

    // 2. Mock Drive API end-to-end: OAuth refresh, 401 retry, PublishHost (create + PATCH),
    // ListOnlineHosts, WriteKnock, and PollKnocksForHost modifiedTime skip optimization.
    class MemorySecrets final : public pal::Secrets {
    public:
        std::optional<std::string> Get(const std::string& key) override {
            const auto it = map.find(key);
            return it != map.end() ? std::optional<std::string>(it->second) : std::nullopt;
        }
        Status Set(const std::string& key, const std::string& value) override {
            map[key] = value;
            return {};
        }
        void Remove(const std::string& key) override {
            map.erase(key);
        }
        std::map<std::string, std::string> map;
    };

    const std::filesystem::path tmp_dir =
        std::filesystem::temp_directory_path() / "emuden_gdrive_rendezvous_test";
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
    std::filesystem::create_directories(tmp_dir / "plugins" / "emuden.sync.gdrive" / "1.0.8", ec);
    std::filesystem::create_directories(tmp_dir / "plugin-data" / "emuden.sync.gdrive", ec);
    REQUIRE(WriteFileAtomic(
        tmp_dir / "plugins" / "emuden.sync.gdrive" / "1.0.8" / "oauth_client.json",
        "{\"client_id\":\"12345.apps.googleusercontent.com\",\"client_secret\":\"test-secret\"}"));
    REQUIRE(WriteFileAtomic(
        tmp_dir / "plugin-data" / "emuden.sync.gdrive" / "storage.json",
        "{\"root_id\":\"folder_root\"}"));

    MemorySecrets secrets;
    REQUIRE(secrets.Set("plugin/emuden.sync.gdrive/google.refresh_token", "\"1//fake-refresh-token\"").ok);

    struct MockFile {
        std::string id;
        std::string name;
        std::string parent;
        std::string mime;
        std::string content;
        std::string mtime;
    };
    std::map<std::string, MockFile> drive_files;
    drive_files["folder_root"] = {"folder_root", "EmuDEN", "root", "application/vnd.google-apps.folder", "", "2026-12-21T16:00:00.000Z"};
    int next_id = 1;
    int token_calls = 0;
    int media_downloads = 0;
    int patch_calls = 0;
    bool inject_401_once = true;
    std::string valid_token = "tok_0";

    auto mock_http = [&](const pal::HttpRequest& r) -> pal::HttpResponse {
        pal::HttpResponse resp;
        if (r.url == "https://oauth2.googleapis.com/token") {
            ++token_calls;
            valid_token = "tok_" + std::to_string(token_calls);
            resp.status = 200;
            resp.body = "{\"access_token\":\"" + valid_token + "\",\"expires_in\":3600}";
            return resp;
        }
        std::string auth_hdr;
        for (const auto& [k, v] : r.headers) {
            if (ToLower(k) == "authorization") {
                auth_hdr = v;
            }
        }
        if (inject_401_once) {
            inject_401_once = false;
            resp.status = 401;
            return resp;
        }
        if (auth_hdr != "Bearer " + valid_token) {
            resp.status = 401;
            return resp;
        }

        // GET root metadata check
        if (r.method == "GET" && r.url.find("/files/folder_root?fields=") != std::string::npos) {
            resp.status = 200;
            resp.body = "{\"id\":\"folder_root\",\"trashed\":false}";
            return resp;
        }
        // Create folder
        if (r.method == "POST" && r.url.find("/drive/v3/files?fields=id") != std::string::npos) {
            const auto parsed = ParseJson(r.body);
            const std::string id = "f_" + std::to_string(next_id++);
            std::string parent = "root";
            if (const JsonValue* p = parsed ? parsed->Find("parents") : nullptr; p && !p->items.empty()) {
                parent = p->items.front().string;
            }
            drive_files[id] = {id, parsed->String("name"), parent, parsed->String("mimeType"), "", "2026-12-21T16:00:00.000Z"};
            resp.status = 200;
            resp.body = "{\"id\":\"" + id + "\"}";
            return resp;
        }
        // Multipart upload create
        if (r.method == "POST" && r.url.find("uploadType=multipart") != std::string::npos) {
            const std::size_t first_json = r.body.find("{");
            const std::size_t first_end = r.body.find("\r\n--", first_json);
            const std::string meta_str = r.body.substr(first_json, first_end - first_json);
            const std::size_t second_hdr = r.body.find("\r\n\r\n", first_end);
            const std::size_t second_end = r.body.find("\r\n--", second_hdr + 4);
            const std::string content = r.body.substr(second_hdr + 4, second_end - (second_hdr + 4));
            const auto meta = ParseJson(meta_str);
            const std::string id = "f_" + std::to_string(next_id++);
            std::string parent;
            if (const JsonValue* p = meta ? meta->Find("parents") : nullptr; p && !p->items.empty()) {
                parent = p->items.front().string;
            }
            drive_files[id] = {id, meta->String("name"), parent, "application/json", content, "2026-12-21T16:00:00.000Z"};
            resp.status = 200;
            resp.body = "{\"id\":\"" + id + "\"}";
            return resp;
        }
        // PATCH update
        if (r.method == "PATCH" && r.url.find("uploadType=media") != std::string::npos) {
            ++patch_calls;
            const std::size_t p1 = r.url.find("/files/") + 7;
            const std::size_t p2 = r.url.find("?", p1);
            const std::string id = r.url.substr(p1, p2 - p1);
            auto it = drive_files.find(id);
            if (it == drive_files.end()) {
                resp.status = 404;
                return resp;
            }
            it->second.content = r.body;
            it->second.mtime = "2026-12-21T16:00:05.000Z";
            resp.status = 200;
            resp.body = "{\"id\":\"" + id + "\"}";
            return resp;
        }
        // GET file media download
        if (r.method == "GET" && r.url.find("alt=media") != std::string::npos) {
            ++media_downloads;
            const std::size_t p1 = r.url.find("/files/") + 7;
            const std::size_t p2 = r.url.find("?", p1);
            const std::string id = r.url.substr(p1, p2 - p1);
            auto it = drive_files.find(id);
            if (it == drive_files.end()) {
                resp.status = 404;
                return resp;
            }
            resp.status = 200;
            resp.body = it->second.content;
            return resp;
        }
        // GET files list search
        if (r.method == "GET" && r.url.find("/drive/v3/files?q=") != std::string::npos) {
            JsonValue arr = JsonArray();
            const bool want_folder = r.url.find("mimeType%20%3D%20%27application") != std::string::npos;
            const bool want_host = r.url.find("host_") != std::string::npos;
            const bool want_knock = r.url.find("knock_") != std::string::npos;
            for (const auto& [id, f] : drive_files) {
                if (id == "folder_root") {
                    continue;
                }
                const bool is_folder = f.mime == "application/vnd.google-apps.folder";
                if (want_folder && !is_folder) continue;
                if (!want_folder && is_folder) continue;
                if (want_host && !f.name.starts_with("host_")) continue;
                if (want_knock && !f.name.starts_with("knock_")) continue;
                arr.items.push_back(JsonObject({
                    {"id", JsonString(f.id)},
                    {"name", JsonString(f.name)},
                    {"modifiedTime", JsonString(f.mtime)},
                }));
            }
            resp.status = 200;
            resp.body = WriteJson(JsonObject({{"files", std::move(arr)}}));
            return resp;
        }
        resp.status = 404;
        return resp;
    };

    GoogleDriveRendezvousConfig cfg;
    cfg.data_dir = tmp_dir;
    cfg.secrets = &secrets;
    cfg.http = mock_http;
    cfg.now_unix = [] { return std::int64_t{1797868810}; };

    GoogleDriveRendezvousClient drive(cfg);
    REQUIRE(drive.IsAvailable());

    rec.updated_unix = 1797868800;
    const auto pub1 = drive.PublishHost(rec);
    REQUIRE(pub1.ok());
    CHECK(token_calls == 2); // initial refresh + 401 retry refresh

    // Second publish updates the same file via PATCH rather than creating a duplicate.
    rec.wan_port = 47999;
    const auto pub2 = drive.PublishHost(rec);
    REQUIRE(pub2.ok());
    CHECK(pub2.value() == pub1.value());
    CHECK(patch_calls == 1);

    const auto listed = drive.ListOnlineHosts(240);
    REQUIRE(listed.ok());
    REQUIRE(listed.value().size() == 1);
    CHECK(listed.value()[0].wan_port == 47999);
    CHECK(listed.value()[0].wan_token == rec.wan_token);

    WanClientKnock knock;
    knock.target_host_uid = rec.unique_id;
    knock.client_id = "odin-3-portal";
    knock.client_name = "Odin 3 Portal";
    knock.wan_ip = "198.51.100.77";
    knock.wan_port = 55000;
    knock.wan_token = rec.wan_token;
    knock.updated_unix = 1797868805;
    REQUIRE(drive.WriteKnock(knock).ok());

    const int dl_before = media_downloads;
    const auto knocks1 = drive.PollKnocksForHost(rec.unique_id, 45);
    REQUIRE(knocks1.ok());
    REQUIRE(knocks1.value().size() == 1);
    CHECK(knocks1.value()[0].wan_ip == "198.51.100.77");
    CHECK(knocks1.value()[0].wan_port == 55000);
    CHECK(media_downloads == dl_before + 1);

    // Polling again with unchanged modifiedTime skips downloading the knock file completely!
    const auto knocks2 = drive.PollKnocksForHost(rec.unique_id, 45);
    REQUIRE(knocks2.ok());
    CHECK(knocks2.value().empty());
    CHECK(media_downloads == dl_before + 1);

    std::filesystem::remove_all(tmp_dir, ec);
}

TEST_CASE("rtsp punch endpoint: parses X-EmuDEN-Host-IP and X-EmuDEN-Host-Port with fallback") {
    RtspResponse resp;
    resp.status_code = 200;
    resp.headers["x-emuden-host-ip"] = "203.0.113.88";
    resp.headers["x-emuden-host-port"] = "61234";

    std::string ip;
    std::uint16_t port = 0;
    ParseRtspPunchEndpoint(resp, "192.168.1.10", 47998, ip, port);
    CHECK(ip == "203.0.113.88");
    CHECK(port == 61234);

    RtspResponse empty_resp;
    empty_resp.status_code = 200;
    ParseRtspPunchEndpoint(empty_resp, "192.168.1.10", 47998, ip, port);
    CHECK(ip == "192.168.1.10");
    CHECK(port == 47998);
}

TEST_CASE("stream session live controls: bitrate override, frame pacing, and Alt+F4 wire encoding") {
    StreamSession sess;
    sess.SetFramePacingMode(FramePacingMode::Balanced);
    CHECK(sess.Stats().frame_pacing == FramePacingMode::Balanced);
    sess.SetFramePacingMode(FramePacingMode::Smooth);
    CHECK(sess.Stats().frame_pacing == FramePacingMode::Smooth);

    sess.SetBitrateOverrideKbps(25000);
    CHECK(sess.Stats().bitrate_kbps == 25000);
    sess.SetBitrateOverrideKbps(500);
    CHECK(sess.Stats().bitrate_kbps == 2000);
    sess.SetBitrateOverrideKbps(300000);
    CHECK(sess.Stats().bitrate_kbps == 150000);

    // Safe to call before or after Start.
    sess.SendAltF4();

    CHECK_FALSE(sess.Suspended());
    sess.SetSuspended(true);
    CHECK(sess.Suspended());
    sess.SetSuspended(false);
    CHECK_FALSE(sess.Suspended());

    const auto alt_down = EncodeKeyboardPacket(0xA4u, true, 0x04u);
    REQUIRE(alt_down.size() == 14);
    CHECK(alt_down[4] == 0x03);
    CHECK(alt_down[9] == 0xA4);
    CHECK(alt_down[10] == 0x00);
    CHECK(alt_down[11] == 0x04);

    const auto f4_up = EncodeKeyboardPacket(0x73u, false, 0x04u);
    REQUIRE(f4_up.size() == 14);
    CHECK(f4_up[4] == 0x04);
    CHECK(f4_up[9] == 0x73);
    CHECK(f4_up[10] == 0x00);
    CHECK(f4_up[11] == 0x04);
}

TEST_CASE("udp wait readable: times out when empty and wakes on loopback datagram") {
    den::pal::net::SetLoopbackOnly(true);
    auto rx_res = den::pal::net::OpenUdp(0, false);
    auto tx_res = den::pal::net::OpenUdp(0, false);
    REQUIRE(rx_res.ok());
    REQUIRE(tx_res.ok());
    auto rx = rx_res.take();
    auto tx = tx_res.take();

    CHECK_FALSE(rx->WaitReadable(10));

    const std::array<std::uint8_t, 4> payload = {1, 2, 3, 4};
    REQUIRE(tx->SendTo(den::pal::net::Address::Loopback(rx->Port()), payload));
    CHECK(rx->WaitReadable(100));
    auto dg = rx->Receive();
    REQUIRE(dg.has_value());
    CHECK(dg->data.size() == payload.size());
}

TEST_CASE("DecoderStallWatchdog recovers from zero-output stalls via flush then decoder recreate") {
    DecoderStallWatchdog wd;
    wd.Reset(10.0);

    // Normal decoding never triggers recovery.
    for (int i = 0; i < 60; ++i) {
        const double t = 10.0 + i * 0.016;
        wd.OnFrameSubmitted(t);
        CHECK(wd.CheckStall(t) == DecoderRecoveryAction::None);
        wd.OnFrameDecoded(t + 0.005);
    }

    // 20+ frames submitted over >= 1.0s without any decoded output triggers flush + IDR.
    double t = 20.0;
    wd.Reset(t);
    for (int i = 0; i < 19; ++i) {
        wd.OnFrameSubmitted(t + i * 0.06);
        CHECK(wd.CheckStall(t + i * 0.06) == DecoderRecoveryAction::None);
    }
    wd.OnFrameSubmitted(t + 1.2);
    CHECK(wd.CheckStall(t + 1.2) == DecoderRecoveryAction::FlushAndRequestIdr);

    // Throttled during the 1.5s cooldown window.
    for (int i = 0; i < 25; ++i) {
        wd.OnFrameSubmitted(t + 1.3 + i * 0.02);
    }
    CHECK(wd.CheckStall(t + 2.0) == DecoderRecoveryAction::None);

    // 2nd stall after cooldown flushes again.
    CHECK(wd.CheckStall(t + 2.8) == DecoderRecoveryAction::FlushAndRequestIdr);

    // 3rd consecutive stall without output recreates the decoder.
    for (int i = 0; i < 22; ++i) {
        wd.OnFrameSubmitted(t + 3.0 + i * 0.05);
    }
    CHECK(wd.CheckStall(t + 4.4) == DecoderRecoveryAction::RecreateDecoderAndRequestIdr);

    // Decoding a frame resets consecutive recovery count back to 0.
    wd.OnFrameDecoded(t + 4.6);
    for (int i = 0; i < 22; ++i) {
        wd.OnFrameSubmitted(t + 4.7 + i * 0.05);
    }
    CHECK(wd.CheckStall(t + 5.8) == DecoderRecoveryAction::FlushAndRequestIdr);
}
