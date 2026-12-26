// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "den/host/host_server.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <bcrypt.h>
#include <iphlpapi.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <atomic>
#include <cstring>
#include <filesystem>
#include <format>
#include <functional>
#include <mutex>
#include <optional>
#include <system_error>
#include <thread>
#include <vector>

#include "den/base/files.h"
#include "den/base/json.h"
#include "den/base/log.h"
#include "den/host/audio_capture_win.h"
#include "den/host/host_protocol.h"
#include "den/host/input_inject_win.h"
#include "den/host/lan_rom_server.h"
#include "den/host/pairing_store.h"
#include "den/host/parent_lan_bridge_win.h"
#include "den/host/steam_catalog.h"
#include "den/host/tls_server_win.h"
#include "den/host/video_capture_win.h"
#include "den/host/virtual_display_win.h"
#include "den/library/steam.h"
#include "den/platform/net.h"
#include "den/streaming/moonlight_protocol.h"
#include "den/streaming/reverse_bridge.h"
#include "den/streaming/stream_session.h"

#ifndef NT_SUCCESS
#define NT_SUCCESS(Status) (((NTSTATUS)(Status)) >= 0)
#endif

namespace den::host {

namespace {

std::uint16_t MonotonicMs16() {
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                        .count();
    return static_cast<std::uint16_t>(ms & 0xFFFF);
}

std::uint32_t ReadBe32(const std::uint8_t* p) {
    return (static_cast<std::uint32_t>(p[0]) << 24) |
           (static_cast<std::uint32_t>(p[1]) << 16) |
           (static_cast<std::uint32_t>(p[2]) << 8) |
           static_cast<std::uint32_t>(p[3]);
}

std::uint16_t ReadBe16(const std::uint8_t* p) {
    return static_cast<std::uint16_t>((static_cast<std::uint16_t>(p[0]) << 8) | p[1]);
}

std::uint16_t ReadLe16(const std::uint8_t* p) {
    return static_cast<std::uint16_t>(p[0] | (static_cast<std::uint16_t>(p[1]) << 8));
}

std::uint32_t ReadLe32(const std::uint8_t* p) {
    return static_cast<std::uint32_t>(p[0]) |
           (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) |
           (static_cast<std::uint32_t>(p[3]) << 24);
}

bool Aes128GcmDecrypt(std::span<const std::uint8_t> key16,
                      std::span<const std::uint8_t> iv,
                      std::span<const std::uint8_t> tag16,
                      std::span<const std::uint8_t> ciphertext,
                      std::vector<std::uint8_t>& plaintext) {
    if (key16.size() != 16 || iv.size() != 12 || tag16.size() != 16) {
        return false;
    }
    BCRYPT_ALG_HANDLE alg = nullptr;
    if (!NT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_AES_ALGORITHM, nullptr, 0))) {
        return false;
    }
    if (!NT_SUCCESS(BCryptSetProperty(alg, BCRYPT_CHAINING_MODE,
                                      reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(BCRYPT_CHAIN_MODE_GCM)),
                                      sizeof(BCRYPT_CHAIN_MODE_GCM), 0))) {
        BCryptCloseAlgorithmProvider(alg, 0);
        return false;
    }
    BCRYPT_KEY_HANDLE hkey = nullptr;
    if (!NT_SUCCESS(BCryptGenerateSymmetricKey(alg, &hkey, nullptr, 0,
                                               const_cast<PUCHAR>(key16.data()), 16, 0))) {
        BCryptCloseAlgorithmProvider(alg, 0);
        return false;
    }
    BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO info;
    BCRYPT_INIT_AUTH_MODE_INFO(info);
    info.pbNonce = const_cast<PUCHAR>(iv.data());
    info.cbNonce = static_cast<ULONG>(iv.size());
    info.pbTag = const_cast<PUCHAR>(tag16.data());
    info.cbTag = static_cast<ULONG>(tag16.size());

    plaintext.resize(ciphertext.size());
    ULONG out_len = 0;
    const NTSTATUS st = BCryptDecrypt(hkey,
                                      const_cast<PUCHAR>(ciphertext.data()),
                                      static_cast<ULONG>(ciphertext.size()),
                                      &info,
                                      nullptr,
                                      0,
                                      plaintext.empty() ? nullptr : plaintext.data(),
                                      static_cast<ULONG>(plaintext.size()),
                                      &out_len,
                                      0);
    BCryptDestroyKey(hkey);
    BCryptCloseAlgorithmProvider(alg, 0);
    if (!NT_SUCCESS(st)) {
        return false;
    }
    plaintext.resize(out_len);
    return true;
}

std::string WideToUtf8(const wchar_t* s) {
    if (!s || !*s) {
        return {};
    }
    const int n = WideCharToMultiByte(CP_UTF8, 0, s, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) {
        return {};
    }
    std::string out(static_cast<std::size_t>(n - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, s, -1, out.data(), n, nullptr, nullptr);
    return out;
}

bool ContainsAsciiInsensitive(std::string_view hay, std::string_view needle) {
    if (needle.empty() || hay.size() < needle.size()) {
        return false;
    }
    const auto it = std::search(hay.begin(), hay.end(), needle.begin(), needle.end(), [](char a, char b) {
        return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
    });
    return it != hay.end();
}

bool IsVirtualOrTunnelAdapter(const LanAdapterCandidate& c) {
    if (ContainsAsciiInsensitive(c.mac, "00:15:5D")) { // Microsoft Hyper-V OUI
        return true;
    }
    static constexpr std::string_view kVirtualTokens[] = {
        "vethernet", "hyper-v", "wsl", "docker", "vmware", "virtualbox",
        "vbox", "tap", "tun", "tailscale", "zerotier", "wireguard", "wintun",
        "loopback", "bluetooth", "km-test", "teredo", "ip-https",
    };
    for (std::string_view tok : kVirtualTokens) {
        if (ContainsAsciiInsensitive(c.name, tok) || ContainsAsciiInsensitive(c.description, tok)) {
            return true;
        }
    }
    return false;
}

bool IsUsableUnicastLanIp(std::uint32_t ip) {
    if (ip == 0) {
        return false;
    }
    if ((ip & 0xFF000000u) == 0x7F000000u) { // 127.0.0.0/8 loopback
        return false;
    }
    if ((ip & 0xFFFF0000u) == 0xA9FE0000u) { // 169.254.0.0/16 APIPA link-local
        return false;
    }
    if ((ip & 0xF0000000u) >= 0xE0000000u) { // multicast / reserved
        return false;
    }
    return true;
}

int ScoreLanAdapterCandidate(const LanAdapterCandidate& c) {
    if (!c.oper_up || !IsUsableUnicastLanIp(c.ip_host_order)) {
        return -100000;
    }
    int score = 0;
    if (IsVirtualOrTunnelAdapter(c)) {
        score -= 2000;
    }
    if (c.has_gateway) {
        score += 1000;
    }
    if (c.dad_preferred) {
        score += 400;
    }
    // Prefer standard home/LAN RFC1918 ranges (192.168.x.x / 10.x.x.x) over 172.16-31.x.x
    // often used by Hyper-V/WSL/Docker virtual switches.
    if ((c.ip_host_order & 0xFFFF0000u) == 0xC0A80000u || (c.ip_host_order & 0xFF000000u) == 0x0A000000u) {
        score += 200;
    } else if ((c.ip_host_order & 0xFFF00000u) == 0xAC100000u) {
        score += 50;
    }
    if (c.if_type == IF_TYPE_ETHERNET_CSMACD) {
        score += 150;
    } else if (c.if_type == IF_TYPE_IEEE80211) {
        score += 120;
    }
    return score;
}

std::string DetectPrimaryLanIpAndMac(std::string& out_mac, std::uint32_t& out_ip_host_order) {
    out_mac = "02:00:00:00:00:01";
    out_ip_host_order = 0x7F000001u;

    std::vector<LanAdapterCandidate> candidates;
    ULONG size = 32768;
    std::vector<std::uint8_t> buf(size);
    auto* addrs = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
    const ULONG flags = GAA_FLAG_INCLUDE_GATEWAYS | GAA_FLAG_SKIP_ANYCAST |
                        GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    ULONG ret = GetAdaptersAddresses(AF_INET, flags, nullptr, addrs, &size);
    if (ret == ERROR_BUFFER_OVERFLOW) {
        buf.resize(size);
        addrs = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
        ret = GetAdaptersAddresses(AF_INET, flags, nullptr, addrs, &size);
    }
    if (ret == NO_ERROR) {
        for (const IP_ADAPTER_ADDRESSES* cur = addrs; cur != nullptr; cur = cur->Next) {
            if (cur->IfType == IF_TYPE_SOFTWARE_LOOPBACK) {
                continue;
            }
            const bool oper_up = (cur->OperStatus == IfOperStatusUp);
            bool has_ipv4_gateway = false;
            for (const auto* gw = cur->FirstGatewayAddress; gw != nullptr; gw = gw->Next) {
                if (gw->Address.lpSockaddr && gw->Address.lpSockaddr->sa_family == AF_INET) {
                    const auto* gsin = reinterpret_cast<const sockaddr_in*>(gw->Address.lpSockaddr);
                    if (gsin->sin_addr.s_addr != 0) {
                        has_ipv4_gateway = true;
                        break;
                    }
                }
            }
            std::string mac_str = "02:00:00:00:00:01";
            if (cur->PhysicalAddressLength == 6) {
                mac_str = std::format("{:02X}:{:02X}:{:02X}:{:02X}:{:02X}:{:02X}",
                                      cur->PhysicalAddress[0], cur->PhysicalAddress[1],
                                      cur->PhysicalAddress[2], cur->PhysicalAddress[3],
                                      cur->PhysicalAddress[4], cur->PhysicalAddress[5]);
            }
            const std::string friendly = WideToUtf8(cur->FriendlyName);
            const std::string descr = WideToUtf8(cur->Description);

            for (const auto* u = cur->FirstUnicastAddress; u != nullptr; u = u->Next) {
                if (!u->Address.lpSockaddr || u->Address.lpSockaddr->sa_family != AF_INET) {
                    continue;
                }
                const auto* sin = reinterpret_cast<const sockaddr_in*>(u->Address.lpSockaddr);
                LanAdapterCandidate cand;
                cand.ip_host_order = ntohl(sin->sin_addr.s_addr);
                cand.mac = mac_str;
                cand.name = friendly;
                cand.description = descr;
                cand.if_type = cur->IfType;
                cand.oper_up = oper_up;
                cand.has_gateway = has_ipv4_gateway;
                cand.dad_preferred = (u->DadState == IpDadStatePreferred);
                candidates.push_back(std::move(cand));
            }
        }
    }

    const int best_idx = SelectPrimaryLanAdapterIndex(candidates);
    if (best_idx >= 0) {
        out_ip_host_order = candidates[static_cast<std::size_t>(best_idx)].ip_host_order;
        if (!candidates[static_cast<std::size_t>(best_idx)].mac.empty()) {
            out_mac = candidates[static_cast<std::size_t>(best_idx)].mac;
        }
    } else {
        const std::vector<pal::net::Interface> ifaces = pal::net::LocalInterfaces();
        for (const auto& iface : ifaces) {
            if (IsUsableUnicastLanIp(iface.ip)) {
                out_ip_host_order = iface.ip;
                break;
            }
        }
    }
    return pal::net::Address{out_ip_host_order, 0}.ToString();
}

bool IsLocalhostIp(std::string_view ip) {
    return ip == "127.0.0.1" || ip == "::1";
}

bool IsSameLanOrPrivateIp(std::string_view ip_str, std::uint32_t local_ip_host) {
    if (ip_str == "::1") {
        return true;
    }
    in_addr parsed{};
    const std::string s(ip_str);
    if (inet_pton(AF_INET, s.c_str(), &parsed) != 1) {
        return false;
    }
    const std::uint32_t ip = ntohl(parsed.s_addr);
    if ((ip & 0xFF000000u) == 0x7F000000u) return true; // 127.0.0.0/8
    if ((ip & 0xFF000000u) == 0x0A000000u) return true; // 10.0.0.0/8
    if ((ip & 0xFFF00000u) == 0xAC100000u) return true; // 172.16.0.0/12
    if ((ip & 0xFFFF0000u) == 0xC0A80000u) return true; // 192.168.0.0/16
    if ((ip & 0xFFFF0000u) == 0xA9FE0000u) return true; // 169.254.0.0/16
    if (local_ip_host != 0 && local_ip_host != 0x7F000001u &&
        (ip & 0xFFFFFF00u) == (local_ip_host & 0xFFFFFF00u)) {
        return true;
    }
    return false;
}

bool SendAllTcp(SOCKET s, const void* data, std::size_t len) {
    const auto* p = static_cast<const char*>(data);
    std::size_t off = 0;
    while (off < len) {
        const int n = send(s, p + off, static_cast<int>(len - off), 0);
        if (n <= 0) {
            return false;
        }
        off += static_cast<std::size_t>(n);
    }
    return true;
}

bool IsCurrentProcessElevated() {
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) {
        return false;
    }
    TOKEN_ELEVATION elev{};
    DWORD len = 0;
    const BOOL ok = GetTokenInformation(tok, TokenElevation, &elev, sizeof(elev), &len);
    CloseHandle(tok);
    return ok != FALSE && elev.TokenIsElevated != 0;
}

} // namespace

struct HostServer::Impl {
    std::filesystem::path user_data_dir;
    HostConfig config;
    HostHardwareProbe hw_probe;
    HostOptimalProfile optimal;

    std::unique_ptr<PairingStore> pairing;
    std::unique_ptr<VirtualDisplayManager> vdisplay;
    std::unique_ptr<HostAudioSilencer> audio_silencer;
    std::unique_ptr<LanRomServer> rom_server;
    std::unique_ptr<WinHttpServer> http_srv;
    std::unique_ptr<WinHttpServer> https_srv;
    std::unique_ptr<ParentLanBridge> parent_bridge;
    std::function<void()> restart_callback;

    std::optional<std::filesystem::path> steam_root;
    mutable std::mutex catalog_mutex;
    std::vector<HostAppEntry> app_catalog;

    std::atomic<bool> stop_requested{false};
    SOCKET rtsp_sock = INVALID_SOCKET;
    std::thread rtsp_thread;
    std::thread mdns_thread;
    std::thread watchdog_thread;

    // Active streaming session state
    struct ActiveSession {
        int app_id = 0;
        HostAppEntry app;
        bool is_steam_launch = false;
        std::atomic<bool> active{false};
        std::atomic<bool> game_exited_naturally{false};
        int width = 1920;
        int height = 1080;
        int fps = 60;
        streaming::Codec codec = streaming::Codec::Hevc;
        int initial_bitrate_kbps = 50000;
        int bitrate_kbps = 50000;
        int fec_percentage = 15;
        int packet_size = 1392;
        int audio_channels = 2;
        bool hdr = false;
        bool use_virtual_display = true;
        bool mute_host_audio = true;
        std::array<std::uint8_t, 16> ri_key{};
        std::uint32_t ri_key_id = 0;
        std::uint32_t connect_data = 0;
        std::string rtsp_session_id;
        std::string client_ip;
        std::chrono::steady_clock::time_point last_activity;

        SOCKET enet_sock = INVALID_SOCKET;
        std::uint16_t enet_port = 0;
        std::string enet_external_ip;
        std::uint16_t enet_external_port = 0;
        std::mutex enet_peer_mutex;
        sockaddr_in peer_addr{};
        bool peer_connected = false;
        std::uint16_t peer_id = 1;
        std::uint8_t out_session_id = 1;

        std::mutex punch_mutex;
        std::string punch_client_ip;
        std::uint16_t punch_client_control_port = 0;

        std::thread enet_thread;
        std::thread game_monitor_thread;
        std::unique_ptr<VideoCapturePipeline> video;
        std::unique_ptr<AudioCapturePipeline> audio;
        std::unique_ptr<WinInputInjector> input;
        std::atomic<std::uint64_t> mouse_packets{0};
        std::atomic<std::uint64_t> gamepad_packets{0};
        std::atomic<std::uint32_t> out_enc_seq{0};
        std::atomic<std::uint16_t> out_reliable_seq{2};
    };

    std::mutex session_mutex;
    std::unique_ptr<ActiveSession> session;

    mutable std::mutex network_mutex;
    std::string local_ip = "127.0.0.1";
    std::string local_mac = "02:00:00:00:00:01";
    std::uint32_t local_ip_host = 0x7F000001u;
    std::atomic<bool> mdns_refresh_requested{false};

    struct NetworkEndpoint {
        std::string ip;
        std::string mac;
        std::uint32_t ip_host = 0x7F000001u;
    };

    NetworkEndpoint NetworkSnapshot() const {
        std::lock_guard lock(network_mutex);
        return {local_ip, local_mac, local_ip_host};
    }

    ParentBridgeHostAdvertisement BuildBridgeAdvertisement() const {
        const NetworkEndpoint net = NetworkSnapshot();
        ParentBridgeHostAdvertisement adv;
        adv.host_name = config.host_name;
        adv.unique_id = config.unique_id;
        adv.local_ip = net.ip;
        adv.http_port = active_http_port;
        adv.https_port = active_https_port;
        adv.rtsp_port = active_rtsp_port;
        adv.rom_port = active_rom_port;
        adv.virtual_display_ready = vdisplay && vdisplay->IsVirtualDisplayAvailable();
        adv.auto_pair_lan = config.auto_approve_lan_pin;
        return adv;
    }

    void RefreshNetworkEndpointIfChanged() {
        std::string new_mac;
        std::uint32_t new_ip_host = 0x7F000001u;
        const std::string new_ip = DetectPrimaryLanIpAndMac(new_mac, new_ip_host);
        bool changed = false;
        std::string prev_ip;
        {
            std::lock_guard lock(network_mutex);
            if (new_ip_host != local_ip_host || new_ip != local_ip) {
                prev_ip = local_ip;
                local_ip = new_ip;
                local_mac = new_mac;
                local_ip_host = new_ip_host;
                changed = true;
            }
        }
        if (changed) {
            log::Info("host", "Primary LAN IP updated ({} -> {}, mac={})", prev_ip, new_ip, new_mac);
            mdns_refresh_requested.store(true, std::memory_order_release);
            if (parent_bridge) {
                parent_bridge->UpdateAdvertisement(BuildBridgeAdvertisement());
            }
            WriteStatusFile();
        }
    }

    std::uint16_t active_http_port = 0;
    std::uint16_t active_https_port = 0;
    std::uint16_t active_rtsp_port = 0;
    std::uint16_t active_rom_port = 0;

    explicit Impl(std::filesystem::path dir) : user_data_dir(std::move(dir)) {}

    ~Impl() {
        StopAll();
    }

    void RefreshAppCatalog() {
        steam_root = library::steam::FindRoot();
        std::vector<HostAppEntry> apps = BuildHostAppCatalog(steam_root, config.expose_steam_library);
        std::lock_guard lock(catalog_mutex);
        app_catalog = std::move(apps);
    }

    std::vector<HostAppEntry> AppCatalogSnapshot() const {
        std::lock_guard lock(catalog_mutex);
        return app_catalog;
    }

    void EndActiveStreamSession(bool notify_client = false, const ActiveSession* expected_session = nullptr) {
        std::unique_ptr<ActiveSession> dead;
        {
            std::lock_guard lock(session_mutex);
            if (!session || (expected_session != nullptr && session.get() != expected_session)) {
                return;
            }
            dead = std::move(session);
        }
        dead->active.store(false);
        if (notify_client && dead->enet_sock != INVALID_SOCKET) {
            sockaddr_in peer_addr{};
            bool peer_connected = false;
            std::uint16_t peer_id = 1;
            std::uint8_t out_session_id = 1;
            {
                std::lock_guard peer_lock(dead->enet_peer_mutex);
                peer_addr = dead->peer_addr;
                peer_connected = dead->peer_connected;
                peer_id = dead->peer_id;
                out_session_id = dead->out_session_id;
            }
            if (peer_connected) {
                for (int i = 0; i < 3; ++i) {
                    const auto disc = BuildHostEnetDisconnectPacket(peer_id, out_session_id, 1, MonotonicMs16());
                    sendto(dead->enet_sock, reinterpret_cast<const char*>(disc.data()),
                           static_cast<int>(disc.size()), 0,
                           reinterpret_cast<const sockaddr*>(&peer_addr), sizeof(peer_addr));
                    if (i + 1 < 3) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(20));
                    }
                }
            }
        }
        if (dead->enet_sock != INVALID_SOCKET) {
            closesocket(dead->enet_sock);
            dead->enet_sock = INVALID_SOCKET;
        }
        if (dead->enet_thread.joinable()) {
            dead->enet_thread.join();
        }
        if (dead->game_monitor_thread.joinable()) {
            dead->game_monitor_thread.join();
        }
        if (dead->video) {
            dead->video->Stop();
        }
        if (dead->input) {
            dead->input->Shutdown();
        }
        if (dead->is_steam_launch && !dead->app.is_big_picture && !dead->app.steam_appid.empty() &&
            !dead->game_exited_naturally.load()) {
            log::Info("host", "Stream ended while Steam app {} ({}) was active; closing game.",
                      dead->app.steam_appid, dead->app.title);
            TerminateSteamGame(dead->app.steam_appid, dead->app.install_dir);
        }
        if (dead->is_steam_launch) {
            CloseBigPictureIfNeeded(true);
        }
        if (dead->audio) {
            dead->audio->Stop();
        }
        if (audio_silencer) {
            audio_silencer->RestoreLocalPlayback();
        }
        if (vdisplay) {
            (void)vdisplay->RestorePhysicalDisplays();
        }
        WriteStatusFile();
    }

    static void SendEncryptedControlToClient(ActiveSession* sess,
                                             std::uint16_t ptype,
                                             std::span<const std::uint8_t> body) {
        if (!sess || !sess->active.load(std::memory_order_acquire)) {
            return;
        }
        sockaddr_in dst{};
        std::uint16_t pid = 1;
        std::uint8_t osid = 1;
        SOCKET sock = INVALID_SOCKET;
        {
            std::lock_guard peer_lock(sess->enet_peer_mutex);
            if (!sess->peer_connected || sess->enet_sock == INVALID_SOCKET) {
                return;
            }
            dst = sess->peer_addr;
            pid = sess->peer_id;
            osid = sess->out_session_id;
            sock = sess->enet_sock;
        }
        std::vector<std::uint8_t> pt;
        pt.reserve(4 + body.size());
        pt.push_back(static_cast<std::uint8_t>(ptype & 0xFFu));
        pt.push_back(static_cast<std::uint8_t>((ptype >> 8) & 0xFFu));
        pt.push_back(static_cast<std::uint8_t>(body.size() & 0xFFu));
        pt.push_back(static_cast<std::uint8_t>((body.size() >> 8) & 0xFFu));
        pt.insert(pt.end(), body.begin(), body.end());
        const std::uint32_t seq = sess->out_enc_seq.fetch_add(1, std::memory_order_relaxed);
        std::array<std::uint8_t, 12> iv{};
        iv[0] = static_cast<std::uint8_t>(seq & 0xFFu);
        iv[1] = static_cast<std::uint8_t>((seq >> 8) & 0xFFu);
        iv[2] = static_cast<std::uint8_t>((seq >> 16) & 0xFFu);
        iv[3] = static_cast<std::uint8_t>((seq >> 24) & 0xFFu);
        iv[10] = 'H';
        iv[11] = 'C';
        std::array<std::uint8_t, 16> tag{};
        std::vector<std::uint8_t> ct;
        if (!streaming::Aes128GcmEncrypt(sess->ri_key, iv, pt, tag, ct)) {
            return;
        }
        std::vector<std::uint8_t> enc;
        enc.reserve(24 + ct.size());
        const std::uint16_t pay_len = static_cast<std::uint16_t>(20 + ct.size());
        enc.push_back(0x01u);
        enc.push_back(0x00u);
        enc.push_back(static_cast<std::uint8_t>(pay_len & 0xFFu));
        enc.push_back(static_cast<std::uint8_t>((pay_len >> 8) & 0xFFu));
        enc.push_back(static_cast<std::uint8_t>(seq & 0xFFu));
        enc.push_back(static_cast<std::uint8_t>((seq >> 8) & 0xFFu));
        enc.push_back(static_cast<std::uint8_t>((seq >> 16) & 0xFFu));
        enc.push_back(static_cast<std::uint8_t>((seq >> 24) & 0xFFu));
        enc.insert(enc.end(), tag.begin(), tag.end());
        enc.insert(enc.end(), ct.begin(), ct.end());
        const std::uint16_t rseq = sess->out_reliable_seq.fetch_add(1, std::memory_order_relaxed);
        const auto dg = streaming::BuildEnetSendReliablePacket(pid, osid, 0, rseq, MonotonicMs16(), enc);
        sendto(sock, reinterpret_cast<const char*>(dg.data()), static_cast<int>(dg.size()), 0,
               reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
    }

    void StartMediaPipelines(ActiveSession* sess, const RtspAnnounceParams& sdp) {
        sess->width = sdp.width;
        sess->height = sdp.height;
        sess->fps = std::min(sdp.fps, config.target_fps_cap);
        sess->codec = sdp.codec;
        if (sdp.codec == streaming::Codec::DenWave) {
            sess->codec = streaming::Codec::DenWave;
        } else if (sdp.codec == streaming::Codec::Av1 && !hw_probe.hw_av1) {
            sess->codec = hw_probe.hw_hevc ? streaming::Codec::Hevc : streaming::Codec::H264;
        } else if (sdp.codec == streaming::Codec::Hevc && !hw_probe.hw_hevc) {
            sess->codec = streaming::Codec::H264;
        }
        sess->bitrate_kbps = std::min(sdp.bitrate_kbps, config.max_bitrate_kbps);
        sess->initial_bitrate_kbps = sess->bitrate_kbps;
        sess->fec_percentage = sdp.fec_percentage;
        sess->audio_channels = sdp.audio_channels;
        sess->hdr = sdp.hdr;

        std::string capture_gdi;
        int vd_w = sess->width;
        int vd_h = sess->height;
        if (sess->use_virtual_display && vdisplay && vdisplay->IsVirtualDisplayAvailable()) {
            const DisplayResolution vd_res = ResolveVirtualDisplaySize(sess->width, sess->height);
            vd_w = vd_res.width;
            vd_h = vd_res.height;
            if (auto vd = vdisplay->IsolateVirtualDisplay(vd_res.width, vd_res.height, sess->fps)) {
                capture_gdi = vd->virtual_gdi_name;
            } else {
                log::Warn("host", "Virtual display isolation unavailable on current desktop; capturing primary display.");
            }
        }

        // Route or mute host audio before launching the game so sound only plays on the guest.
        if (!sess->audio) {
            sess->audio = std::make_unique<AudioCapturePipeline>();
        }
        if (!sess->audio->Running()) {
            AudioStreamParams ap;
            ap.channels = sess->audio_channels;
            ap.bitrate_bps = 160000;
            ap.audio_bind_port = 0;
            ap.client_ip = sess->client_ip;
            if (sess->mute_host_audio && audio_silencer) {
                if (auto sink_id = audio_silencer->ActivateVirtualSink()) {
                    ap.capture_device_id = *sink_id;
                } else {
                    ap.use_process_loopback = true;
                    ap.on_process_loopback_started = [silencer = audio_silencer.get(), sess] {
                        if (silencer && sess->active.load(std::memory_order_acquire)) {
                            (void)silencer->MuteActiveDefaultEndpoints();
                        }
                    };
                }
            }
            (void)sess->audio->Start(ap);
        }

        // Launch requested app (Steam Big Picture + game URI) after virtual display is active.
        if (sess->app.is_steam || sess->app.is_big_picture) {
            sess->is_steam_launch = true;
            std::thread([app = sess->app, root = steam_root] {
                (void)LaunchHostApp(app, root);
            }).detach();
        }

        if (sess->app.is_steam && !sess->app.is_big_picture && !sess->app.steam_appid.empty() &&
            !sess->game_monitor_thread.joinable()) {
            const std::string appid = sess->app.steam_appid;
            const std::filesystem::path install_dir = sess->app.install_dir;
            sess->game_monitor_thread = std::thread([this, sess, appid, install_dir] {
                bool ever_running = false;
                std::optional<std::chrono::steady_clock::time_point> stopped_since;
                while (!stop_requested.load() && sess->active.load()) {
                    for (int i = 0; i < 5 && !stop_requested.load() && sess->active.load(); ++i) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(100));
                    }
                    if (stop_requested.load() || !sess->active.load()) {
                        break;
                    }
                    const bool running = IsSteamGameRunning(appid, install_dir);
                    if (!ever_running) {
                        if (running) {
                            ever_running = true;
                            stopped_since.reset();
                            log::Info("host", "Steam game {} detected as running during stream.", appid);
                        }
                        continue;
                    }
                    if (running) {
                        stopped_since.reset();
                    } else {
                        const auto now = std::chrono::steady_clock::now();
                        if (!stopped_since) {
                            stopped_since = now;
                        } else if (now - *stopped_since >= std::chrono::seconds(3)) {
                            log::Info("host", "Steam game {} exited; closing stream.", appid);
                            sess->game_exited_naturally.store(true);
                            sess->active.store(false);
                            std::thread([this, expected = sess] { EndActiveStreamSession(true, expected); }).detach();
                            return;
                        }
                    }
                }
            });
        }

        sess->input = std::make_unique<WinInputInjector>(
            [sess](std::uint16_t controller, std::uint16_t low_freq, std::uint16_t high_freq) {
                // Plaintext payload: [4B zero][ctrl][low][high]
                std::array<std::uint8_t, 10> body{};
                body[4] = static_cast<std::uint8_t>(controller & 0xFFu);
                body[5] = static_cast<std::uint8_t>((controller >> 8) & 0xFFu);
                body[6] = static_cast<std::uint8_t>(low_freq & 0xFFu);
                body[7] = static_cast<std::uint8_t>((low_freq >> 8) & 0xFFu);
                body[8] = static_cast<std::uint8_t>(high_freq & 0xFFu);
                body[9] = static_cast<std::uint8_t>((high_freq >> 8) & 0xFFu);
                SendEncryptedControlToClient(sess, 0x0100u, body);
            },
            [sess](const streaming::TextInputFocusEvent& ev) {
                const auto pkt = streaming::EncodeTextInputStatePacket(ev);
                if (pkt.size() > 4) {
                    SendEncryptedControlToClient(sess, 0x0E02u,
                                                 std::span<const std::uint8_t>(pkt).subspan(4));
                }
            });
        if (!capture_gdi.empty()) {
            const int wlen = MultiByteToWideChar(CP_UTF8, 0, capture_gdi.c_str(), -1, nullptr, 0);
            if (wlen > 1) {
                std::wstring wgdi(static_cast<std::size_t>(wlen - 1), L'\0');
                MultiByteToWideChar(CP_UTF8, 0, capture_gdi.c_str(), -1, wgdi.data(), wlen);
                DEVMODEW dm{};
                dm.dmSize = sizeof(dm);
                if (EnumDisplaySettingsW(wgdi.c_str(), ENUM_CURRENT_SETTINGS, &dm) &&
                    dm.dmPelsWidth > 0 && dm.dmPelsHeight > 0) {
                    sess->input->SetCaptureMonitorRect({
                        dm.dmPosition.x,
                        dm.dmPosition.y,
                        dm.dmPosition.x + static_cast<int>(dm.dmPelsWidth),
                        dm.dmPosition.y + static_cast<int>(dm.dmPelsHeight),
                    });
                }
            }
        }
        sess->input->Initialize();
        SetThreadExecutionState(ES_SYSTEM_REQUIRED | ES_DISPLAY_REQUIRED);
        sess->input->WakeActiveDesktop();

        if (!sess->video) {
            sess->video = std::make_unique<VideoCapturePipeline>();
        }
        if (!sess->video->Running()) {
            VideoStreamParams vp;
            vp.width = sess->width;
            vp.height = sess->height;
            vp.fps = sess->fps;
            vp.codec = sess->codec;
            vp.bitrate_kbps = sess->bitrate_kbps;
            vp.quality_vs_speed = optimal.quality_vs_speed;
            vp.fec_percentage = sess->fec_percentage;
            vp.packet_size = sdp.packet_size;
            vp.hdr = sess->hdr;
            vp.always_show_cursor_if_no_mouse = (!sess->app.is_steam && !sess->app.is_big_picture);
            vp.target_gdi_device = capture_gdi;
            vp.client_ip = sess->client_ip;
            vp.video_bind_port = 0;
            vp.on_capture_recovery = [this, sess, vd_w, vd_h, vd_fps = sess->fps]() -> std::string {
                if (!sess->use_virtual_display || !vdisplay || !vdisplay->IsIsolated()) {
                    return {};
                }
                bool on_default_desktop = true;
                if (HDESK desk = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS)) {
                    wchar_t name[64]{};
                    DWORD len = 0;
                    if (GetUserObjectInformationW(desk, UOI_NAME, name, sizeof(name), &len)) {
                        on_default_desktop = (_wcsicmp(name, L"Default") == 0);
                    }
                    CloseDesktop(desk);
                }
                if (!on_default_desktop) {
                    return vdisplay->ActiveVirtualGdiName();
                }
                if (auto vd = vdisplay->EnsureVirtualDisplayActive(vd_w, vd_h, vd_fps)) {
                    return vd->virtual_gdi_name;
                }
                log::Warn("host", "EnsureVirtualDisplayActive failed during recovery; falling back to primary display.");
                return {};
            };
            vp.on_capture_rect_changed = [sess](int l, int t, int r, int b) {
                if (sess->input) {
                    sess->input->SetCaptureMonitorRect({l, t, r, b});
                }
            };
            (void)sess->video->Start(vp);
        }
    }

    void RunEnetControlLoop(ActiveSession* sess) {
        std::array<std::uint8_t, 2048> buf{};
        sockaddr_in peer_addr{};
        bool peer_connected = false;
        std::uint16_t peer_id = 0x0001u;
        std::uint8_t out_session_id = 1;
        sess->last_activity = std::chrono::steady_clock::now();
        auto last_punch = std::chrono::steady_clock::now() - std::chrono::seconds(1);

        while (!stop_requested.load() && sess->active.load()) {
            if (!peer_connected && sess->enet_sock != INVALID_SOCKET) {
                const auto now = std::chrono::steady_clock::now();
                if (now - last_punch >= std::chrono::milliseconds(100)) {
                    std::string p_ip;
                    std::uint16_t p_port = 0;
                    {
                        std::lock_guard plock(sess->punch_mutex);
                        p_ip = sess->punch_client_ip;
                        p_port = sess->punch_client_control_port;
                    }
                    if (!p_ip.empty() && p_port != 0) {
                        sockaddr_in punch_dst{};
                        punch_dst.sin_family = AF_INET;
                        punch_dst.sin_port = htons(p_port);
                        if (inet_pton(AF_INET, p_ip.c_str(), &punch_dst.sin_addr) == 1) {
                            sendto(sess->enet_sock, streaming::kEmudenUdpPunchMagic.data(),
                                   static_cast<int>(streaming::kEmudenUdpPunchMagic.size()), 0,
                                   reinterpret_cast<const sockaddr*>(&punch_dst), sizeof(punch_dst));
                        }
                        last_punch = now;
                    }
                }
            }
            if (sess->input && sess->input->HasActiveTouches()) {
                sess->input->MaintainActiveTouches();
            }
            fd_set fds;
            FD_ZERO(&fds);
            FD_SET(sess->enet_sock, &fds);
            const bool touches_held = sess->input && sess->input->HasActiveTouches();
            timeval tv{0, touches_held ? 25000 : 100000};
            if (select(0, &fds, nullptr, nullptr, &tv) <= 0) {
                if (peer_connected &&
                    std::chrono::steady_clock::now() - sess->last_activity > std::chrono::seconds(20)) {
                    log::Info("host", "Streaming client timed out; ending session.");
                    std::thread([this, expected = sess] { EndActiveStreamSession(false, expected); }).detach();
                    return;
                }
                continue;
            }
            sockaddr_in from{};
            int flen = sizeof(from);
            const int n = recvfrom(sess->enet_sock, reinterpret_cast<char*>(buf.data()),
                                   static_cast<int>(buf.size()), 0,
                                   reinterpret_cast<sockaddr*>(&from), &flen);
            if (n < 2) {
                continue;
            }
            sess->last_activity = std::chrono::steady_clock::now();
            const std::span<const std::uint8_t> dg(buf.data(), static_cast<std::size_t>(n));
            if (streaming::IsUdpPunchPacket(dg)) {
                sendto(sess->enet_sock, streaming::kEmudenUdpPunchMagic.data(),
                       static_cast<int>(streaming::kEmudenUdpPunchMagic.size()), 0,
                       reinterpret_cast<const sockaddr*>(&from), flen);
                continue;
            }
            const std::uint16_t hdr = ReadBe16(dg.data());
            const bool has_time = (hdr & 0x8000u) != 0;
            const std::uint16_t recv_sent_time = (has_time && dg.size() >= 4) ? ReadBe16(dg.data() + 2) : 0;
            std::size_t off = has_time ? 4u : 2u;

            while (off + 4 <= dg.size()) {
                const std::uint8_t cmd_byte = dg[off];
                const std::uint8_t cmd_num = cmd_byte & 0x0Fu;
                const bool need_ack = (cmd_byte & 0x80u) != 0;
                const std::uint8_t ch = dg[off + 1];
                const std::uint16_t rseq = ReadBe16(dg.data() + off + 2);

                if (cmd_num == 2 && off + 48 <= dg.size()) { // CONNECT
                    peer_addr = from;
                    peer_connected = true;
                    peer_id = ReadBe16(dg.data() + off + 4);
                    if (peer_id == 0 || peer_id == 0x0FFFu) {
                        peer_id = 1;
                    }
                    {
                        std::lock_guard peer_lock(sess->enet_peer_mutex);
                        sess->peer_addr = peer_addr;
                        sess->peer_connected = true;
                        sess->peer_id = peer_id;
                        sess->out_session_id = out_session_id;
                    }
                    const std::uint32_t cid = ReadBe32(dg.data() + off + 40);
                    const auto vc = BuildEnetVerifyConnectReply(peer_id, 1, out_session_id, 1, MonotonicMs16(), cid);
                    sendto(sess->enet_sock, reinterpret_cast<const char*>(vc.data()),
                           static_cast<int>(vc.size()), 0, reinterpret_cast<const sockaddr*>(&peer_addr),
                           sizeof(peer_addr));
                    off += 48;
                } else if (cmd_num == 1) { // ACKNOWLEDGE
                    off += 8;
                } else if (cmd_num == 4) { // DISCONNECT
                    if (need_ack && peer_connected) {
                        const auto ack = BuildHostEnetAckPacket(peer_id, out_session_id, ch, rseq,
                                                                recv_sent_time, MonotonicMs16());
                        sendto(sess->enet_sock, reinterpret_cast<const char*>(ack.data()),
                               static_cast<int>(ack.size()), 0, reinterpret_cast<const sockaddr*>(&peer_addr),
                               sizeof(peer_addr));
                    }
                    std::thread([this, expected = sess] { EndActiveStreamSession(false, expected); }).detach();
                    return;
                } else if (cmd_num == 5) { // PING
                    if (need_ack && peer_connected) {
                        const auto ack = BuildHostEnetAckPacket(peer_id, out_session_id, ch, rseq,
                                                                recv_sent_time, MonotonicMs16());
                        sendto(sess->enet_sock, reinterpret_cast<const char*>(ack.data()),
                               static_cast<int>(ack.size()), 0, reinterpret_cast<const sockaddr*>(&peer_addr),
                               sizeof(peer_addr));
                    }
                    off += 4;
                } else if (cmd_num == 6 && off + 6 <= dg.size()) { // SEND_RELIABLE
                    const std::uint16_t dlen = ReadBe16(dg.data() + off + 4);
                    if (off + 6 + dlen > dg.size()) {
                        break;
                    }
                    if (need_ack && peer_connected) {
                        const auto ack = BuildHostEnetAckPacket(peer_id, out_session_id, ch, rseq,
                                                                recv_sent_time, MonotonicMs16());
                        sendto(sess->enet_sock, reinterpret_cast<const char*>(ack.data()),
                               static_cast<int>(ack.size()), 0, reinterpret_cast<const sockaddr*>(&peer_addr),
                               sizeof(peer_addr));
                    }
                    const auto payload = dg.subspan(off + 6, dlen);
                    HandleEncryptedControlPayload(sess, payload);
                    off += 6 + dlen;
                } else {
                    break;
                }
            }
        }
    }

    void HandleEncryptedControlPayload(ActiveSession* sess, std::span<const std::uint8_t> enc) {
        if (enc.size() < 24 || ReadLe16(enc.data()) != 0x0001u) {
            return;
        }
        const std::uint32_t seq = ReadLe32(enc.data() + 4);
        const auto tag = enc.subspan(8, 16);
        const auto ct = enc.subspan(24);
        std::array<std::uint8_t, 12> iv{};
        iv[0] = static_cast<std::uint8_t>(seq & 0xFFu);
        iv[1] = static_cast<std::uint8_t>((seq >> 8) & 0xFFu);
        iv[2] = static_cast<std::uint8_t>((seq >> 16) & 0xFFu);
        iv[3] = static_cast<std::uint8_t>((seq >> 24) & 0xFFu);
        iv[10] = 'C';
        iv[11] = 'C';

        std::vector<std::uint8_t> pt;
        if (!Aes128GcmDecrypt(sess->ri_key, iv, tag, ct, pt) || pt.size() < 4) {
            return;
        }
        const std::uint16_t ptype = ReadLe16(pt.data());
        const std::uint16_t plen = ReadLe16(pt.data() + 2);
        const std::span<const std::uint8_t> body(
            pt.data() + 4, std::min<std::size_t>(plen, pt.size() - 4));

        if (ptype == 0x0307u || ptype == 0x0302u) { // START_B or REQUEST_IDR_FRAME
            if (sess->video) {
                sess->video->RequestIdr();
            }
        } else if (ptype == 0x0E01u && body.size() >= 4) { // EMUDEN_SET_BITRATE (LE32 kbps; 0 = initial)
            const int req_kbps = static_cast<int>(ReadLe32(body.data()));
            const int clamped = req_kbps <= 0
                                    ? std::min(sess->initial_bitrate_kbps, config.max_bitrate_kbps)
                                    : std::clamp(req_kbps, 2000, config.max_bitrate_kbps);
            sess->bitrate_kbps = clamped;
            if (sess->video) {
                sess->video->SetTargetBitrateKbps(clamped);
            }
        } else if (ptype == 0x0E03u && body.size() >= 1) { // EMUDEN_SET_CURSOR_VISIBLE (U8 0=hidden, 1=visible)
            const bool visible = (body[0] != 0);
            if (sess->video) {
                sess->video->SetCursorHidden(!visible);
                if (visible) {
                    sess->video->NotifyMouseActivity();
                }
            }
        } else if (ptype == 0x0206u) { // INPUT_DATA
            bool is_mouse_pkt = false;
            if (body.size() >= 8) {
                const std::uint32_t inner_type = ReadLe32(body.data() + 4);
                if (inner_type == 0x00000005u || inner_type == 0x00000007u ||
                    inner_type == 0x00000008u || inner_type == 0x00000009u ||
                    inner_type == 0x0000000Au) {
                    is_mouse_pkt = true;
                    sess->mouse_packets.fetch_add(1, std::memory_order_relaxed);
                    if (sess->video) {
                        sess->video->SetCursorHidden(false);
                        sess->video->NotifyMouseActivity();
                    }
                } else if (inner_type == 0x55000001u) {
                    if (sess->video) {
                        sess->video->SetCursorHidden(true);
                    }
                } else if (inner_type == 0x0000000Cu) {
                    sess->gamepad_packets.fetch_add(1, std::memory_order_relaxed);
                }
            }
            if (sess->input) {
                sess->input->InjectInputPacket(body);
                if (is_mouse_pkt && sess->video) {
                    sess->video->UpdateObservedInputCursor(sess->input->LatestObservedCursor());
                }
            }
        }
    }

    std::string HandleRtspTransaction(std::string_view raw, const std::string& client_ip) {
        RtspServerRequest req;
        if (!ParseRtspRequest(raw, req)) {
            return "RTSP/1.0 400 Bad Request\r\nCSeq: 1\r\n\r\n";
        }
        std::lock_guard lock(session_mutex);
        if (!session) {
            return std::format("RTSP/1.0 404 Not Found\r\nCSeq: {}\r\n\r\n", req.cseq);
        }
        std::string effective_client_ip = client_ip;
        std::uint16_t punch_client_port = 0;
        bool has_emuden_client_ip = false;
        bool is_wan_client = false;
        const NetworkEndpoint rtsp_net = NetworkSnapshot();
        if (client_ip == "127.0.0.1" || client_ip == rtsp_net.ip) {
            if (const auto ip_it = req.headers.find("x-emuden-client-ip"); ip_it != req.headers.end()) {
                const std::string cand_ip = Trim(ip_it->second);
                in_addr parsed_ip{};
                if (!cand_ip.empty() && inet_pton(AF_INET, cand_ip.c_str(), &parsed_ip) == 1) {
                    const std::uint32_t host_ip = ntohl(parsed_ip.s_addr);
                    const bool is_priv = streaming::IsPrivateOrLoopbackIpv4(host_ip);
                    const bool is_authed_wan =
                        !is_priv && parent_bridge && parent_bridge->HasBridgedClientIp(cand_ip);
                    if (is_priv || is_authed_wan) {
                        effective_client_ip = cand_ip;
                        has_emuden_client_ip = true;
                        is_wan_client = is_authed_wan;
                    }
                }
            }
            if (const auto port_it = req.headers.find("x-emuden-client-port"); port_it != req.headers.end()) {
                const int p = std::atoi(port_it->second.c_str());
                if (p > 0 && p <= 65535) {
                    punch_client_port = static_cast<std::uint16_t>(p);
                }
            }
        }
        if (has_emuden_client_ip || session->client_ip.empty() ||
            (client_ip != "127.0.0.1" && client_ip != rtsp_net.ip)) {
            session->client_ip = effective_client_ip;
        } else {
            effective_client_ip = session->client_ip;
        }
        if (!is_wan_client && !effective_client_ip.empty()) {
            in_addr parsed_eff{};
            if (inet_pton(AF_INET, effective_client_ip.c_str(), &parsed_eff) == 1 &&
                !streaming::IsPrivateOrLoopbackIpv4(ntohl(parsed_eff.s_addr))) {
                is_wan_client = true;
            }
        }

        if (req.method == "OPTIONS") {
            return BuildRtspOkResponse(req.cseq, {{"Public", "OPTIONS, DESCRIBE, SETUP, ANNOUNCE, PLAY"}});
        }
        if (req.method == "DESCRIBE") {
            const std::uint16_t ap = session->audio ? session->audio->BoundPort() : 48000;
            const std::uint16_t vp = session->video ? session->video->BoundPort() : 47998;
            return BuildRtspOkResponse(req.cseq, {}, BuildRtspDescribeSdp(ap, vp));
        }
        if (req.method == "SETUP") {
            const std::string low_target = ToLower(req.target);
            if (low_target.find("audio") != std::string::npos) {
                if (!session->audio) {
                    session->audio = std::make_unique<AudioCapturePipeline>();
                    (void)session->audio->ReservePort(0, effective_client_ip, is_wan_client);
                }
                if (punch_client_port != 0) {
                    session->audio->SetClientEndpoint(effective_client_ip, punch_client_port);
                }
                const std::uint16_t port = session->audio->BoundPort();
                std::vector<std::pair<std::string, std::string>> hdrs = {
                    {"Session", session->rtsp_session_id},
                    {"Transport", std::format("unicast;server_port={}", port)},
                    {"X-SS-Ping-Payload", "454D5544454E4155"},
                };
                if (is_wan_client && session->audio->ExternalPort() != 0 && !session->audio->ExternalIp().empty()) {
                    hdrs.emplace_back("X-EmuDEN-Host-IP", session->audio->ExternalIp());
                    hdrs.emplace_back("X-EmuDEN-Host-Port", std::to_string(session->audio->ExternalPort()));
                }
                return BuildRtspOkResponse(req.cseq, hdrs);
            }
            if (low_target.find("video") != std::string::npos) {
                if (!session->video) {
                    session->video = std::make_unique<VideoCapturePipeline>();
                    (void)session->video->ReservePort(0, effective_client_ip, is_wan_client);
                }
                if (punch_client_port != 0) {
                    session->video->SetClientEndpoint(effective_client_ip, punch_client_port);
                }
                const std::uint16_t port = session->video->BoundPort();
                std::vector<std::pair<std::string, std::string>> hdrs = {
                    {"Session", session->rtsp_session_id},
                    {"Transport", std::format("unicast;server_port={}", port)},
                    {"X-SS-Ping-Payload", "454D5544454E5649"},
                };
                if (is_wan_client && session->video->ExternalPort() != 0 && !session->video->ExternalIp().empty()) {
                    hdrs.emplace_back("X-EmuDEN-Host-IP", session->video->ExternalIp());
                    hdrs.emplace_back("X-EmuDEN-Host-Port", std::to_string(session->video->ExternalPort()));
                }
                return BuildRtspOkResponse(req.cseq, hdrs);
            }
            // Control channel
            if (punch_client_port != 0 && !effective_client_ip.empty()) {
                {
                    std::lock_guard plock(session->punch_mutex);
                    session->punch_client_ip = effective_client_ip;
                    session->punch_client_control_port = punch_client_port;
                }
                if (session->enet_sock != INVALID_SOCKET) {
                    sockaddr_in punch_dst{};
                    punch_dst.sin_family = AF_INET;
                    punch_dst.sin_port = htons(punch_client_port);
                    if (inet_pton(AF_INET, effective_client_ip.c_str(), &punch_dst.sin_addr) == 1) {
                        sendto(session->enet_sock, streaming::kEmudenUdpPunchMagic.data(),
                               static_cast<int>(streaming::kEmudenUdpPunchMagic.size()), 0,
                               reinterpret_cast<const sockaddr*>(&punch_dst), sizeof(punch_dst));
                    }
                }
            }
            std::vector<std::pair<std::string, std::string>> ctrl_hdrs = {
                {"Session", session->rtsp_session_id},
                {"Transport", std::format("unicast;server_port={}", session->enet_port)},
                {"X-SS-Connect-Data", std::to_string(session->connect_data)},
            };
            if (is_wan_client && session->enet_external_port != 0 && !session->enet_external_ip.empty()) {
                ctrl_hdrs.emplace_back("X-EmuDEN-Host-IP", session->enet_external_ip);
                ctrl_hdrs.emplace_back("X-EmuDEN-Host-Port", std::to_string(session->enet_external_port));
            }
            return BuildRtspOkResponse(req.cseq, ctrl_hdrs);
        }
        if (req.method == "ANNOUNCE") {
            const RtspAnnounceParams sdp = ParseAnnounceSdp(req.body);
            session->width = sdp.width;
            session->height = sdp.height;
            session->fps = sdp.fps;
            session->codec = sdp.codec;
            session->bitrate_kbps = sdp.bitrate_kbps;
            session->fec_percentage = sdp.fec_percentage;
            session->packet_size = sdp.packet_size;
            session->audio_channels = sdp.audio_channels;
            session->hdr = sdp.hdr;
            return BuildRtspOkResponse(req.cseq, {{"Session", session->rtsp_session_id}});
        }
        if (req.method == "PLAY") {
            RtspAnnounceParams sdp;
            sdp.width = session->width;
            sdp.height = session->height;
            sdp.fps = session->fps;
            sdp.codec = session->codec;
            sdp.bitrate_kbps = session->bitrate_kbps;
            sdp.fec_percentage = session->fec_percentage;
            sdp.packet_size = session->packet_size;
            sdp.audio_channels = session->audio_channels;
            sdp.hdr = session->hdr;
            StartMediaPipelines(session.get(), sdp);
            return BuildRtspOkResponse(req.cseq, {{"Session", session->rtsp_session_id}});
        }
        return BuildRtspOkResponse(req.cseq);
    }

    void RunRtspLoop() {
        while (!stop_requested.load()) {
            if (rtsp_sock == INVALID_SOCKET) {
                break;
            }
            fd_set fds;
            FD_ZERO(&fds);
            FD_SET(rtsp_sock, &fds);
            timeval tv{0, 200000};
            if (select(0, &fds, nullptr, nullptr, &tv) <= 0) {
                continue;
            }
            sockaddr_in peer{};
            int plen = sizeof(peer);
            SOCKET c = accept(rtsp_sock, reinterpret_cast<sockaddr*>(&peer), &plen);
            if (c == INVALID_SOCKET) {
                continue;
            }
            char ip_buf[INET_ADDRSTRLEN]{};
            inet_ntop(AF_INET, &peer.sin_addr, ip_buf, sizeof(ip_buf));
            std::string ip_str(ip_buf);

            std::thread([this, c, ip = std::move(ip_str)] {
                struct Closer {
                    SOCKET s;
                    ~Closer() { closesocket(s); }
                } closer{c};
                DWORD tmo = 5000;
                setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tmo), sizeof(tmo));
                std::string buf;
                std::array<char, 4096> chunk{};
                while (buf.size() < 65536) {
                    const int n = recv(c, chunk.data(), static_cast<int>(chunk.size()), 0);
                    if (n <= 0) {
                        break;
                    }
                    buf.append(chunk.data(), static_cast<std::size_t>(n));
                    RtspServerRequest dummy;
                    if (ParseRtspRequest(buf, dummy)) {
                        const std::string resp = HandleRtspTransaction(buf, ip);
                        SendAllTcp(c, resp.data(), resp.size());
                        break;
                    }
                }
            }).detach();
        }
    }

    void RunMdnsResponderLoop() {
        auto join_mdns_on_ip = [](SOCKET sock_fd, std::uint32_t iface_ip_host) {
            if (sock_fd == INVALID_SOCKET) {
                return;
            }
            ip_mreq mreq{};
            mreq.imr_multiaddr.s_addr = htonl(0xE00000FBu); // 224.0.0.251
            mreq.imr_interface.s_addr =
                (iface_ip_host != 0 && iface_ip_host != 0x7F000001u) ? htonl(iface_ip_host) : htonl(INADDR_ANY);
            if (setsockopt(sock_fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, reinterpret_cast<const char*>(&mreq),
                           sizeof(mreq)) != 0 &&
                mreq.imr_interface.s_addr != htonl(INADDR_ANY)) {
                mreq.imr_interface.s_addr = htonl(INADDR_ANY);
                setsockopt(sock_fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, reinterpret_cast<const char*>(&mreq), sizeof(mreq));
            }
            if (iface_ip_host != 0 && iface_ip_host != 0x7F000001u) {
                in_addr iface{};
                iface.s_addr = htonl(iface_ip_host);
                setsockopt(sock_fd, IPPROTO_IP, IP_MULTICAST_IF, reinterpret_cast<const char*>(&iface), sizeof(iface));
            }
        };

        SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (s != INVALID_SOCKET) {
            int reuse = 1;
            setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));
            sockaddr_in bind_addr{};
            bind_addr.sin_family = AF_INET;
            bind_addr.sin_addr.s_addr = htonl(INADDR_ANY);
            bind_addr.sin_port = htons(5353);
            if (bind(s, reinterpret_cast<const sockaddr*>(&bind_addr), sizeof(bind_addr)) == 0) {
                join_mdns_on_ip(s, NetworkSnapshot().ip_host);
            }
        }

        // Dedicated EmuDEN LAN UDP discovery socket (works on Android even without MulticastLock/mDNS).
        SOCKET disc_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (disc_sock != INVALID_SOCKET) {
            int reuse = 1;
            int bcast = 1;
            setsockopt(disc_sock, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));
            setsockopt(disc_sock, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&bcast), sizeof(bcast));
            sockaddr_in daddr{};
            daddr.sin_family = AF_INET;
            daddr.sin_addr.s_addr = htonl(INADDR_ANY);
            daddr.sin_port = htons(kEmudenDiscoveryPort);
            if (bind(disc_sock, reinterpret_cast<const sockaddr*>(&daddr), sizeof(daddr)) != 0) {
                closesocket(disc_sock);
                disc_sock = INVALID_SOCKET;
            }
        }
        if (s == INVALID_SOCKET && disc_sock == INVALID_SOCKET) {
            return;
        }

        sockaddr_in mcast{};
        mcast.sin_family = AF_INET;
        mcast.sin_addr.s_addr = htonl(0xE00000FBu);
        mcast.sin_port = htons(5353);

        auto broadcast_announcement = [&](std::uint16_t tx_id, const sockaddr_in* unicast_to = nullptr) {
            if (s == INVALID_SOCKET) {
                return;
            }
            const NetworkEndpoint net = NetworkSnapshot();
            const auto pkt = BuildHostMdnsAnnouncement(
                config.host_name,
                net.ip_host,
                active_http_port,
                active_https_port,
                active_rom_port,
                vdisplay ? vdisplay->IsVirtualDisplayAvailable() : false,
                tx_id,
                config.auto_approve_lan_pin);
            if (unicast_to) {
                sendto(s, reinterpret_cast<const char*>(pkt.data()), static_cast<int>(pkt.size()), 0,
                       reinterpret_cast<const sockaddr*>(unicast_to), sizeof(*unicast_to));
            }
            sendto(s, reinterpret_cast<const char*>(pkt.data()), static_cast<int>(pkt.size()), 0,
                   reinterpret_cast<const sockaddr*>(&mcast), sizeof(mcast));
        };

        auto reply_direct_discovery = [&](const sockaddr_in& from) {
            if (disc_sock == INVALID_SOCKET) {
                return;
            }
            const NetworkEndpoint net = NetworkSnapshot();
            char ip_buf[64]{};
            inet_ntop(AF_INET, &from.sin_addr, ip_buf, sizeof(ip_buf));
            const bool allow_auto =
                config.auto_approve_lan_pin && IsSameLanOrPrivateIp(ip_buf, net.ip_host);
            const bool vd_ready = vdisplay && vdisplay->IsVirtualDisplayAvailable();
            const JsonValue payload = JsonObject({
                {"host_name", JsonString(config.host_name)},
                {"unique_id", JsonString(config.unique_id)},
                {"address", JsonString(net.ip)},
                {"http_port", JsonNumber(active_http_port)},
                {"https_port", JsonNumber(active_https_port)},
                {"rom_port", JsonNumber(active_rom_port)},
                {"is_emuden_host", JsonBool(true)},
                {"is_apollo", JsonBool(true)},
                {"virtual_display_ready", JsonBool(vd_ready)},
                {"auto_pair_lan", JsonBool(allow_auto)},
            });
            const std::string reply = std::string(kEmudenDiscoveryReplyPrefix) + WriteJson(payload);
            sendto(disc_sock, reply.data(), static_cast<int>(reply.size()), 0,
                   reinterpret_cast<const sockaddr*>(&from), sizeof(from));
        };

        broadcast_announcement(0);
        auto last_announce = std::chrono::steady_clock::now();
        std::array<std::uint8_t, 1500> rx{};
        while (!stop_requested.load()) {
            fd_set fds;
            FD_ZERO(&fds);
            if (s != INVALID_SOCKET) {
                FD_SET(s, &fds);
            }
            if (disc_sock != INVALID_SOCKET) {
                FD_SET(disc_sock, &fds);
            }
            timeval tv{0, 250000};
            if (select(0, &fds, nullptr, nullptr, &tv) > 0) {
                if (s != INVALID_SOCKET && FD_ISSET(s, &fds)) {
                    sockaddr_in from{};
                    int flen = sizeof(from);
                    const int n = recvfrom(s, reinterpret_cast<char*>(rx.data()), static_cast<int>(rx.size()), 0,
                                           reinterpret_cast<sockaddr*>(&from), &flen);
                    if (n > 0) {
                        std::uint16_t tx_id = 0;
                        if (IsRelevantMdnsQuery(
                                std::span<const std::uint8_t>(rx.data(), static_cast<std::size_t>(n)), tx_id)) {
                            broadcast_announcement(tx_id, &from);
                        }
                    }
                }
                if (disc_sock != INVALID_SOCKET && FD_ISSET(disc_sock, &fds)) {
                    sockaddr_in from{};
                    int flen = sizeof(from);
                    const int n = recvfrom(disc_sock, reinterpret_cast<char*>(rx.data()), static_cast<int>(rx.size()), 0,
                                           reinterpret_cast<sockaddr*>(&from), &flen);
                    if (n > 0) {
                        const std::string_view msg(reinterpret_cast<const char*>(rx.data()), static_cast<std::size_t>(n));
                        if (msg.starts_with(kEmudenDiscoveryMagic)) {
                            reply_direct_discovery(from);
                        }
                    }
                }
            }
            if (mdns_refresh_requested.exchange(false, std::memory_order_acq_rel)) {
                join_mdns_on_ip(s, NetworkSnapshot().ip_host);
                broadcast_announcement(0);
                last_announce = std::chrono::steady_clock::now();
            }
            const auto now = std::chrono::steady_clock::now();
            if (now - last_announce >= std::chrono::seconds(15)) {
                broadcast_announcement(0);
                last_announce = now;
            }
        }
        if (s != INVALID_SOCKET) {
            closesocket(s);
        }
        if (disc_sock != INVALID_SOCKET) {
            closesocket(disc_sock);
        }
    }

    std::string BuildStatusJsonString() const {
        const auto pending = pairing ? pairing->PendingStatus() : PendingPairStatus{};
        const auto paired_list = pairing ? pairing->PairedClients() : std::vector<PairedClient>{};
        const std::size_t rom_count = rom_server ? rom_server->CatalogCount() : 0;
        const std::size_t steam_count = [&] {
            std::size_t c = 0;
            for (const HostAppEntry& a : AppCatalogSnapshot()) {
                if (a.is_steam && !a.is_big_picture) {
                    ++c;
                }
            }
            return c;
        }();
        std::string active_app;
        std::string active_client;
        bool streaming_now = false;
        double enc_fps = 0.0;
        VideoPipelineStats vstats;
        int s_width = 0;
        int s_height = 0;
        int s_fps = 0;
        std::uint64_t m_pkts = 0;
        std::uint64_t g_pkts = 0;
        {
            std::lock_guard lock(const_cast<std::mutex&>(session_mutex));
            if (session && session->active.load()) {
                streaming_now = true;
                active_app = session->app.title;
                active_client = session->client_ip;
                s_width = session->width;
                s_height = session->height;
                s_fps = session->fps;
                m_pkts = session->mouse_packets.load(std::memory_order_relaxed);
                g_pkts = session->gamepad_packets.load(std::memory_order_relaxed);
                if (session->video) {
                    vstats = session->video->Stats();
                    enc_fps = vstats.encoded_fps;
                }
            }
        }
        const NetworkEndpoint net = NetworkSnapshot();
        const JsonValue root = JsonObject({
            {"running", JsonBool(!stop_requested.load())},
            {"host_version", JsonString(
#ifdef DEN_HOST_VERSION
                DEN_HOST_VERSION
#else
                "0.1.0"
#endif
                )},
            {"protocol_version", JsonNumber(
#ifdef DEN_HOST_PROTOCOL_VERSION
                DEN_HOST_PROTOCOL_VERSION
#else
                1
#endif
                )},
            {"worker_elevated", JsonBool(IsCurrentProcessElevated())},
            {"host_name", JsonString(config.host_name)},
            {"unique_id", JsonString(config.unique_id)},
            {"local_ip", JsonString(net.ip)},
            {"http_port", JsonNumber(active_http_port)},
            {"https_port", JsonNumber(active_https_port)},
            {"rtsp_port", JsonNumber(active_rtsp_port)},
            {"rom_port", JsonNumber(active_rom_port)},
            {"gpu_name", JsonString(hw_probe.gpu_name)},
            {"gpu_vram_mb", JsonNumber(static_cast<double>(hw_probe.gpu_vram_mb))},
            {"hw_av1", JsonBool(hw_probe.hw_av1)},
            {"hw_hevc", JsonBool(hw_probe.hw_hevc)},
            {"hw_h264", JsonBool(hw_probe.hw_h264)},
            {"link_speed_mbps", JsonNumber(static_cast<double>(hw_probe.link_speed_mbps))},
            {"virtual_display_ready", JsonBool(hw_probe.virtual_display_ready)},
            {"optimal_summary", JsonString(optimal.summary)},
            {"preferred_codec", JsonString(config.preferred_codec)},
            {"mute_host_audio", JsonBool(config.mute_host_audio)},
            {"host_audio_mode", JsonString(audio_silencer ? audio_silencer->ActiveMode() : "none")},
            {"host_audio_muted", JsonBool(audio_silencer && audio_silencer->IsLocalAudioMuted())},
            {"max_bitrate_kbps", JsonNumber(config.max_bitrate_kbps)},
            {"target_fps_cap", JsonNumber(config.target_fps_cap)},
            {"paired_clients", JsonNumber(static_cast<double>(paired_list.size()))},
            {"steam_games", JsonNumber(static_cast<double>(steam_count))},
            {"lan_roms", JsonNumber(static_cast<double>(rom_count))},
            {"streaming", JsonBool(streaming_now)},
            {"active_app", JsonString(active_app)},
            {"active_client", JsonString(active_client)},
            {"encoded_fps", JsonNumber(enc_fps)},
            {"unique_fps", JsonNumber(vstats.unique_fps)},
            {"frames_encoded", JsonNumber(static_cast<double>(vstats.frames_encoded))},
            {"unique_frames_captured", JsonNumber(static_cast<double>(vstats.unique_frames_captured))},
            {"duplicate_frames_encoded", JsonNumber(static_cast<double>(vstats.duplicate_frames_encoded))},
            {"accumulated_frames_dropped", JsonNumber(static_cast<double>(vstats.accumulated_frames_dropped))},
            {"sender_queue_dropped", JsonNumber(static_cast<double>(vstats.sender_queue_dropped))},
            {"too_soon_dropped", JsonNumber(static_cast<double>(vstats.too_soon_dropped))},
            {"encode_overwritten_dropped", JsonNumber(static_cast<double>(vstats.encode_overwritten_dropped))},
            {"encode_slot_busy_dropped", JsonNumber(static_cast<double>(vstats.encode_slot_busy_dropped))},
            {"encode_failed", JsonNumber(static_cast<double>(vstats.encode_failed))},
            {"avg_capture_ms", JsonNumber(vstats.avg_capture_ms)},
            {"avg_encode_ms", JsonNumber(vstats.avg_encode_ms)},
            {"last_nvenc_status", JsonNumber(vstats.last_nvenc_status)},
            {"packets_sent", JsonNumber(static_cast<double>(vstats.packets_sent))},
            {"active_codec", JsonString(vstats.active_codec)},
            {"encoder_backend", JsonString(vstats.encoder_backend)},
            {"client_video_ping", JsonBool(vstats.client_ping_received)},
            {"uses_d3d_input", JsonBool(vstats.uses_d3d_input)},
            {"stream_bitrate_kbps", JsonNumber(vstats.bitrate_kbps)},
            {"stream_fec_percentage", JsonNumber(vstats.fec_percentage)},
            {"capture_gdi", JsonString(vstats.capture_gdi)},
            {"stream_width", JsonNumber(s_width)},
            {"stream_height", JsonNumber(s_height)},
            {"stream_fps", JsonNumber(s_fps)},
            {"mouse_packets", JsonNumber(static_cast<double>(m_pkts))},
            {"gamepad_packets", JsonNumber(static_cast<double>(g_pkts))},
            {"cursor_visible", JsonBool(vstats.cursor_visible)},
            {"cursor_x", JsonNumber(vstats.cursor_x)},
            {"cursor_y", JsonNumber(vstats.cursor_y)},
            {"video_error", JsonString(vstats.last_error)},
            {"pending_pair", JsonObject({
                {"active", JsonBool(pending.active)},
                {"unique_id", JsonString(pending.unique_id)},
                {"client_address", JsonString(pending.client_address)},
            })},
            {"parent_lan_subnets",
             [&] {
                 JsonValue arr;
                 arr.kind = JsonValue::Kind::Array;
                 if (parent_bridge) {
                     for (const std::string& sub : parent_bridge->ParentSubnets()) {
                         arr.items.push_back(JsonString(sub));
                     }
                 }
                 return arr;
             }()},
            {"bridged_clients",
             [&] {
                 JsonValue arr;
                 arr.kind = JsonValue::Kind::Array;
                 if (parent_bridge) {
                     for (const BridgedClientStatus& c : parent_bridge->BridgedClients()) {
                         arr.items.push_back(JsonObject({
                             {"client_ip", JsonString(c.client_ip)},
                             {"bridge_port", JsonNumber(c.bridge_port)},
                             {"connected", JsonBool(c.connected)},
                             {"is_wan", JsonBool(c.is_wan)},
                         }));
                     }
                 }
                 return arr;
             }()},
            {"internet_streaming",
             [&] {
                 const WanRendezvousStatus ws = parent_bridge ? parent_bridge->WanStatus() : WanRendezvousStatus{};
                 return JsonObject({
                     {"enabled", JsonBool(ws.enabled)},
                     {"gdrive_ready", JsonBool(ws.gdrive_ready)},
                     {"published", JsonBool(ws.published)},
                     {"wan_ip", JsonString(ws.wan_ip)},
                     {"wan_port", JsonNumber(ws.wan_port)},
                     {"wan_port_upnp", JsonNumber(ws.wan_port_upnp)},
                     {"nat_type", JsonString(ws.nat_type)},
                     {"wan_clients", JsonNumber(ws.wan_clients)},
                     {"last_error", JsonString(ws.last_error)},
                 });
             }()},
        });
        return WriteJson(root) + "\n";
    }

    void WriteStatusFile() const {
        if (user_data_dir.empty()) {
            return;
        }
        std::error_code ec;
        std::filesystem::create_directories(HostDir(user_data_dir), ec);
        (void)WriteFileAtomic(HostStatusPath(user_data_dir), BuildStatusJsonString());
    }

    void StopAll() {
        stop_requested.store(true);
        EndActiveStreamSession();
        if (audio_silencer) {
            audio_silencer->RestoreLocalPlayback();
            audio_silencer.reset();
        }
        if (parent_bridge) {
            parent_bridge->Stop();
            parent_bridge.reset();
        }
        if (pairing) {
            pairing->CancelPendingPairing();
        }
        if (rtsp_sock != INVALID_SOCKET) {
            closesocket(rtsp_sock);
            rtsp_sock = INVALID_SOCKET;
        }
        if (http_srv) http_srv->Stop();
        if (https_srv) https_srv->Stop();
        if (rom_server) rom_server->Stop();
        if (mdns_thread.joinable()) mdns_thread.join();
        if (rtsp_thread.joinable()) rtsp_thread.join();
        if (watchdog_thread.joinable()) watchdog_thread.join();
        WriteStatusFile();
    }
};

HostServer::HostServer(std::filesystem::path user_data_dir)
    : impl_(std::make_unique<Impl>(std::move(user_data_dir))) {}

HostServer::~HostServer() {
    Stop();
}

Status HostServer::Start() {
    Stop();
    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);

    impl_->stop_requested.store(false);
    impl_->config = LoadOrCreateHostConfig(impl_->user_data_dir);
    impl_->hw_probe = ProbeHostHardware();
    impl_->optimal = ComputeOptimalHostProfile(impl_->hw_probe);
    if (impl_->config.auto_optimize) {
        ApplyOptimalSettingsToConfig(impl_->hw_probe, impl_->optimal, impl_->config);
        (void)SaveHostConfig(impl_->user_data_dir, impl_->config);
    }

    {
        std::string init_mac;
        std::uint32_t init_ip_host = 0x7F000001u;
        const std::string init_ip = DetectPrimaryLanIpAndMac(init_mac, init_ip_host);
        std::lock_guard lock(impl_->network_mutex);
        impl_->local_ip = init_ip;
        impl_->local_mac = init_mac;
        impl_->local_ip_host = init_ip_host;
    }

    impl_->vdisplay = std::make_unique<VirtualDisplayManager>(
        impl_->user_data_dir.empty() ? std::filesystem::path{} : (HostDir(impl_->user_data_dir) / "display_backup.json"));
    impl_->vdisplay->RecoverStaleBackupIfNeeded();

    impl_->audio_silencer = std::make_unique<HostAudioSilencer>(
        impl_->user_data_dir.empty() ? std::filesystem::path{} : (HostDir(impl_->user_data_dir) / "audio_backup.json"));
    impl_->audio_silencer->RecoverStaleBackupIfNeeded();

    impl_->pairing = std::make_unique<PairingStore>(HostDir(impl_->user_data_dir));
    if (const Status st = impl_->pairing->Initialize(); !st.ok) {
        return st;
    }

    impl_->RefreshAppCatalog();

    // 1. Start LAN ROM HTTP server
    impl_->rom_server = std::make_unique<LanRomServer>(
        impl_->user_data_dir, impl_->config.host_name, impl_->config.unique_id);
    if (impl_->config.serve_lan_roms) {
        if (!impl_->rom_server->Start(impl_->config.preferred_rom_port).ok) {
            (void)impl_->rom_server->Start(0);
        }
        impl_->active_rom_port = impl_->rom_server->Port();
    }

    // 2. Bind RTSP server (prefer config port, fallback to 48020 or ephemeral so Apollo never conflicts)
    SOCKET rsock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (rsock == INVALID_SOCKET) {
        return Status::Fail("Failed creating RTSP socket.");
    }
    int opt = 1;
    setsockopt(rsock, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&opt), sizeof(opt));
    auto try_bind_rtsp = [&](std::uint16_t p) -> bool {
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_ANY);
        a.sin_port = htons(p);
        return bind(rsock, reinterpret_cast<const sockaddr*>(&a), sizeof(a)) == 0 && listen(rsock, 16) == 0;
    };
    if (!try_bind_rtsp(impl_->config.preferred_rtsp_port) && !try_bind_rtsp(48020) && !try_bind_rtsp(0)) {
        closesocket(rsock);
        return Status::Fail("Failed binding RTSP port.");
    }
    sockaddr_in rb{};
    int rlen = sizeof(rb);
    getsockname(rsock, reinterpret_cast<sockaddr*>(&rb), &rlen);
    impl_->rtsp_sock = rsock;
    impl_->active_rtsp_port = ntohs(rb.sin_port);

    // 3. Start HTTPS SChannel mTLS server (/applist, /appasset, /launch, /resume, /cancel, /pair?phrase=pairchallenge)
    impl_->https_srv = std::make_unique<WinHttpServer>();
    auto https_handler = [this](const HttpServerRequest& req) -> HttpServerResponse {
        const auto params = ParseQueryString(req.query);
        auto get = [&](std::string_view k) -> std::string {
            const auto it = params.find(std::string(k));
            return it != params.end() ? it->second : std::string();
        };
        const std::string uid = get("uniqueid");

        if (req.path == "/pair") {
            const auto pair_net = impl_->NetworkSnapshot();
            const bool allow_auto =
                impl_->config.auto_approve_lan_pin && IsSameLanOrPrivateIp(req.client_address, pair_net.ip_host);
            const std::string xml = impl_->pairing->HandlePairRequest(params, req.client_address, true, allow_auto);
            impl_->WriteStatusFile();
            return HttpServerResponse::Text(200, "application/xml", xml);
        }

        if (!impl_->pairing->IsClientPaired(uid, req.client_cert_fingerprint)) {
            return HttpServerResponse::Text(
                401, "application/xml",
                "<?xml version=\"1.0\" encoding=\"utf-8\"?><root status_code=\"401\" status_message=\"Unauthorized\"/>");
        }

        if (req.path == "/applist") {
            impl_->RefreshAppCatalog();
            const std::vector<HostAppEntry> apps = impl_->AppCatalogSnapshot();
            return HttpServerResponse::Text(200, "application/xml", FormatAppListXml(apps));
        }

        if (req.path == "/appasset") {
            const int app_id = std::atoi(get("appid").c_str());
            for (const HostAppEntry& app : impl_->AppCatalogSnapshot()) {
                if (app.id == app_id) {
                    std::filesystem::path cover = app.cover_path;
                    if (cover.empty() && !app.steam_appid.empty() && impl_->steam_root) {
                        cover = FindSteamCoverArt(*impl_->steam_root, app.steam_appid);
                    }
                    if (!cover.empty()) {
                        if (const auto bytes = ReadBinaryFile(cover)) {
                            const bool is_png = bytes->size() >= 8 && (*bytes)[0] == 0x89 && (*bytes)[1] == 'P' &&
                                                (*bytes)[2] == 'N' && (*bytes)[3] == 'G';
                            return HttpServerResponse::Bytes(200, is_png ? "image/png" : "image/jpeg", *bytes);
                        }
                    }
                    break;
                }
            }
            return HttpServerResponse::Text(404, "text/plain", "Asset not found");
        }

        if (req.path == "/launch" || req.path == "/resume") {
            const int app_id = std::atoi(get("appid").c_str());
            const auto apps = impl_->AppCatalogSnapshot();
            HostAppEntry chosen;
            for (const HostAppEntry& a : apps) {
                if (a.id == app_id) {
                    chosen = a;
                    break;
                }
            }
            if (chosen.id == 0 && !apps.empty()) {
                chosen = apps.front();
            }

            const bool use_vd = get("virtualDisplay") != "0" && impl_->config.isolate_virtual_display;
            const std::string rikey_hex = get("rikey");
            const std::uint32_t rikeyid = static_cast<std::uint32_t>(std::strtoul(get("rikeyid").c_str(), nullptr, 10));

            impl_->EndActiveStreamSession();
            auto sess = std::make_unique<Impl::ActiveSession>();
            sess->app_id = chosen.id;
            sess->app = chosen;
            sess->active.store(true);
            sess->width = std::clamp(std::atoi(get("mode").c_str()), 640, 3840);
            if (const std::string m = get("mode"); !m.empty()) {
                // mode=WxHxFPS
                const auto x1 = m.find('x');
                const auto x2 = x1 == std::string::npos ? std::string::npos : m.find('x', x1 + 1);
                if (x1 != std::string::npos) {
                    sess->width = std::clamp(std::atoi(m.substr(0, x1).c_str()), 640, 3840);
                    if (x2 != std::string::npos) {
                        sess->height = std::clamp(std::atoi(m.substr(x1 + 1, x2 - x1 - 1).c_str()), 480, 2160);
                        sess->fps = std::clamp(std::atoi(m.substr(x2 + 1).c_str()), 30, 240);
                    }
                }
            }
            sess->hdr = get("hdrMode") == "1";
            sess->use_virtual_display = use_vd;
            sess->mute_host_audio = impl_->config.mute_host_audio && get("localAudioPlayMode") != "1";
            sess->ri_key_id = rikeyid;
            if (auto rk = streaming::HexToBytes(rikey_hex); rk && rk->size() >= 16) {
                std::memcpy(sess->ri_key.data(), rk->data(), 16);
            }
            sess->rtsp_session_id = std::format("EMUDEN{:08X}", rikeyid);
            sess->client_ip = req.client_address;
            sess->connect_data = 0x454D5501u;

            // Bind ENet UDP control socket
            SOCKET cs = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
            if (cs == INVALID_SOCKET) {
                return HttpServerResponse::Text(
                    500, "application/xml",
                    "<?xml version=\"1.0\" encoding=\"utf-8\"?><root status_code=\"500\" status_message=\"Control socket error\"/>");
            }
            sockaddr_in ca{};
            ca.sin_family = AF_INET;
            ca.sin_addr.s_addr = htonl(INADDR_ANY);
            ca.sin_port = htons(0);
            bind(cs, reinterpret_cast<const sockaddr*>(&ca), sizeof(ca));
            int clen = sizeof(ca);
            getsockname(cs, reinterpret_cast<sockaddr*>(&ca), &clen);
            sess->enet_sock = cs;
            sess->enet_port = ntohs(ca.sin_port);
            if (impl_->parent_bridge && impl_->parent_bridge->HasAnyWanClient()) {
                if (auto stun = ProbeStunOnWinSocket(static_cast<std::uintptr_t>(cs), 350); stun && stun->ok) {
                    sess->enet_external_ip = stun->mapped.ip_string;
                    sess->enet_external_port = stun->mapped.port;
                }
            }
            Impl::ActiveSession* raw_sess = sess.get();
            {
                std::lock_guard lock(impl_->session_mutex);
                impl_->session = std::move(sess);
            }
            raw_sess->enet_thread = std::thread([this, raw_sess] { impl_->RunEnetControlLoop(raw_sess); });

            const std::string rtsp_url =
                std::format("rtsp://{}:{}/", impl_->NetworkSnapshot().ip, impl_->active_rtsp_port);
            const std::string tag = (req.path == "/resume") ? "resume" : "gamesession";
            const std::string xml = std::format(
                "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
                "<root status_code=\"200\">\n"
                "  <{}>1</{}>\n"
                "  <sessionUrl0>{}</sessionUrl0>\n"
                "</root>\n",
                tag, tag, rtsp_url);
            impl_->WriteStatusFile();
            return HttpServerResponse::Text(200, "application/xml", xml);
        }

        if (req.path == "/cancel") {
            impl_->EndActiveStreamSession();
            impl_->WriteStatusFile();
            return HttpServerResponse::Text(
                200, "application/xml",
                "<?xml version=\"1.0\" encoding=\"utf-8\"?><root status_code=\"200\"><cancel>1</cancel></root>\n");
        }

        return HttpServerResponse::Text(404, "text/plain", "Unknown HTTPS endpoint");
    };

    if (!impl_->https_srv->Start(impl_->config.preferred_https_port, true,
                                 impl_->pairing->Identity().cert_pem,
                                 impl_->pairing->Identity().key_pem,
                                 https_handler).ok) {
        if (!impl_->https_srv->Start(47964, true,
                                     impl_->pairing->Identity().cert_pem,
                                     impl_->pairing->Identity().key_pem,
                                     https_handler).ok) {
            const Status st = impl_->https_srv->Start(0, true,
                                                      impl_->pairing->Identity().cert_pem,
                                                      impl_->pairing->Identity().key_pem,
                                                      https_handler);
            if (!st.ok) {
                return st;
            }
        }
    }
    impl_->active_https_port = impl_->https_srv->Port();

    // 4. Start plain HTTP server (/serverinfo, /pair, /unpair, /emuden/*)
    impl_->http_srv = std::make_unique<WinHttpServer>();
    auto http_handler = [this](const HttpServerRequest& req) -> HttpServerResponse {
        const auto params = ParseQueryString(req.query);
        auto get = [&](std::string_view k) -> std::string {
            const auto it = params.find(std::string(k));
            return it != params.end() ? it->second : std::string();
        };

        if (req.path == "/serverinfo") {
            const auto snet = impl_->NetworkSnapshot();
            ServerInfoParams p;
            p.hostname = impl_->config.host_name;
            p.unique_id = impl_->config.unique_id;
            p.mac = snet.mac;
            p.https_port = impl_->active_https_port;
            p.rom_port = impl_->active_rom_port;
            p.local_ip = req.client_address == "127.0.0.1" ? "127.0.0.1" : snet.ip;
            p.paired = impl_->pairing->IsClientPaired(get("uniqueid"));
            p.hw_av1 = impl_->hw_probe.hw_av1;
            p.hw_hevc = impl_->hw_probe.hw_hevc;
            p.hdr = impl_->hw_probe.hw_av1 || impl_->hw_probe.hw_hevc;
            p.virtual_display_capable = impl_->vdisplay && impl_->vdisplay->IsVirtualDisplayAvailable();
            p.gpu_name = impl_->hw_probe.gpu_name;
            p.optimal_summary = impl_->optimal.summary;
            p.max_fps = impl_->config.target_fps_cap;
            p.auto_pair_lan =
                impl_->config.auto_approve_lan_pin && IsSameLanOrPrivateIp(req.client_address, snet.ip_host);
#ifdef DEN_HOST_VERSION
            p.host_version = DEN_HOST_VERSION;
#else
            p.host_version = "0.1.0";
#endif
#ifdef DEN_HOST_PROTOCOL_VERSION
            p.protocol_version = DEN_HOST_PROTOCOL_VERSION;
#else
            p.protocol_version = 1;
#endif
            {
                std::lock_guard lock(impl_->session_mutex);
                if (impl_->session && impl_->session->active.load()) {
                    p.current_game_id = impl_->session->app_id;
                }
            }
            return HttpServerResponse::Text(200, "application/xml", BuildServerInfoXml(p));
        }

        if (req.path == "/pair") {
            impl_->WriteStatusFile();
            const auto pnet = impl_->NetworkSnapshot();
            const bool allow_auto =
                impl_->config.auto_approve_lan_pin && IsSameLanOrPrivateIp(req.client_address, pnet.ip_host);
            const std::string xml = impl_->pairing->HandlePairRequest(params, req.client_address, false, allow_auto);
            impl_->WriteStatusFile();
            return HttpServerResponse::Text(200, "application/xml", xml);
        }

        if (req.path == "/unpair") {
            const std::string xml = impl_->pairing->HandleUnpair(get("uniqueid"));
            impl_->WriteStatusFile();
            return HttpServerResponse::Text(200, "application/xml", xml);
        }

        // Localhost-only management API for EmuDEN UI & emuden-host CLI
        if (IsLocalhostIp(req.client_address)) {
            if (req.path == "/emuden/status") {
                return HttpServerResponse::Text(200, "application/json", impl_->BuildStatusJsonString());
            }
            if (req.path == "/emuden/pin") {
                const Status st = SubmitPairingPin(get("pin"));
                impl_->WriteStatusFile();
                return HttpServerResponse::Text(
                    st.ok ? 200 : 400,
                    "application/json",
                    WriteJson(JsonObject({{"ok", JsonBool(st.ok)}, {"error", JsonString(st.error)}})));
            }
            if (req.path == "/emuden/optimize") {
                RunAutoOptimize();
                return HttpServerResponse::Text(200, "application/json", impl_->BuildStatusJsonString());
            }
            if (req.path == "/emuden/rescan") {
                impl_->RefreshAppCatalog();
                if (impl_->rom_server) {
                    impl_->rom_server->RefreshCatalog();
                }
                impl_->WriteStatusFile();
                return HttpServerResponse::Text(200, "application/json", impl_->BuildStatusJsonString());
            }
            if (req.path == "/emuden/restart") {
                auto cb = impl_->restart_callback;
                if (cb) {
                    std::thread([cb = std::move(cb)] {
                        std::this_thread::sleep_for(std::chrono::milliseconds(50));
                        cb();
                    }).detach();
                }
                return HttpServerResponse::Text(
                    200, "application/json",
                    WriteJson(JsonObject({{"ok", JsonBool(static_cast<bool>(impl_->restart_callback))}})));
            }
        }

        return HttpServerResponse::Text(404, "text/plain", "Unknown endpoint");
    };

    std::uint16_t try_http = impl_->config.preferred_http_port;
    if (!impl_->http_srv->Start(try_http, false, {}, {}, http_handler).ok) {
        if (!impl_->http_srv->Start(47969, false, {}, {}, http_handler).ok) {
            const Status st = impl_->http_srv->Start(0, false, {}, {}, http_handler);
            if (!st.ok) {
                return st;
            }
        }
    }
    impl_->active_http_port = impl_->http_srv->Port();

    http_port_.store(impl_->active_http_port);
    https_port_.store(impl_->active_https_port);
    rtsp_port_.store(impl_->active_rtsp_port);
    rom_port_.store(impl_->active_rom_port);

    impl_->rtsp_thread = std::thread(&Impl::RunRtspLoop, impl_.get());
    impl_->mdns_thread = std::thread(&Impl::RunMdnsResponderLoop, impl_.get());
    if (impl_->config.enable_parent_lan_bridge || impl_->config.enable_internet_streaming) {
        impl_->parent_bridge = std::make_unique<ParentLanBridge>();
        impl_->parent_bridge->ConfigureInternetRendezvous(impl_->user_data_dir,
                                                          impl_->config.enable_internet_streaming);
        impl_->parent_bridge->Start(impl_->BuildBridgeAdvertisement(), impl_->config.extra_parent_subnets,
                                    impl_->config.enable_parent_lan_bridge);
    }
    impl_->watchdog_thread = std::thread([this] {
        while (!impl_->stop_requested.load()) {
            impl_->RefreshNetworkEndpointIfChanged();
            impl_->WriteStatusFile();
            for (int i = 0; i < 20 && !impl_->stop_requested.load(); ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
        }
    });

    running_.store(true);
    impl_->WriteStatusFile();
    log::Info("host", "EmuDEN Host running (ip={}, http={}, https={}, rtsp={}, rom={}, gpu='{}')",
              impl_->NetworkSnapshot().ip, impl_->active_http_port, impl_->active_https_port,
              impl_->active_rtsp_port, impl_->active_rom_port, impl_->hw_probe.gpu_name);
    return {};
}

int SelectPrimaryLanAdapterIndex(std::span<const LanAdapterCandidate> candidates) {
    int best_idx = -1;
    int best_score = -100000;
    for (std::size_t i = 0; i < candidates.size(); ++i) {
        const int score = ScoreLanAdapterCandidate(candidates[i]);
        if (score > best_score) {
            best_score = score;
            best_idx = static_cast<int>(i);
        }
    }
    return best_score <= -50000 ? -1 : best_idx;
}

void HostServer::Stop() {
    if (impl_) {
        impl_->StopAll();
    }
    running_.store(false);
    http_port_.store(0);
    https_port_.store(0);
    rtsp_port_.store(0);
    rom_port_.store(0);
}

std::string HostServer::StatusJson() const {
    return impl_ ? impl_->BuildStatusJsonString() : "{}\n";
}

Status HostServer::SubmitPairingPin(std::string_view pin) {
    if (!impl_ || !impl_->pairing) {
        return Status::Fail("Pairing store not initialized.");
    }
    const Status st = impl_->pairing->SubmitPin(pin);
    impl_->WriteStatusFile();
    return st;
}

void HostServer::RunAutoOptimize() {
    if (!impl_) {
        return;
    }
    impl_->config.auto_optimize = true;
    impl_->hw_probe = ProbeHostHardware();
    impl_->optimal = ComputeOptimalHostProfile(impl_->hw_probe);
    ApplyOptimalSettingsToConfig(impl_->hw_probe, impl_->optimal, impl_->config);
    (void)SaveHostConfig(impl_->user_data_dir, impl_->config);
    impl_->WriteStatusFile();
}

void HostServer::SetRestartCallback(std::function<void()> callback) {
    if (impl_) {
        impl_->restart_callback = std::move(callback);
    }
}

const HostConfig& HostServer::Config() const {
    return impl_->config;
}

const HostHardwareProbe& HostServer::HardwareProbe() const {
    return impl_->hw_probe;
}

const HostOptimalProfile& HostServer::OptimalProfile() const {
    return impl_->optimal;
}

} // namespace den::host
