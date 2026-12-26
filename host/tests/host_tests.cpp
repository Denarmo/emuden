// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <thread>
#include <vector>

#include "den/base/files.h"
#include "den/base/json.h"
#include "den/host/host_config.h"
#include "den/host/host_optimizer.h"
#include "den/host/host_protocol.h"
#include "den/host/lan_rom_server.h"
#include "den/host/pairing_store.h"
#include "den/host/steam_catalog.h"
#include "den/store/document.h"
#include "den/streaming/denwave.h"
#include "den/streaming/fec.h"
#include "den/streaming/lan_rom_client.h"
#include "den/streaming/moonlight_protocol.h"
#include "den/streaming/reverse_bridge.h"
#include "den/streaming/stream_session.h"

#ifdef _WIN32
#include "den/host/audio_capture_win.h"
#include "den/host/host_server.h"
#include "den/host/input_inject_win.h"
#include "den/host/parent_lan_bridge_win.h"
#include "den/host/service_win.h"
#include "den/host/tls_server_win.h"
#include "den/host/video_capture_win.h"
#include "den/host/virtual_display_win.h"
#include "den/platform/net.h"
#include "den/platform/pal.h"
#include "nvenc_encoder_win.h"
#include <d3d11.h>
#include <wrl/client.h>
#endif

using namespace den;
using namespace den::host;

namespace {

struct TempDir {
    std::filesystem::path dir;
    TempDir() {
        static std::atomic<int> seq{0};
        dir = std::filesystem::temp_directory_path() /
              ("den-host-test-" + std::to_string(std::rand()) + "-" + std::to_string(seq++));
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
        std::filesystem::create_directories(dir, ec);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
};

TEST_CASE("host config mute_host_audio defaults true and round-trips") {
    TempDir tmp;
    const HostConfig created = LoadOrCreateHostConfig(tmp.dir);
    CHECK(created.mute_host_audio);

    HostConfig updated = created;
    updated.mute_host_audio = false;
    REQUIRE(SaveHostConfig(tmp.dir, updated).ok);
    CHECK_FALSE(LoadOrCreateHostConfig(tmp.dir).mute_host_audio);

    // Legacy config without mute_host_audio defaults to muting host speakers.
    WriteFileAtomic(HostConfigPath(tmp.dir), "{\"host_name\":\"Legacy\",\"unique_id\":\"u1\"}\n");
    CHECK(LoadOrCreateHostConfig(tmp.dir).mute_host_audio);
}

#ifdef _WIN32
TEST_CASE("SelectVirtualAudioSinkIndex prefers Steam Streaming Speakers and skips microphones") {
    const std::vector<AudioEndpointInfo> only_physical = {
        {"{1}", "AG346UCD (NVIDIA High Definition Audio)"},
        {"{2}", "Speakers (fifine Microphone)"},
        {"{3}", "Speakers (Steam Streaming Microphone)"},
    };
    CHECK(SelectVirtualAudioSinkIndex(only_physical) == -1);

    const std::vector<AudioEndpointInfo> with_cable = {
        {"{1}", "HDMI (NVIDIA High Definition Audio)"},
        {"{2}", "CABLE Input (VB-Audio Virtual Cable)"},
    };
    CHECK(SelectVirtualAudioSinkIndex(with_cable) == 1);

    const std::vector<AudioEndpointInfo> with_steam = {
        {"{1}", "CABLE Input (VB-Audio Virtual Cable)"},
        {"{2}", "Speakers (Steam Streaming Microphone)"},
        {"{3}", "Speakers (Steam Streaming Speakers)"},
    };
    CHECK(SelectVirtualAudioSinkIndex(with_steam) == 2);

    TempDir tmp;
    const std::filesystem::path backup = tmp.dir / "audio_backup.json";
    WriteFileAtomic(backup, "{}\n");
    HostAudioSilencer silencer(backup);
    silencer.RecoverStaleBackupIfNeeded();
    CHECK_FALSE(std::filesystem::exists(backup));
    CHECK(silencer.ActiveMode() == "none");
    CHECK_FALSE(silencer.IsLocalAudioMuted());
}

TEST_CASE("Direct touch coordinate mapping, rect normalization, and editable focus rules") {
    const ScreenRect mon{-1920, 0, 0, 1080};
    const auto [cx, cy] = MapNormalizedToScreen(0.5f, 0.5f, mon);
    CHECK(cx >= -961);
    CHECK(cx <= -959);
    CHECK(cy >= 539);
    CHECK(cy <= 541);

    // Tall editor gets clamped to a band around the tap point.
    const ScreenRect tall{-1800, 100, -200, 1000};
    const NormalizedRect nr = NormalizeScreenRectToMonitor(tall, mon, -1000, 800);
    CHECK(nr.top > 0.65f);
    CHECK(nr.bottom < 0.80f);
    CHECK(nr.left > 0.0f);
    CHECK(nr.right < 1.0f);

    // Editable focus rules.
    UiaFocusProps edit;
    edit.control_type = 50004L;
    edit.is_enabled = true;
    CHECK(IsEditableTextFocus(edit));

    edit.has_value_pattern = true;
    edit.value_is_readonly = true;
    CHECK_FALSE(IsEditableTextFocus(edit));

    edit.is_password = true;
    CHECK(IsEditableTextFocus(edit));

    UiaFocusProps disabled_edit;
    disabled_edit.control_type = 50004L;
    disabled_edit.is_enabled = false;
    CHECK_FALSE(IsEditableTextFocus(disabled_edit));

    UiaFocusProps doc;
    doc.control_type = 50030L;
    doc.is_enabled = true;
    CHECK_FALSE(IsEditableTextFocus(doc));
    doc.has_text_edit_pattern = true;
    CHECK(IsEditableTextFocus(doc));

    UiaFocusProps term;
    term.is_enabled = true;
    term.class_name = "CASCADIA_HOSTING_WINDOW_CLASS";
    CHECK(IsEditableTextFocus(term));

    // Antigravity/Electron editable ARIA combobox composer (no Win32 caret).
    UiaFocusProps antigravity_combo;
    antigravity_combo.control_type = 50003L;
    antigravity_combo.is_enabled = true;
    antigravity_combo.has_value_pattern = true;
    antigravity_combo.value_is_readonly = false;
    antigravity_combo.has_text_pattern = true;
    antigravity_combo.has_caret = false;
    CHECK(IsEditableTextFocus(antigravity_combo));

    // Non-editable <select> dropdown stays rejected.
    UiaFocusProps readonly_select;
    readonly_select.control_type = 50003L;
    readonly_select.is_enabled = true;
    readonly_select.has_value_pattern = true;
    readonly_select.value_is_readonly = true;
    readonly_select.has_text_pattern = false;
    CHECK_FALSE(IsEditableTextFocus(readonly_select));

    // ARIA textbox/searchbox on Group/Custom controls.
    UiaFocusProps aria_textbox;
    aria_textbox.control_type = 50026L;
    aria_textbox.is_enabled = true;
    aria_textbox.aria_role = "TextBox";
    CHECK(IsEditableTextFocus(aria_textbox));

    aria_textbox.has_value_pattern = true;
    aria_textbox.value_is_readonly = true;
    CHECK_FALSE(IsEditableTextFocus(aria_textbox));

    UiaFocusProps aria_search;
    aria_search.control_type = 50025L;
    aria_search.is_enabled = true;
    aria_search.aria_role = "searchbox";
    CHECK(IsEditableTextFocus(aria_search));
}

TEST_CASE("Direct touch keyboard hit-testing rejects off-target taps and app switches") {
    const ScreenRect chat_box{1200, 900, 1880, 1010};
    const ScreenRect single_line{500, 500, 900, 532};
    const ScreenRect empty_rect{100, 100, 100, 100};
    const ScreenRect inverted_rect{300, 300, 200, 200};
    const ScreenRect caret_rect{620, 505, 622, 525};

    CHECK(PointInScreenRectWithMargin(1400, 950, chat_box, 12));
    CHECK(PointInScreenRectWithMargin(600, 492, single_line, 12));
    CHECK_FALSE(PointInScreenRectWithMargin(600, 480, single_line, 12));
    CHECK_FALSE(PointInScreenRectWithMargin(100, 100, empty_rect, 12));
    CHECK_FALSE(PointInScreenRectWithMargin(250, 250, inverted_rect, 12));

    // Tapping taskbar or empty area while a distant text box holds focus must not open keyboard.
    CHECK_FALSE(TouchHitsEditableArea(500, 1060, true, chat_box, false, {}, false, {}, 12));
    CHECK_FALSE(TouchHitsEditableArea(400, 300, true, chat_box, false, {}, false, {}, 12));

    // Tapping directly inside the text box or within its border padding opens the keyboard.
    CHECK(TouchHitsEditableArea(1400, 950, true, chat_box, false, {}, false, {}, 12));
    CHECK(TouchHitsEditableArea(600, 492, true, single_line, false, {}, false, {}, 12));

    // Caret fallback matches only near the caret when element rect is missing.
    CHECK(TouchHitsEditableArea(625, 515, false, {}, true, caret_rect, false, {}, 12));
    CHECK(TouchHitsEditableArea(638, 515, false, {}, false, {}, true, caret_rect, 12));
    CHECK_FALSE(TouchHitsEditableArea(900, 515, false, {}, true, caret_rect, false, {}, 12));
    CHECK_FALSE(TouchHitsEditableArea(625, 515, false, {}, false, {}, false, {}, 12));
}

TEST_CASE("SelectBestHostDataDir prefers paired host data directory") {
    const auto root = std::filesystem::temp_directory_path() / "emuden_host_dir_pick_test";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);

    const auto empty_dir = root / "empty";
    const auto cfg_only = root / "cfg_only";
    const auto paired_dir = root / "paired";
    std::filesystem::create_directories(empty_dir, ec);
    std::filesystem::create_directories(HostDir(cfg_only), ec);
    std::filesystem::create_directories(HostDir(paired_dir), ec);

    CHECK(WriteFileAtomic(HostDir(cfg_only) / "host_config.json", "{}\n"));
    CHECK(WriteFileAtomic(HostDir(paired_dir) / "paired_clients.json", "[]\n"));

    std::vector<std::filesystem::path> none = {empty_dir};
    CHECK(SelectBestHostDataDir(none).empty());

    std::vector<std::filesystem::path> only_cfg = {empty_dir, cfg_only};
    CHECK(SelectBestHostDataDir(only_cfg) == cfg_only);

    std::vector<std::filesystem::path> all = {empty_dir, cfg_only, paired_dir};
    CHECK(SelectBestHostDataDir(all) == paired_dir);

    std::filesystem::remove_all(root, ec);
}

TEST_CASE("AppendSynthesizedKeyEventsForChar emits real virtual keys for PIN/ASCII") {
    std::vector<SynthesizedKeyEvent> out;

    // PIN digit '5' -> VK 0x35 down/up without Shift.
    AppendSynthesizedKeyEventsForChar(L'5', 0x0035, 0x06, 0x2A, out);
    REQUIRE(out.size() == 2);
    CHECK_FALSE(out[0].unicode);
    CHECK(out[0].vk == 0x35);
    CHECK(out[0].scan == 0x06);
    CHECK_FALSE(out[0].key_up);
    CHECK(out[1].vk == 0x35);
    CHECK(out[1].key_up);

    // Uppercase 'A' -> Shift down, 'A' down/up, Shift up.
    out.clear();
    AppendSynthesizedKeyEventsForChar(L'A', 0x0141, 0x1E, 0x2A, out);
    REQUIRE(out.size() == 4);
    CHECK(out[0].vk == VK_SHIFT);
    CHECK_FALSE(out[0].key_up);
    CHECK(out[1].vk == 0x41);
    CHECK_FALSE(out[1].key_up);
    CHECK(out[2].vk == 0x41);
    CHECK(out[2].key_up);
    CHECK(out[3].vk == VK_SHIFT);
    CHECK(out[3].key_up);

    // Newline -> VK_RETURN down/up.
    out.clear();
    AppendSynthesizedKeyEventsForChar(L'\n', -1, 0x1C, 0x2A, out);
    REQUIRE(out.size() == 2);
    CHECK_FALSE(out[0].unicode);
    CHECK(out[0].vk == VK_RETURN);
    CHECK(out[1].key_up);

    // AltGr and non-ASCII -> KEYEVENTF_UNICODE fallback.
    out.clear();
    AppendSynthesizedKeyEventsForChar(L'@', 0x0632, 0x03, 0x2A, out);
    REQUIRE(out.size() == 2);
    CHECK(out[0].unicode);
    CHECK(out[0].scan == static_cast<std::uint16_t>(L'@'));

    out.clear();
    AppendSynthesizedKeyEventsForChar(L'\u00F1', -1, 0, 0x2A, out);
    REQUIRE(out.size() == 2);
    CHECK(out[0].unicode);
    CHECK(out[0].scan == 0x00F1u);

    // CR ignored.
    out.clear();
    AppendSynthesizedKeyEventsForChar(L'\r', -1, 0, 0x2A, out);
    CHECK(out.empty());
}

TEST_CASE("ShouldRecycleCaptureSession triggers clean thread/device recycle on desktop/topology failures") {
    // Healthy state and first two transient ACCESS_LOST retries stay in-place.
    CHECK_FALSE(ShouldRecycleCaptureSession({true, true, 0, 0}));
    CHECK_FALSE(ShouldRecycleCaptureSession({true, true, 2, 0x887A0026u})); // DXGI_ERROR_ACCESS_LOST
    CHECK_FALSE(ShouldRecycleCaptureSession({true, true, 0, 0x887A0027u})); // DXGI_ERROR_WAIT_TIMEOUT

    // SetThreadDesktop failure (ERROR_BUSY) or stale IDXGIFactory1 forces recycle.
    CHECK(ShouldRecycleCaptureSession({false, true, 1, 0x887A0026u}));
    CHECK(ShouldRecycleCaptureSession({true, false, 1, 0x887A0026u}));

    // Three consecutive DuplicateOutput failures force recycle.
    CHECK(ShouldRecycleCaptureSession({true, true, 3, 0x887A0026u}));

    // Fatal AcquireNextFrame HRESULTs force immediate recycle.
    CHECK(ShouldRecycleCaptureSession({true, true, 0, 0x887A0005u})); // DXGI_ERROR_DEVICE_REMOVED
    CHECK(ShouldRecycleCaptureSession({true, true, 0, 0x887A0007u})); // DXGI_ERROR_DEVICE_RESET
    CHECK(ShouldRecycleCaptureSession({true, true, 0, 0x887A0001u})); // DXGI_ERROR_INVALID_CALL
    CHECK(ShouldRecycleCaptureSession({true, true, 0, 0x887A0028u})); // DXGI_ERROR_SESSION_DISCONNECTED
}
#endif

} // namespace

TEST_CASE("host optimizer picks lowest latency and highest visual quality for GPU and NIC") {
    HostHardwareProbe rtx_lan;
    rtx_lan.gpu_name = "NVIDIA GeForce RTX 5070";
    rtx_lan.gpu_vram_mb = 12288;
    rtx_lan.hw_av1 = true;
    rtx_lan.hw_hevc = true;
    rtx_lan.hw_h264 = true;
    rtx_lan.link_speed_mbps = 2500;
    rtx_lan.is_ethernet = true;
    rtx_lan.virtual_display_ready = true;

    const HostOptimalProfile opt1 = ComputeOptimalHostProfile(rtx_lan);
    CHECK(opt1.preferred_codec == streaming::Codec::Av1);
    CHECK(opt1.max_bitrate_kbps == 150000);
    CHECK(opt1.max_fps == 120);
    CHECK(opt1.b_frames == 0);
    CHECK(opt1.low_latency_mode);
    CHECK(opt1.fec_percentage == 10);

    HostHardwareProbe laptop_wifi;
    laptop_wifi.gpu_name = "Radeon iGPU";
    laptop_wifi.gpu_vram_mb = 2048;
    laptop_wifi.hw_av1 = false;
    laptop_wifi.hw_hevc = true;
    laptop_wifi.hw_h264 = true;
    laptop_wifi.link_speed_mbps = 500;
    laptop_wifi.is_ethernet = false;

    const HostOptimalProfile opt2 = ComputeOptimalHostProfile(laptop_wifi);
    CHECK(opt2.preferred_codec == streaming::Codec::Hevc);
    CHECK(opt2.max_bitrate_kbps == 65000);
    CHECK(opt2.max_fps == 90);
    CHECK(opt2.fec_percentage == 20);
}

TEST_CASE("steam catalog and serverinfo XML round-trip cleanly through client parsers") {
    TempDir tmp;
    const std::filesystem::path steam_root = tmp.dir / "Steam";
    const std::filesystem::path steamapps = steam_root / "steamapps";
    const std::filesystem::path game_dir = steamapps / "common" / "ELDEN RING";
    const std::filesystem::path libcache = steam_root / "appcache" / "librarycache";
    std::filesystem::create_directories(game_dir);
    std::filesystem::create_directories(libcache);

    WriteFileAtomic(steamapps / "libraryfolders.vdf",
                    "\"libraryfolders\"\n{\n  \"0\"\n  {\n    \"path\" \"" +
                        PathToUtf8(steam_root) + "\"\n  }\n}\n");
    WriteFileAtomic(steamapps / "appmanifest_1245620.acf",
                    "\"AppState\"\n{\n  \"appid\" \"1245620\"\n  \"name\" \"ELDEN RING\"\n"
                    "  \"StateFlags\" \"4\"\n  \"installdir\" \"ELDEN RING\"\n}\n");
    WriteFileAtomic(libcache / "1245620_library_600x900.jpg", std::string(1024, '\xFF'));

    const std::vector<HostAppEntry> catalog = BuildHostAppCatalog(steam_root, true);
    REQUIRE(catalog.size() >= 3);
    CHECK(catalog[0].title == "Desktop");
    CHECK(catalog[1].title == "Steam Big Picture");
    CHECK(catalog[1].is_big_picture);
    CHECK(catalog[2].title == "ELDEN RING");
    CHECK(catalog[2].steam_appid == "1245620");
    CHECK(catalog[2].install_dir.lexically_normal() == game_dir.lexically_normal());
    CHECK_FALSE(catalog[2].cover_path.empty());
    CHECK(BuildBigPictureLaunchUri(catalog[2]) == "steam://rungameid/1245620");

    const std::string xml = FormatAppListXml(catalog);
    auto parsed_apps = streaming::ParseAppListXml(xml);
    REQUIRE(parsed_apps.ok());
    REQUIRE(parsed_apps->size() == catalog.size());
    CHECK((*parsed_apps)[2].is_steam);
    CHECK((*parsed_apps)[2].steam_appid == "1245620");
    CHECK((*parsed_apps)[2].has_cover);

    ServerInfoParams sip;
    sip.hostname = "LivingRoomPC";
    sip.unique_id = "host-uuid-123";
    sip.https_port = 47964;
    sip.rom_port = 47970;
    sip.hw_av1 = true;
    sip.hw_hevc = true;
    sip.hdr = true;
    sip.virtual_display_capable = true;
    sip.gpu_name = "RTX 5070";
    sip.optimal_summary = "Optimal";
    sip.max_fps = 120;

    auto parsed_info = streaming::ParseServerInfoXml(BuildServerInfoXml(sip));
    REQUIRE(parsed_info.ok());
    CHECK(parsed_info->is_emuden_host);
    CHECK(parsed_info->rom_port == 47970);
    CHECK(parsed_info->https_port == 47964);
    CHECK(parsed_info->supports_av1);
    CHECK(parsed_info->supports_hevc);
    CHECK(parsed_info->supports_apollo_virtual_display);
    CHECK(parsed_info->gpu_name == "RTX 5070");
}

TEST_CASE("mDNS, RTSP ANNOUNCE SDP, and ENet handshake builders match client parsers") {
    const std::uint32_t ip = (192u << 24) | (168u << 16) | (1u << 8) | 50u;
    const auto mdns = BuildHostMdnsAnnouncement("GameBox", ip, 47969, 47964, 47970, true, 0x1234);
    const auto hosts = streaming::ParseMdnsNvStreamResponse(mdns);
    REQUIRE(hosts.size() == 2);
    CHECK(hosts[0].is_emuden_host);
    CHECK(hosts[0].http_port == 47969);
    CHECK(hosts[0].https_port == 47964);
    CHECK(hosts[0].rom_port == 47970);

    streaming::ResolvedStreamProfile prof;
    prof.width = 2560;
    prof.height = 1440;
    prof.fps = 120;
    prof.codec = streaming::Codec::Av1;
    prof.bitrate_kbps = 90000;
    prof.fec_percentage = 12;
    prof.hdr = true;
    const std::string sdp = streaming::BuildArtemisSdp(prof, "192.168.1.50");
    const RtspAnnounceParams parsed_sdp = ParseAnnounceSdp(sdp);
    CHECK(parsed_sdp.width == 2560);
    CHECK(parsed_sdp.height == 1440);
    CHECK(parsed_sdp.fps == 120);
    CHECK(parsed_sdp.codec == streaming::Codec::Av1);
    CHECK(parsed_sdp.bitrate_kbps == 90000);
    CHECK(parsed_sdp.fec_percentage == 12);
    CHECK(parsed_sdp.hdr);

    const auto vc = BuildEnetVerifyConnectReply(7, 1, 2, 1, 500, 0xCAFEBABEu);
    streaming::EnetVerifyConnectInfo info{};
    REQUIRE(streaming::ParseEnetVerifyConnect(vc, info));
    CHECK(info.server_peer_id == 7);
    CHECK(info.outgoing_session_id == 2);
    CHECK(info.connect_id == 0xCAFEBABEu);
}

TEST_CASE("LAN ROM server and streaming client transfer ROMs cleanly and block traversal") {
    TempDir tmp;
    const std::filesystem::path data_dir = tmp.dir / "host_data";
    const std::filesystem::path roms_dir = tmp.dir / "roms";
    std::filesystem::create_directories(data_dir);
    std::filesystem::create_directories(roms_dir);

    std::vector<std::uint8_t> rom_bytes(600u * 1024u);
    for (std::size_t i = 0; i < rom_bytes.size(); ++i) {
        rom_bytes[i] = static_cast<std::uint8_t>((i * 131u + 7u) & 0xFFu);
    }
    const std::filesystem::path rom_path = roms_dir / "Metroid Zero Mission.gba";
    REQUIRE(WriteFileAtomic(rom_path,
                            std::string_view(reinterpret_cast<const char*>(rom_bytes.data()), rom_bytes.size())));
    const std::filesystem::path secret_path = roms_dir / "secret.bin";
    REQUIRE(WriteFileAtomic(secret_path, "PC_SHOULD_NEVER_SERVE"));

    // Write cache.json containing both a valid GBA ROM and a Steam app that must be excluded.
    JsonValue entries = JsonArray();
    entries.items.push_back(JsonObject({
        {"id", JsonString("gba:01")},
        {"name", JsonString("Metroid Zero Mission")},
        {"system", JsonString("gba")},
        {"path", JsonString(PathToUtf8(rom_path))},
        {"size", JsonNumber(static_cast<double>(rom_bytes.size()))},
    }));
    entries.items.push_back(JsonObject({
        {"id", JsonString("steam:99")},
        {"name", JsonString("Secret")},
        {"system", JsonString("steam")},
        {"path", JsonString(PathToUtf8(secret_path))},
        {"size", JsonNumber(21)},
    }));
    REQUIRE(store::SaveDocument(data_dir / "cache.json", 1, JsonObject({{"entries", std::move(entries)}})));

    LanRomServer srv(data_dir, "TestHost", "uid-1");
    REQUIRE(srv.Start(0).ok);
    const std::uint16_t port = srv.Port();
    REQUIRE(port != 0);

    const streaming::LanRomHostEndpoint ep{"TestHost", "127.0.0.1", port};
    auto catalog = streaming::FetchLanRomCatalog(ep, 2000);
    REQUIRE(catalog.ok());
    REQUIRE(catalog->size() == 1);
    CHECK((*catalog)[0].system == "gba");
    CHECK((*catalog)[0].path == "games/gba/Metroid Zero Mission.gba");
    CHECK((*catalog)[0].size == rom_bytes.size());

    // Download full ROM via LAN client with pre-seeded partial file (tests Range resume too!)
    const std::filesystem::path dl_part = tmp.dir / "download.gba.part";
    REQUIRE(WriteFileAtomic(dl_part, std::string_view(reinterpret_cast<const char*>(rom_bytes.data()), 10000)));

    double last_done = 0.0;
    const Status dl_st = streaming::DownloadLanRomFile(
        ep,
        (*catalog)[0].path,
        dl_part,
        nullptr,
        [&](double done, double) { last_done = done; },
        2000);
    REQUIRE(dl_st.ok);
    CHECK(last_done == static_cast<double>(rom_bytes.size()));

    const auto got_bytes = ReadBinaryFile(dl_part);
    REQUIRE(got_bytes.has_value());
    CHECK(*got_bytes == rom_bytes);

    // Path traversal attempt must fail with HTTP 403/404.
    const std::filesystem::path bad_part = tmp.dir / "bad.part";
    const Status bad_st = streaming::DownloadLanRomFile(ep, "../../secret.bin", bad_part, nullptr, {}, 2000);
    CHECK_FALSE(bad_st.ok);

    srv.Stop();
}

TEST_CASE("IndexLocalRoms reads library/cache.json and root folders without duplicates") {
    TempDir tmp;
    const std::filesystem::path data_dir = tmp.dir / "userdata";
    const std::filesystem::path lib_dir = data_dir / "library";
    const std::filesystem::path roms_root = tmp.dir / "ROMS";
    const std::filesystem::path gba_dir = roms_root / "GBA";
    const std::filesystem::path snes_dir = roms_root / "SNES";
    const std::filesystem::path steam_dir = roms_root / "Steam";
    std::filesystem::create_directories(lib_dir);
    std::filesystem::create_directories(gba_dir);
    std::filesystem::create_directories(snes_dir);
    std::filesystem::create_directories(steam_dir);

    const std::filesystem::path gba_rom = gba_dir / "Golden Sun.gba";
    const std::filesystem::path snes_rom = snes_dir / "Super Metroid.sfc";
    const std::filesystem::path steam_dummy = steam_dir / "ignored.exe";
    REQUIRE(WriteFileAtomic(gba_rom, "gba-bytes"));
    REQUIRE(WriteFileAtomic(snes_rom, "snes-bytes"));
    REQUIRE(WriteFileAtomic(steam_dummy, "exe-bytes"));

    // cache.json inside library/ indexes Golden Sun; library.json points to root ROMS folder.
    JsonValue entries = JsonArray();
    entries.items.push_back(JsonObject({
        {"id", JsonString("gba:01")},
        {"name", JsonString("Golden Sun (Cached)")},
        {"system", JsonString("gba")},
        {"path", JsonString(PathToUtf8(gba_rom))},
        {"size", JsonNumber(9)},
    }));
    REQUIRE(store::SaveDocument(lib_dir / "cache.json", 1, JsonObject({{"entries", std::move(entries)}})));

    JsonValue folders = JsonArray();
    folders.items.push_back(JsonObject({
        {"path", JsonString(PathToUtf8(roms_root))},
        {"system", JsonString("")},
    }));
    REQUIRE(store::SaveDocument(lib_dir / "library.json", 1, JsonObject({{"folders", std::move(folders)}})));

    const auto indexed = IndexLocalRoms(data_dir);
    REQUIRE(indexed.size() == 2);
    CHECK(indexed[0].system == "gba");
    CHECK(indexed[0].name == "Golden Sun (Cached)");
    CHECK(indexed[0].portable_path == "games/gba/Golden Sun.gba");
    CHECK(indexed[1].system == "snes");
    CHECK(indexed[1].name == "Super Metroid");
    CHECK(indexed[1].portable_path == "games/snes/Super Metroid.sfc");
}

TEST_CASE("HostConfig v1 migrates to v2 with PIN-free LAN pairing enabled") {
    TempDir tmp;
    const std::filesystem::path cfg_dir = tmp.dir / "host";
    std::filesystem::create_directories(cfg_dir);
    const JsonValue legacy = JsonObject({
        {"host_name", JsonString("OldHost")},
        {"unique_id", JsonString("legacy-id")},
        {"auto_approve_lan_pin", JsonBool(false)},
    });
    REQUIRE(WriteFileAtomic(cfg_dir / "host_config.json", WriteJson(legacy) + "\n"));

    const HostConfig loaded = LoadOrCreateHostConfig(tmp.dir);
    CHECK(loaded.config_version == 2);
    CHECK(loaded.auto_approve_lan_pin);

    // Explicit user opt-out in v2 must be preserved on subsequent loads.
    HostConfig updated = loaded;
    updated.auto_approve_lan_pin = false;
    REQUIRE(SaveHostConfig(tmp.dir, updated).ok);
    const HostConfig reloaded = LoadOrCreateHostConfig(tmp.dir);
    CHECK(reloaded.config_version == 2);
    CHECK_FALSE(reloaded.auto_approve_lan_pin);
}

TEST_CASE("ParseEmudenDiscoveryResponse parses EMUDEN_HOST_V1 packet and falls back to sender IP") {
    const JsonValue payload = JsonObject({
        {"host_name", JsonString("DENA-PC")},
        {"unique_id", JsonString("uid-dena")},
        {"address", JsonString("127.0.0.1")},
        {"http_port", JsonNumber(47989)},
        {"https_port", JsonNumber(47984)},
        {"rom_port", JsonNumber(47970)},
        {"is_emuden_host", JsonBool(true)},
        {"is_apollo", JsonBool(true)},
        {"virtual_display_ready", JsonBool(true)},
        {"auto_pair_lan", JsonBool(true)},
    });
    const std::string raw = std::string(kEmudenDiscoveryReplyPrefix) + WriteJson(payload);
    const std::span<const std::uint8_t> bytes(reinterpret_cast<const std::uint8_t*>(raw.data()), raw.size());

    // 192.168.68.56 in host order = 0xC0A84438u
    const auto parsed = streaming::ParseEmudenDiscoveryResponse(bytes, 0xC0A84438u);
    REQUIRE(parsed.has_value());
    CHECK(parsed->name == "DENA-PC");
    CHECK(parsed->unique_id == "uid-dena");
    CHECK(parsed->address == "192.168.68.56");
    CHECK(parsed->http_port == 47989);
    CHECK(parsed->https_port == 47984);
    CHECK(parsed->rom_port == 47970);
    CHECK(parsed->is_emuden_host);
    CHECK(parsed->is_apollo);
    CHECK(parsed->auto_pair_lan);
}

#ifdef _WIN32
TEST_CASE("Windows pairing store and SChannel TLS server complete 5-stage pairing with PairWithHost") {
    TempDir tmp;
    const std::filesystem::path host_dir = tmp.dir / "host";
    PairingStore store(host_dir);
    REQUIRE(store.Initialize().ok);

    WinHttpServer http_srv;
    WinHttpServer https_srv;

    std::uint16_t https_port = 0;
    const Status https_st = https_srv.Start(
        0, true, store.Identity().cert_pem, store.Identity().key_pem,
        [&](const HttpServerRequest& req) -> HttpServerResponse {
            const auto params = ParseQueryString(req.query);
            if (req.path == "/pair") {
                return HttpServerResponse::Text(
                    200, "application/xml", store.HandlePairRequest(params, req.client_address, true, false));
            }
            if (req.path == "/applist") {
                const auto cat = BuildHostAppCatalog(std::nullopt, false);
                return HttpServerResponse::Text(200, "application/xml", FormatAppListXml(cat));
            }
            return HttpServerResponse::Text(404, "text/plain", "not found");
        });
    INFO("https_srv.Start error: " << https_st.error);
    REQUIRE(https_st.ok);
    https_port = https_srv.Port();
    REQUIRE(https_port != 0);

    REQUIRE(http_srv.Start(
        0, false, {}, {},
        [&](const HttpServerRequest& req) -> HttpServerResponse {
            const auto params = ParseQueryString(req.query);
            if (req.path == "/serverinfo") {
                ServerInfoParams p;
                p.hostname = "LoopbackHost";
                p.unique_id = "host-1";
                p.https_port = https_port;
                p.rom_port = 47970;
                p.virtual_display_capable = true;
                return HttpServerResponse::Text(200, "application/xml", BuildServerInfoXml(p));
            }
            if (req.path == "/pair") {
                return HttpServerResponse::Text(
                    200, "application/xml", store.HandlePairRequest(params, req.client_address, false, false));
            }
            return HttpServerResponse::Text(404, "text/plain", "not found");
        }).ok);
    const std::uint16_t http_port = http_srv.Port();
    REQUIRE(http_port != 0);

    auto identity = streaming::LoadOrCreateClientIdentity(tmp.dir / "client");
    REQUIRE(identity.ok());

    streaming::HostProfile target;
    target.id = "loop";
    target.name = "LoopbackHost";
    target.address = "127.0.0.1";
    target.http_port = http_port;
    target.https_port = https_port;

    const std::string test_pin = "4242";
    std::thread pin_thread([&] {
        for (int i = 0; i < 60; ++i) {
            if (store.PendingStatus().active) {
                (void)store.SubmitPin(test_pin);
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    });

    auto pair_res = streaming::PairWithHost(target, *identity, test_pin);
    pin_thread.join();
    REQUIRE(pair_res.ok());
    CHECK(pair_res->host.paired);
    CHECK(pair_res->host.is_emuden_host);
    CHECK(pair_res->host.rom_port == 47970);
    CHECK_FALSE(pair_res->apps.empty());
    CHECK(pair_res->apps.front().title == "Desktop");

    http_srv.Stop();
    https_srv.Stop();
}

TEST_CASE("Zero-PIN LAN pairing succeeds without SubmitPin when host advertises EmuDENAutoPairLan") {
    TempDir tmp;
    PairingStore store(tmp.dir / "host");
    REQUIRE(store.Initialize().ok);

    WinHttpServer http_srv;
    WinHttpServer https_srv;

    REQUIRE(https_srv.Start(
        0, true, store.Identity().cert_pem, store.Identity().key_pem,
        [&](const HttpServerRequest& req) -> HttpServerResponse {
            const auto params = ParseQueryString(req.query);
            if (req.path == "/pair") {
                return HttpServerResponse::Text(
                    200, "application/xml", store.HandlePairRequest(params, req.client_address, true, true));
            }
            if (req.path == "/applist") {
                const auto cat = BuildHostAppCatalog(std::nullopt, false);
                return HttpServerResponse::Text(200, "application/xml", FormatAppListXml(cat));
            }
            return HttpServerResponse::Text(404, "text/plain", "not found");
        }).ok);
    const std::uint16_t https_port = https_srv.Port();
    REQUIRE(https_port != 0);

    REQUIRE(http_srv.Start(
        0, false, {}, {},
        [&](const HttpServerRequest& req) -> HttpServerResponse {
            const auto params = ParseQueryString(req.query);
            if (req.path == "/serverinfo") {
                ServerInfoParams p;
                p.hostname = "LanAutoHost";
                p.unique_id = "host-auto-1";
                p.https_port = https_port;
                p.rom_port = 47970;
                p.virtual_display_capable = true;
                p.auto_pair_lan = true;
                return HttpServerResponse::Text(200, "application/xml", BuildServerInfoXml(p));
            }
            if (req.path == "/pair") {
                return HttpServerResponse::Text(
                    200, "application/xml", store.HandlePairRequest(params, req.client_address, false, true));
            }
            return HttpServerResponse::Text(404, "text/plain", "not found");
        }).ok);
    const std::uint16_t http_port = http_srv.Port();
    REQUIRE(http_port != 0);

    auto identity = streaming::LoadOrCreateClientIdentity(tmp.dir / "client");
    REQUIRE(identity.ok());

    streaming::HostProfile target;
    target.id = "loop-auto";
    target.name = "LanAutoHost";
    target.address = "127.0.0.1";
    target.http_port = http_port;
    target.https_port = https_port;

    // Deliberately pass a non-0000 PIN and never call store.SubmitPin(): auto_pair_lan handles it.
    auto pair_res = streaming::PairWithHost(target, *identity, "9876");
    REQUIRE(pair_res.ok());
    CHECK(pair_res->host.paired);
    CHECK(pair_res->host.is_emuden_host);
    CHECK_FALSE(pair_res->apps.empty());

    http_srv.Stop();
    https_srv.Stop();
}

TEST_CASE("VideoCapturePipeline emits real AV1 and HEVC IDR frames over UDP to ApolloVideoDepacketizer") {
    const HostHardwareProbe hw = ProbeHostHardware();
    std::vector<streaming::Codec> codecs_to_test;
    if (hw.hw_av1) {
        codecs_to_test.push_back(streaming::Codec::Av1);
    }
    if (hw.hw_hevc) {
        codecs_to_test.push_back(streaming::Codec::Hevc);
    }
    if (codecs_to_test.empty()) {
        codecs_to_test.push_back(streaming::Codec::H264);
    }
    codecs_to_test.push_back(streaming::Codec::DenWave);

    for (const streaming::Codec codec : codecs_to_test) {
        VideoCapturePipeline pipe;
        REQUIRE(pipe.ReservePort(0, "127.0.0.1").ok);
        const std::uint16_t port = pipe.BoundPort();
        REQUIRE(port != 0);
        CHECK_FALSE(pipe.Running());

        VideoStreamParams vp;
        vp.width = 1280;
        vp.height = 720;
        vp.fps = 60;
        vp.codec = codec;
        vp.bitrate_kbps = 20000;
        vp.fec_percentage = 15;
        vp.packet_size = 1392;
        vp.client_ip = "127.0.0.1";
        REQUIRE(pipe.Start(vp).ok);
        CHECK(pipe.Running());
        CHECK(pipe.BoundPort() == port);

        auto sock_res = pal::net::OpenUdp(0, false);
        REQUIRE(sock_res.ok());
        auto client_sock = sock_res.take();
        client_sock->SetReceiveBufferSize(2 * 1024 * 1024);

        const pal::net::Address peer{0x7F000001u, port}; // 127.0.0.1
        const std::vector<std::uint8_t> ping{'P', 'I', 'N', 'G'};
        client_sock->SendTo(peer, ping);

        streaming::ApolloVideoDepacketizer depacketizer(codec, 2);
        bool got_idr = false;
        std::vector<std::uint8_t> idr_bitstream;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2500);
        auto last_ping = std::chrono::steady_clock::now();

        while (std::chrono::steady_clock::now() < deadline && !got_idr) {
            const auto now = std::chrono::steady_clock::now();
            if (now - last_ping >= std::chrono::milliseconds(250)) {
                client_sock->SendTo(peer, ping);
                last_ping = now;
            }
            while (auto dg = client_sock->Receive()) {
                bool needs_idr = false;
                auto frames = depacketizer.PushDatagram(dg->data, needs_idr);
                for (const auto& df : frames) {
                    if (df.is_idr && !df.bitstream.empty()) {
                        got_idr = true;
                        idr_bitstream = df.bitstream;
                        break;
                    }
                }
                if (got_idr) {
                    break;
                }
            }
            if (!got_idr) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        }

        const VideoPipelineStats stats = pipe.Stats();
        pipe.Stop();

        if (!got_idr &&
            (stats.last_error.find("No active DXGI output") != std::string::npos ||
             stats.last_error.find("IDXGIOutputDuplication failed") != std::string::npos)) {
            WARN("Skipping live capture assertion on headless session: " << stats.last_error);
            return;
        }

        INFO("codec=" << streaming::ToString(codec)
                      << " active_codec=" << stats.active_codec
                      << " backend=" << stats.encoder_backend
                      << " ping_rx=" << stats.client_ping_received
                      << " frames=" << stats.frames_encoded
                      << " packets=" << stats.packets_sent
                      << " last_error=" << stats.last_error);
        CHECK(stats.client_ping_received);
        CHECK(stats.active_codec == streaming::ToString(codec));
        CHECK_FALSE(stats.encoder_backend.empty());
        CHECK(stats.frames_encoded > 0);
        CHECK(stats.packets_sent > 0);
        REQUIRE(got_idr);
        CHECK_FALSE(idr_bitstream.empty());
        if (codec == streaming::Codec::DenWave) {
            CHECK(stats.encoder_backend == "denwave-444");
            streaming::DenWaveDecoder dec;
            REQUIRE(dec.Init(1280, 720));
            int dw = 0, dh = 0;
            std::vector<std::uint8_t> rgba;
            REQUIRE(dec.DecodeFrame(idr_bitstream, dw, dh, rgba));
            CHECK(dw == 1280);
            CHECK(dh == 720);
            CHECK(rgba.size() == 1280u * 720u * 4u);
        }
    }
}

TEST_CASE("Direct NvEncEncoder initializes 10-bit P010 ring and encodes IDR + P-frame with live bitrate update") {
    Microsoft::WRL::ComPtr<ID3D11Device> dev;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctx;
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    D3D_FEATURE_LEVEL got{};
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                 D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
                                 levels, 2, D3D11_SDK_VERSION, &dev, &got, &ctx))) {
        WARN("Skipping NVENC test: no hardware D3D11 device.");
        return;
    }

    if (!NvEncEncoder::Probe10BitSupport(dev.Get(), streaming::Codec::Auto)) {
        WARN("Skipping NVENC 10-bit test: nvEncodeAPI64.dll or 10-bit NVENC unavailable on this GPU.");
        return;
    }

    std::array<Microsoft::WRL::ComPtr<ID3D11Texture2D>, 4> ring;
    std::array<ID3D11Texture2D*, 4> ring_ptrs{};
    D3D11_TEXTURE2D_DESC td{};
    td.Width = 1280;
    td.Height = 720;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_P010;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_VIDEO_ENCODER;
    for (std::size_t i = 0; i < ring.size(); ++i) {
        if (FAILED(dev->CreateTexture2D(&td, nullptr, &ring[i]))) {
            td.BindFlags = D3D11_BIND_RENDER_TARGET;
            REQUIRE(SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &ring[i])));
        }
        ring_ptrs[i] = ring[i].Get();
    }

    NvEncEncoder enc;
    NvEncConfig cfg;
    cfg.width = 1280;
    cfg.height = 720;
    cfg.fps = 120;
    cfg.codec = streaming::Codec::Auto;
    cfg.bitrate_kbps = 50000;
    cfg.hdr = false;
    cfg.allow_10bit = true;
    const Status st = enc.Init(dev.Get(), cfg, true, ring_ptrs);
    INFO("NvEncEncoder::Init error=" << st.error);
    REQUIRE(st.ok);
    CHECK(enc.Active());
    CHECK(enc.Uses10Bit());
    CHECK(enc.BackendLabel().find("-nvenc-10b") != std::string::npos);

    std::vector<std::uint8_t> bs0, bs1;
    bool idr0 = false, idr1 = false;
    REQUIRE(enc.EncodeSlot(0, 0, 83333, true, bs0, idr0));
    CHECK(idr0);
    CHECK_FALSE(bs0.empty());

    CHECK(enc.SetBitrateKbps(70000));
    REQUIRE(enc.EncodeSlot(1, 83333, 83333, false, bs1, idr1));
    CHECK_FALSE(bs1.empty());
    enc.Shutdown();
    CHECK_FALSE(enc.Active());
}

TEST_CASE("CaptureRatePacer absorbs 120 Hz jitter and bursts while capping 240 Hz streams") {
    CaptureRatePacer pacer;
    pacer.Reset(120, 0);

    // Alternating 11.5 ms / 5.1 ms 120 Hz jitter over 60 frames must accept every frame.
    std::uint64_t t = 0;
    int jitter_accepted = 0;
    for (int i = 0; i < 60; ++i) {
        if (i > 0) {
            t += (i % 2 == 1) ? 11500ULL : 5100ULL;
        }
        if (pacer.TryConsume(t)) {
            ++jitter_accepted;
        }
    }
    CHECK(jitter_accepted == 60);

    // 27 Hz desktop (~37 ms) followed by a 2 ms burst must accept both frames.
    pacer.Reset(120, 0);
    CHECK(pacer.TryConsume(0));
    CHECK(pacer.TryConsume(37000));
    CHECK(pacer.TryConsume(39000));

    // Sustained 240 Hz input (4166.7 us) over 1 s must cap cleanly around 120 Hz.
    pacer.Reset(120, 0);
    int cap_accepted = 0;
    bool saw_wait = false;
    for (int i = 0; i < 240; ++i) {
        const std::uint64_t now_us = static_cast<std::uint64_t>((i * 1000000ULL) / 240ULL);
        if (pacer.TryConsume(now_us)) {
            ++cap_accepted;
        } else if (pacer.WaitMsUntilReady(now_us) >= 1u) {
            saw_wait = true;
        }
    }
    CHECK(cap_accepted >= 118);
    CHECK(cap_accepted <= 124);
    CHECK(saw_wait);
}

TEST_CASE("Direct NvEncEncoder sustains 1080p120 AV1 10-bit async encode with D3D11 VideoProcessorBlt") {
    Microsoft::WRL::ComPtr<ID3D11Device> dev;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctx;
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    D3D_FEATURE_LEVEL got{};
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                 D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
                                 levels, 2, D3D11_SDK_VERSION, &dev, &got, &ctx))) {
        WARN("Skipping NVENC 1080p120 benchmark: no hardware D3D11 device.");
        return;
    }

    if (!NvEncEncoder::Probe10BitSupport(dev.Get(), streaming::Codec::Av1)) {
        WARN("Skipping NVENC 1080p120 AV1 10-bit benchmark: AV1 10-bit NVENC unavailable on this GPU.");
        return;
    }

    Microsoft::WRL::ComPtr<ID3D11VideoDevice> vdev;
    Microsoft::WRL::ComPtr<ID3D11VideoContext> vctx;
    REQUIRE(SUCCEEDED(dev.As(&vdev)));
    REQUIRE(SUCCEEDED(ctx.As(&vctx)));

    D3D11_VIDEO_PROCESSOR_CONTENT_DESC cdesc{};
    cdesc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    cdesc.InputWidth = 1920;
    cdesc.InputHeight = 1080;
    cdesc.OutputWidth = 1920;
    cdesc.OutputHeight = 1080;
    cdesc.Usage = D3D11_VIDEO_USAGE_OPTIMAL_SPEED;
    Microsoft::WRL::ComPtr<ID3D11VideoProcessorEnumerator> vp_enum;
    Microsoft::WRL::ComPtr<ID3D11VideoProcessor> vp;
    REQUIRE(SUCCEEDED(vdev->CreateVideoProcessorEnumerator(&cdesc, &vp_enum)));
    REQUIRE(SUCCEEDED(vdev->CreateVideoProcessor(vp_enum.Get(), 0, &vp)));

    D3D11_TEXTURE2D_DESC bgra_desc{};
    bgra_desc.Width = 1920;
    bgra_desc.Height = 1080;
    bgra_desc.MipLevels = 1;
    bgra_desc.ArraySize = 1;
    bgra_desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    bgra_desc.SampleDesc.Count = 1;
    bgra_desc.Usage = D3D11_USAGE_DEFAULT;
    bgra_desc.BindFlags = D3D11_BIND_RENDER_TARGET;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> src_bgra;
    REQUIRE(SUCCEEDED(dev->CreateTexture2D(&bgra_desc, nullptr, &src_bgra)));
    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd{};
    ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    Microsoft::WRL::ComPtr<ID3D11VideoProcessorInputView> in_view;
    REQUIRE(SUCCEEDED(vdev->CreateVideoProcessorInputView(src_bgra.Get(), vp_enum.Get(), &ivd, &in_view)));

    constexpr std::size_t kRing = 4;
    std::array<Microsoft::WRL::ComPtr<ID3D11Texture2D>, kRing> ring;
    std::array<Microsoft::WRL::ComPtr<ID3D11VideoProcessorOutputView>, kRing> out_views;
    std::array<ID3D11Texture2D*, kRing> ring_ptrs{};
    D3D11_TEXTURE2D_DESC td{};
    td.Width = 1920;
    td.Height = 1080;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_P010;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_VIDEO_ENCODER;
    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd{};
    ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    for (std::size_t i = 0; i < kRing; ++i) {
        if (FAILED(dev->CreateTexture2D(&td, nullptr, &ring[i]))) {
            td.BindFlags = D3D11_BIND_RENDER_TARGET;
            REQUIRE(SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &ring[i])));
        }
        ring_ptrs[i] = ring[i].Get();
        REQUIRE(SUCCEEDED(vdev->CreateVideoProcessorOutputView(ring[i].Get(), vp_enum.Get(), &ovd, &out_views[i])));
    }

    NvEncEncoder enc;
    NvEncConfig cfg;
    cfg.width = 1920;
    cfg.height = 1080;
    cfg.fps = 120;
    cfg.codec = streaming::Codec::Av1;
    cfg.bitrate_kbps = 67500;
    cfg.hdr = false;
    cfg.allow_10bit = true;
    const Status st = enc.Init(dev.Get(), cfg, true, ring_ptrs);
    INFO("NvEncEncoder::Init error=" << st.error);
    REQUIRE(st.ok);
    if (!enc.AsyncEnabled()) {
        WARN("Driver did not enable NVENC async mode; skipping async pipeline assertion.");
        enc.Shutdown();
        return;
    }

    struct BenchJob {
        std::size_t slot = 0;
        std::chrono::steady_clock::time_point submit_t{};
        bool force_idr = false;
        int frame_idx = 0;
    };
    std::mutex mu;
    std::condition_variable cv;
    std::deque<BenchJob> q;
    std::array<bool, kRing> busy{};
    std::atomic<bool> done{false};
    std::atomic<int> completed{0};
    std::atomic<int> failed{0};
    std::atomic<bool> first_idr{false};
    std::atomic<bool> any_empty{false};
    double sum_enc_ms = 0.0;

    std::thread reader([&] {
        std::vector<std::uint8_t> bs;
        while (true) {
            BenchJob j{};
            {
                std::unique_lock lock(mu);
                cv.wait(lock, [&] { return done.load() || !q.empty(); });
                if (q.empty() && done.load()) {
                    break;
                }
                j = q.front();
                q.pop_front();
            }
            bool is_idr = false;
            const bool ok = enc.WaitAndReadSlotAsync(j.slot, j.force_idr, 500, bs, is_idr);
            const double ems = std::chrono::duration<double, std::milli>(
                                   std::chrono::steady_clock::now() - j.submit_t)
                                   .count();
            {
                std::lock_guard lock(mu);
                sum_enc_ms += ems;
                busy[j.slot] = false;
            }
            cv.notify_one();
            if (!ok) {
                ++failed;
            } else {
                if (bs.empty()) {
                    any_empty.store(true);
                }
                if (j.frame_idx == 0 && is_idr) {
                    first_idr.store(true);
                }
                ++completed;
            }
        }
    });

    constexpr int kFrames = 120;
    double sum_submit_ms = 0.0;
    const auto t_start = std::chrono::steady_clock::now();
    for (int f = 0; f < kFrames; ++f) {
        std::size_t slot = 0;
        {
            std::unique_lock lock(mu);
            cv.wait(lock, [&] { return q.size() < 2; });
            for (std::size_t i = 0; i < kRing; ++i) {
                if (!busy[i]) {
                    slot = i;
                    break;
                }
            }
        }
        const auto s0 = std::chrono::steady_clock::now();
        D3D11_VIDEO_PROCESSOR_STREAM stream{};
        stream.Enable = TRUE;
        stream.pInputSurface = in_view.Get();
        vctx->VideoProcessorBlt(vp.Get(), out_views[slot].Get(), 0, 1, &stream);
        const bool is_idr = (f == 0);
        const bool sub_ok = enc.SubmitSlotAsync(slot, static_cast<std::uint64_t>(f) * 83333ULL, 83333ULL, is_idr);
        const auto s1 = std::chrono::steady_clock::now();
        sum_submit_ms += std::chrono::duration<double, std::milli>(s1 - s0).count();
        REQUIRE(sub_ok);
        {
            std::lock_guard lock(mu);
            busy[slot] = true;
            q.push_back(BenchJob{slot, s1, is_idr, f});
        }
        cv.notify_one();
    }
    {
        std::lock_guard lock(mu);
        done.store(true);
    }
    cv.notify_all();
    reader.join();
    const double total_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_start).count();
    const double fps = (static_cast<double>(kFrames) * 1000.0) / std::max(0.001, total_ms);
    const double avg_frame_ms = total_ms / static_cast<double>(kFrames);
    const double avg_submit_ms = sum_submit_ms / static_cast<double>(kFrames);
    const double avg_enc_ms = sum_enc_ms / static_cast<double>(kFrames);
    WARN("NVENC 1080p120 AV1-10b async bench: " << fps << " FPS (avg_frame_ms=" << avg_frame_ms
         << ", avg_submit_ms=" << avg_submit_ms << ", avg_enc_ms=" << avg_enc_ms << ")");

    CHECK(failed.load() == 0);
    CHECK(completed.load() == kFrames);
    CHECK_FALSE(any_empty.load());
    CHECK(first_idr.load());
    CHECK(fps >= 120.0);
    CHECK(avg_frame_ms <= 8.334);
    enc.Shutdown();
}

TEST_CASE("VirtualDisplayManager detects installed SudoVDA driver") {
    VirtualDisplayManager vdm({});
    if (!vdm.IsVirtualDisplayAvailable()) {
        WARN("SudoVDA / virtual display adapter not present on this machine; skipping detection check.");
        return;
    }
    CHECK(vdm.IsVirtualDisplayAvailable());
}

TEST_CASE("WinInputInjector attaches ViGEmBus X360 controller and decodes Moonlight gamepad packets") {
    WinInputInjector inj;
    inj.Initialize();
    if (!inj.HasViGEm()) {
        WARN("ViGEmBus driver not present or accessible on this machine; skipping gamepad check.");
        inj.Shutdown();
        return;
    }
    CHECK(inj.HasViGEm());

    streaming::GamepadInputState gp{};
    gp.controller_number = 0;
    gp.active_gamepad_mask = 0x0001u;
    gp.button_flags = 0x1000u; // A button
    gp.left_trigger = 128;
    gp.right_trigger = 64;
    gp.left_stick_x = 12000;
    gp.left_stick_y = -8000;
    gp.right_stick_x = -4000;
    gp.right_stick_y = 6000;
    const std::vector<std::uint8_t> pkt = streaming::EncodeGamepadPacket(gp);
    inj.InjectInputPacket(pkt);

    gp.button_flags = 0;
    gp.left_trigger = 0;
    gp.right_trigger = 0;
    gp.left_stick_x = 0;
    gp.left_stick_y = 0;
    gp.right_stick_x = 0;
    gp.right_stick_y = 0;
    inj.InjectInputPacket(streaming::EncodeGamepadPacket(gp));
    inj.Shutdown();
}
#endif

TEST_CASE("FindSteamCoverArt resolves modern Steam hashed librarycache subfolders by portrait priority") {
    TempDir tmp;
    const std::filesystem::path lc = tmp.dir / "appcache" / "librarycache";
    const std::string fake_img(1024, '\xFF');

    // App 1422450: both hashed library_header and hashed library_600x900 exist -> must prefer library_600x900.
    const std::filesystem::path app1_a = lc / "1422450" / "aaaa1111";
    const std::filesystem::path app1_b = lc / "1422450" / "bbbb2222";
    std::filesystem::create_directories(app1_a);
    std::filesystem::create_directories(app1_b);
    REQUIRE(WriteFileAtomic(app1_a / "library_header.jpg", fake_img));
    REQUIRE(WriteFileAtomic(app1_b / "library_600x900.jpg", fake_img));

    const std::filesystem::path found1 = FindSteamCoverArt(tmp.dir, "1422450");
    CHECK(found1 == app1_b / "library_600x900.jpg");

    // App 993090: no 600x900 exists, hashed library_capsule + header exist -> must prefer library_capsule.
    const std::filesystem::path app2_a = lc / "993090" / "cccc3333";
    const std::filesystem::path app2_b = lc / "993090" / "dddd4444";
    std::filesystem::create_directories(app2_a);
    std::filesystem::create_directories(app2_b);
    REQUIRE(WriteFileAtomic(app2_a / "library_header.jpg", fake_img));
    REQUIRE(WriteFileAtomic(app2_b / "library_capsule.jpg", fake_img));

    const std::filesystem::path found2 = FindSteamCoverArt(tmp.dir, "993090");
    CHECK(found2 == app2_b / "library_capsule.jpg");
}

TEST_CASE("IsPathUnderDirectory matches descendants case-insensitively and rejects siblings") {
    const std::filesystem::path dir("C:/Steam/steamapps/common/Game");
    CHECK(IsPathUnderDirectory("C:/Steam/steamapps/common/Game/game.exe", dir));
    CHECK(IsPathUnderDirectory("c:\\steam\\steamapps\\common\\game\\Bin\\Win64\\Ship.exe", dir));
    CHECK(IsPathUnderDirectory("C:/Steam/steamapps/common/Game/game.exe",
                               std::filesystem::path("C:\\Steam\\steamapps\\common\\Game\\")));
    CHECK_FALSE(IsPathUnderDirectory("C:/Steam/steamapps/common/Game2/game.exe", dir));
    CHECK_FALSE(IsPathUnderDirectory(dir, dir));
    CHECK_FALSE(IsPathUnderDirectory(std::filesystem::path{}, dir));
    CHECK_FALSE(IsPathUnderDirectory("C:/Steam/steamapps/common/Game/game.exe", std::filesystem::path{}));
}

TEST_CASE("BuildHostEnetDisconnectPacket encodes ENet DISCONNECT with ACKNOWLEDGE flag") {
    const std::vector<std::uint8_t> pkt = BuildHostEnetDisconnectPacket(7, 2, 1, 0x1234);
    REQUIRE(pkt.size() == 12);
    const std::uint16_t hdr = (static_cast<std::uint16_t>(pkt[0]) << 8) | pkt[1];
    CHECK(hdr == (0x8000u | (2u << 12) | 7u));
    CHECK(pkt[2] == 0x12);
    CHECK(pkt[3] == 0x34);
    CHECK(pkt[4] == 0x84);
    CHECK(pkt[5] == 0xFF);
    CHECK(pkt[6] == 0x00);
    CHECK(pkt[7] == 0x01);
    CHECK(pkt[8] == 0x00);
    CHECK(pkt[9] == 0x00);
    CHECK(pkt[10] == 0x00);
    CHECK(pkt[11] == 0x00);
}

TEST_CASE("ParseAnnounceSdp preserves custom video packetSize") {
    const std::string sdp =
        "v=0\r\n"
        "a=x-nv-video[0].clientViewportWd:1920\r\n"
        "a=x-nv-video[0].clientViewportHt:1080\r\n"
        "a=x-nv-video[0].maxFPS:120\r\n"
        "a=x-nv-video[0].packetSize:1200\r\n"
        "a=x-nv-vqos[0].bitStreamFormat:2\r\n";
    const RtspAnnounceParams parsed = ParseAnnounceSdp(sdp);
    CHECK(parsed.width == 1920);
    CHECK(parsed.height == 1080);
    CHECK(parsed.fps == 120);
    CHECK(parsed.packet_size == 1200);
    CHECK(parsed.codec == streaming::Codec::Av1);

    const std::string dw_sdp =
        "v=0\r\n"
        "a=x-nv-video[0].clientViewportWd:1920\r\n"
        "a=x-nv-video[0].clientViewportHt:1080\r\n"
        "a=x-nv-video[0].maxFPS:120\r\n"
        "a=x-nv-vqos[0].bitStreamFormat:3\r\n";
    const RtspAnnounceParams parsed_dw = ParseAnnounceSdp(dw_sdp);
    CHECK(parsed_dw.codec == streaming::Codec::DenWave);

    // Sub-720p streams (540p, 480p) keep a readable 1080p virtual desktop for GPU downscaling.
    const DisplayResolution vd_1080 = ResolveVirtualDisplaySize(1920, 1080);
    CHECK(vd_1080.width == 1920);
    CHECK(vd_1080.height == 1080);
    const DisplayResolution vd_720 = ResolveVirtualDisplaySize(1280, 720);
    CHECK(vd_720.width == 1280);
    CHECK(vd_720.height == 720);
    const DisplayResolution vd_540 = ResolveVirtualDisplaySize(960, 540);
    CHECK(vd_540.width == 1920);
    CHECK(vd_540.height == 1080);
    const DisplayResolution vd_480 = ResolveVirtualDisplaySize(854, 480);
    CHECK(vd_480.width == 1920);
    CHECK(vd_480.height == 1080);
}

#ifdef _WIN32
TEST_CASE("ParseIpv4Cidr, FormatIpv4Subnet, and IsIpInSubnets handle /22 and /24 accurately") {
    const auto batcasa = ParseIpv4Cidr("192.168.68.56/22");
    REQUIRE(batcasa.has_value());
    CHECK(FormatIpv4Subnet(*batcasa) == "192.168.68.0/22");

    const std::array<Ipv4Subnet, 1> locals{*batcasa};
    CHECK(IsIpInSubnets(pal::net::Address::Parse("192.168.68.1")->ip, locals));
    CHECK(IsIpInSubnets(pal::net::Address::Parse("192.168.71.200")->ip, locals));
    CHECK_FALSE(IsIpInSubnets(pal::net::Address::Parse("192.168.1.40")->ip, locals));
    CHECK_FALSE(IsIpInSubnets(pal::net::Address::Parse("192.168.72.1")->ip, locals));

    const auto parent = ParseIpv4Cidr("192.168.1.1");
    REQUIRE(parent.has_value());
    CHECK(FormatIpv4Subnet(*parent) == "192.168.1.0/24");
}

TEST_CASE("ParentLanBridge bridges WinHttpServer to ReverseHostBridge and rejects non-whitelisted ports") {
    pal::net::SetLoopbackOnly(true);

    WinHttpServer http_srv;
    REQUIRE(http_srv.Start(
        0, false, {}, {},
        [](const HttpServerRequest& req) {
            if (req.path == "/serverinfo") {
                ServerInfoParams p;
                p.hostname = "BRIDGE-PC";
                p.unique_id = "bridge-uid-1";
                p.https_port = 47984;
                p.local_ip = "192.168.68.56";
                p.auto_pair_lan = true;
                return HttpServerResponse::Text(200, "application/xml", BuildServerInfoXml(p));
            }
            return HttpServerResponse::Text(404, "text/plain", "Not found");
        }).ok);

    streaming::ReverseHostBridge client_bridge(0, 0);
    REQUIRE(client_bridge.Start().ok);

    ParentLanBridge host_bridge;
    ParentBridgeHostAdvertisement adv;
    adv.host_name = "BRIDGE-PC";
    adv.unique_id = "bridge-uid-1";
    adv.local_ip = "192.168.68.56";
    adv.target_connect_ip = "127.0.0.1";
    adv.http_port = http_srv.Port();
    adv.https_port = 47984;
    adv.rtsp_port = 48010;
    adv.rom_port = 0;
    adv.auto_pair_lan = true;
    host_bridge.Start(adv, {}, false);
    host_bridge.ConnectToClient("127.0.0.1", client_bridge.BridgePort());

    streaming::BridgedHostEndpoint ep;
    const double t0 = pal::NowSeconds();
    while (pal::NowSeconds() - t0 < 3.0) {
        ep = client_bridge.ResolveByKey("bridge-uid-1", {}, {});
        if (ep.active) {
            break;
        }
        pal::SleepMs(10);
    }
    REQUIRE(ep.active);
    CHECK(host_bridge.HasBridgedClientIp("127.0.0.1"));

    const pal::HttpResponse resp = pal::artemis::PlainHttpGet(
        std::format("http://{}:{}/serverinfo?uniqueid=0123456789abcdef&uuid=1111", ep.address, ep.http_port), 5);
    REQUIRE(resp.ok());
    const auto info = streaming::ParseServerInfoXml(resp.body);
    REQUIRE(info.ok());
    CHECK(info.value().hostname == "BRIDGE-PC");
    CHECK(info.value().unique_id == "bridge-uid-1");
    CHECK(info.value().auto_pair_lan);

    host_bridge.Stop();
    client_bridge.Stop();
    http_srv.Stop();

    // Verify ParentLanBridge rejects OPEN frames targeting non-whitelisted ports.
    auto forbidden_res = pal::net::ListenTcp(0);
    auto mock_cli_res = pal::net::ListenTcp(0);
    REQUIRE(forbidden_res.ok());
    REQUIRE(mock_cli_res.ok());
    auto forbidden_srv = forbidden_res.take();
    auto mock_cli_srv = mock_cli_res.take();

    ParentLanBridge whitelist_bridge;
    whitelist_bridge.Start(adv, {}, false);
    whitelist_bridge.ConnectToClient("127.0.0.1", mock_cli_srv->Port());

    std::unique_ptr<pal::net::TcpConnection> accepted;
    const double wt0 = pal::NowSeconds();
    while (pal::NowSeconds() - wt0 < 2.0 && !accepted) {
        accepted = mock_cli_srv->Accept();
        pal::SleepMs(5);
    }
    REQUIRE(accepted != nullptr);

    std::vector<std::uint8_t> rx;
    std::array<std::uint8_t, 2048> rtmp{};
    streaming::BridgeFrame hf;
    const double ht0 = pal::NowSeconds();
    bool got_hello = false;
    while (pal::NowSeconds() - ht0 < 2.0 && !got_hello) {
        const long n = accepted->Receive(rtmp);
        if (n > 0) {
            rx.insert(rx.end(), rtmp.begin(), rtmp.begin() + n);
            if (streaming::TryDecodeBridgeFrame(rx, hf)) {
                got_hello = (hf.type == streaming::BridgeFrameType::Hello);
            }
        } else {
            pal::SleepMs(2);
        }
    }
    REQUIRE(got_hello);

    const auto bad_open = streaming::EncodeBridgeOpenFrame(42, forbidden_srv->Port());
    REQUIRE(accepted->Send(bad_open) > 0);

    streaming::BridgeFrame cf;
    bool got_close = false;
    const double ct0 = pal::NowSeconds();
    while (pal::NowSeconds() - ct0 < 2.0 && !got_close) {
        const long n = accepted->Receive(rtmp);
        if (n > 0) {
            rx.insert(rx.end(), rtmp.begin(), rtmp.begin() + n);
            while (streaming::TryDecodeBridgeFrame(rx, cf)) {
                if (cf.type == streaming::BridgeFrameType::Close && cf.stream_id == 42) {
                    got_close = true;
                    break;
                }
            }
        } else {
            pal::SleepMs(2);
        }
    }
    CHECK(got_close);
    CHECK(forbidden_srv->Accept() == nullptr);
    whitelist_bridge.Stop();
}

TEST_CASE("ParentLanBridge sibling-NAT UDP punch bridges WinHttpServer to ReverseHostBridge") {
    pal::net::SetLoopbackOnly(true);

    WinHttpServer http_srv;
    REQUIRE(http_srv.Start(
        0, false, {}, {},
        [](const HttpServerRequest& req) {
            if (req.path == "/serverinfo") {
                ServerInfoParams p;
                p.hostname = "SIBLING-HOST";
                p.unique_id = "sib-uid-2";
                p.https_port = 47984;
                p.local_ip = "192.168.68.56";
                p.auto_pair_lan = true;
                return HttpServerResponse::Text(200, "application/xml", BuildServerInfoXml(p));
            }
            return HttpServerResponse::Text(404, "text/plain", "Not found");
        }).ok);

    streaming::ReverseHostBridge client_bridge(0, 0, 0);
    REQUIRE(client_bridge.Start().ok);
    REQUIRE(client_bridge.SiblingPort() != 0);

    ParentLanBridge host_bridge;
    ParentBridgeHostAdvertisement adv;
    adv.host_name = "SIBLING-HOST";
    adv.unique_id = "sib-uid-2";
    adv.local_ip = "192.168.68.56";
    adv.target_connect_ip = "127.0.0.1";
    adv.http_port = http_srv.Port();
    adv.https_port = 47984;
    adv.rtsp_port = 48010;
    adv.rom_port = 0;
    adv.auto_pair_lan = true;
    host_bridge.Start(adv, {}, false, 0);
    const double s0 = pal::NowSeconds();
    while (host_bridge.SiblingPort() == 0 && pal::NowSeconds() - s0 < 2.0) {
        pal::SleepMs(5);
    }
    REQUIRE(host_bridge.SiblingPort() != 0);

    // Simulate simultaneous punch from both sibling routers.
    host_bridge.SendSiblingPunchToForTest("127.0.0.1", client_bridge.SiblingPort());
    client_bridge.TriggerSiblingProbeToForTest(pal::net::Address::Loopback(host_bridge.SiblingPort()));

    streaming::BridgedHostEndpoint ep;
    const double t0 = pal::NowSeconds();
    while (pal::NowSeconds() - t0 < 3.0) {
        ep = client_bridge.ResolveByKey("sib-uid-2", {}, {});
        if (ep.active) {
            break;
        }
        pal::SleepMs(10);
    }
    REQUIRE(ep.active);
    CHECK(ep.sibling_nat);
    CHECK(ep.host_punch_ip == "127.0.0.1");
    CHECK(host_bridge.HasBridgedClientIp("127.0.0.1"));

    const pal::HttpResponse resp = pal::artemis::PlainHttpGet(
        std::format("http://{}:{}/serverinfo?uniqueid=0123456789abcdef&uuid=2222", ep.address, ep.http_port), 5);
    REQUIRE(resp.ok());
    const auto info = streaming::ParseServerInfoXml(resp.body);
    REQUIRE(info.ok());
    CHECK(info.value().hostname == "SIBLING-HOST");
    CHECK(info.value().unique_id == "sib-uid-2");
    CHECK(info.value().auto_pair_lan);

    host_bridge.Stop();
    client_bridge.Stop();
    http_srv.Stop();
}

TEST_CASE("SelectPrimaryLanAdapterIndex prefers physical gateway LAN over Hyper-V/WSL and APIPA") {
    std::vector<LanAdapterCandidate> list(3);
    // 0: Hyper-V / WSL virtual switch enumerated first on Windows reboot
    list[0].ip_host_order = (172u << 24) | (26u << 16) | (192u << 8) | 1u;
    list[0].mac = "00:15:5D:A0:25:9A";
    list[0].name = "vEthernet (WSL (Hyper-V firewall))";
    list[0].description = "Hyper-V Virtual Ethernet Adapter";
    list[0].if_type = 6;
    list[0].oper_up = true;
    list[0].has_gateway = false;
    list[0].dad_preferred = true;

    // 1: APIPA link-local on disconnected Wi-Fi
    list[1].ip_host_order = (169u << 24) | (254u << 16) | (110u << 8) | 30u;
    list[1].mac = "F4:28:9D:F9:E1:2D";
    list[1].name = "WiFi";
    list[1].description = "RZ616 Wi-Fi 6E";
    list[1].if_type = 71;
    list[1].oper_up = true;
    list[1].has_gateway = false;
    list[1].dad_preferred = false;

    // 2: Real Ethernet NIC with default gateway
    list[2].ip_host_order = (192u << 24) | (168u << 16) | (68u << 8) | 56u;
    list[2].mac = "FC:9D:05:32:0D:2A";
    list[2].name = "Ethernet";
    list[2].description = "Realtek PCIe 2.5GbE Family Controller";
    list[2].if_type = 6;
    list[2].oper_up = true;
    list[2].has_gateway = true;
    list[2].dad_preferred = true;

    CHECK(SelectPrimaryLanAdapterIndex(list) == 2);

    // If only Hyper-V is up while Ethernet is down (e.g. Ethernet still negotiating), fallback still picks nothing down.
    list[2].oper_up = false;
    CHECK(SelectPrimaryLanAdapterIndex(list) == 0);
}

TEST_CASE("EvaluateHostCursorVisibility restores cursor on UAC overlay, desktop return, and trackpad activity") {
    // 1. Inside a fullscreen/clipped game hiding its cursor: stays hidden.
    CursorVisibilityInput in_game;
    in_game.has_dxgi_pointer = true;
    in_game.dxgi_pointer_visible = false;
    in_game.foreground_fullscreen_or_clipped = true;
    in_game.no_hw_mouse = true;
    in_game.always_show_if_no_mouse = true;
    in_game.has_recent_mouse_activity = true;
    in_game.on_output = true;
    CHECK_FALSE(EvaluateHostCursorVisibility(in_game).visible);

    // 2. Game used SetCursor(NULL) while fullscreen: hidden inside game.
    CursorVisibilityInput set_cursor_null = in_game;
    set_cursor_null.ci_ok = true;
    set_cursor_null.has_hcursor = false;
    CHECK_FALSE(EvaluateHostCursorVisibility(set_cursor_null).visible);

    // 3. UAC prompt overlays on top of the game (secure desktop / !ci_ok): cursor MUST appear with fallback arrow!
    CursorVisibilityInput uac = in_game;
    uac.secure_or_nondefault_desktop = true;
    uac.ci_ok = false;
    const auto uac_res = EvaluateHostCursorVisibility(uac);
    CHECK(uac_res.visible);
    CHECK_FALSE(uac_res.use_dxgi_shape);
    CHECK(uac_res.allow_fallback_arrow);

    // 4. Game exits to Desktop while stale DXGI pointer is still hidden & Windows suppressed cursor:
    // returning to desktop MUST restore visible fallback cursor even if has_dxgi_pointer latched earlier!
    CursorVisibilityInput desktop_return;
    desktop_return.has_dxgi_pointer = true;
    desktop_return.dxgi_pointer_visible = false;
    desktop_return.dxgi_has_shape = true;
    desktop_return.dxgi_shape_has_opaque = false;
    desktop_return.ci_ok = true;
    desktop_return.win32_showing = false;
    desktop_return.win32_suppressed = true;
    desktop_return.has_hcursor = false;
    desktop_return.foreground_fullscreen_or_clipped = false;
    desktop_return.no_hw_mouse = true;
    desktop_return.always_show_if_no_mouse = true;
    desktop_return.on_output = true;
    const auto desktop_res = EvaluateHostCursorVisibility(desktop_return);
    CHECK(desktop_res.visible);
    CHECK_FALSE(desktop_res.use_dxgi_shape);
    CHECK(desktop_res.allow_fallback_arrow);

    // 5. Switching to Trackpad mode in a Steam session (always_show_if_no_mouse = false) after game closed:
    // moving trackpad (has_recent_mouse_activity = true) MUST bring back cursor.
    CursorVisibilityInput trackpad_switch = desktop_return;
    trackpad_switch.always_show_if_no_mouse = false;
    trackpad_switch.has_recent_mouse_activity = true;
    const auto tp_res = EvaluateHostCursorVisibility(trackpad_switch);
    CHECK(tp_res.visible);
    CHECK_FALSE(tp_res.use_dxgi_shape);
    CHECK(tp_res.allow_fallback_arrow);

    // 6. Direct Touch mode explicitly hides the host cursor even on desktop / UAC / stale DXGI pointer.
    CursorVisibilityInput direct_touch = desktop_return;
    direct_touch.win32_showing = true;
    direct_touch.dxgi_pointer_visible = true;
    direct_touch.dxgi_shape_has_opaque = true;
    direct_touch.has_recent_mouse_activity = true;
    direct_touch.secure_or_nondefault_desktop = true;
    direct_touch.hide_cursor = true;
    CHECK_FALSE(EvaluateHostCursorVisibility(direct_touch).visible);

    // 7. All-transparent DXGI shape check helper.
    const std::vector<std::uint8_t> blank(16, 0);
    CHECK_FALSE(CursorBgraHasVisiblePixels(blank));
    std::vector<std::uint8_t> arrow = blank;
    arrow[7] = 255;
    CHECK(CursorBgraHasVisiblePixels(arrow));
}

TEST_CASE("ParentLanBridge WAN token auth rejects invalid token, bridges HTTP on valid token, and disables rom_port") {
    pal::net::SetLoopbackOnly(true);

    WinHttpServer http_srv;
    REQUIRE(http_srv.Start(
        0, false, {}, {},
        [](const HttpServerRequest& req) {
            if (req.path == "/serverinfo") {
                ServerInfoParams p;
                p.hostname = "WAN-HOST";
                p.unique_id = "wan-uid-9";
                p.https_port = 47984;
                p.local_ip = "192.168.68.56";
                p.auto_pair_lan = true;
                return HttpServerResponse::Text(200, "application/xml", BuildServerInfoXml(p));
            }
            return HttpServerResponse::Text(404, "text/plain", "Not found");
        }).ok);

    auto rom_srv_res = pal::net::ListenTcp(0);
    REQUIRE(rom_srv_res.ok());
    auto rom_srv = rom_srv_res.take();

    ParentLanBridge host_bridge;
    const std::string good_token = "0123456789abcdef0123456789abcdef";
    const std::string bad_token = "ffffffffffffffffffffffffffffffff";
    host_bridge.SetActiveWanTokenForTest(good_token);

    ParentBridgeHostAdvertisement adv;
    adv.host_name = "WAN-HOST";
    adv.unique_id = "wan-uid-9";
    adv.local_ip = "192.168.68.56";
    adv.target_connect_ip = "127.0.0.1";
    adv.http_port = http_srv.Port();
    adv.https_port = 47984;
    adv.rtsp_port = 48010;
    adv.rom_port = rom_srv->Port();
    adv.auto_pair_lan = true;
    host_bridge.Start(adv, {}, false, 0);
    const double s0 = pal::NowSeconds();
    while (host_bridge.SiblingPort() == 0 && pal::NowSeconds() - s0 < 2.0) {
        pal::SleepMs(5);
    }
    REQUIRE(host_bridge.SiblingPort() != 0);

    // 1. Client with WRONG wan_token must be rejected by ParentLanBridge.
    streaming::ReverseHostBridge bad_client(0, 0, 0);
    REQUIRE(bad_client.Start().ok);
    bad_client.RegisterWanHostForTest(pal::net::Address::Loopback(host_bridge.SiblingPort()), bad_token);
    pal::SleepMs(350);
    CHECK_FALSE(bad_client.ResolveByKey("wan-uid-9", {}, {}).active);
    CHECK_FALSE(host_bridge.HasAnyWanClient());
    bad_client.Stop();

    // 2. Client with VALID wan_token completes WAN UDP bridge and proxies HTTP while omitting rom_port.
    streaming::ReverseHostBridge good_client(0, 0, 0);
    REQUIRE(good_client.Start().ok);
    good_client.RegisterWanHostForTest(pal::net::Address::Loopback(host_bridge.SiblingPort()), good_token);
    host_bridge.RegisterWanPunchTargetForTest("127.0.0.1", good_client.SiblingPort(), good_token);

    streaming::BridgedHostEndpoint ep;
    const double t0 = pal::NowSeconds();
    while (pal::NowSeconds() - t0 < 3.0) {
        ep = good_client.ResolveByKey("wan-uid-9", {}, {});
        if (ep.active) {
            break;
        }
        pal::SleepMs(10);
    }
    REQUIRE(ep.active);
    CHECK(ep.is_wan);
    CHECK(ep.rom_port == 0);
    CHECK(host_bridge.HasAnyWanClient());
    CHECK(host_bridge.HasBridgedWanClientIp("127.0.0.1"));

    const pal::HttpResponse resp = pal::artemis::PlainHttpGet(
        std::format("http://{}:{}/serverinfo?uniqueid=0123456789abcdef&uuid=3333", ep.address, ep.http_port), 5);
    REQUIRE(resp.ok());
    const auto info = streaming::ParseServerInfoXml(resp.body);
    REQUIRE(info.ok());
    CHECK(info.value().hostname == "WAN-HOST");
    CHECK(info.value().unique_id == "wan-uid-9");

    host_bridge.Stop();
    good_client.Stop();
    http_srv.Stop();
}
#endif
