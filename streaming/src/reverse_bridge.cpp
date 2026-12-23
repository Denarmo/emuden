// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "den/streaming/reverse_bridge.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <format>
#include <map>
#include <utility>

#include "den/base/files.h"
#include "den/base/hash.h"
#include "den/base/json.h"
#include "den/base/log.h"
#include "den/platform/device.h"
#include "den/platform/pal.h"
#include "den/streaming/gdrive_rendezvous.h"
#include "den/streaming/stun.h"
#include "den/streaming/udp_reliable.h"

namespace den::streaming {

namespace {

void AppendBe32(std::vector<std::uint8_t>& out, std::uint32_t v) {
    out.push_back(static_cast<std::uint8_t>((v >> 24) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 16) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>(v & 0xFFu));
}

void AppendBe64(std::vector<std::uint8_t>& out, std::uint64_t v) {
    for (int shift = 56; shift >= 0; shift -= 8) {
        out.push_back(static_cast<std::uint8_t>((v >> shift) & 0xFFu));
    }
}

std::uint32_t ReadBe32(const std::uint8_t* p) {
    return (static_cast<std::uint32_t>(p[0]) << 24) |
           (static_cast<std::uint32_t>(p[1]) << 16) |
           (static_cast<std::uint32_t>(p[2]) << 8) |
           static_cast<std::uint32_t>(p[3]);
}

std::uint64_t ReadBe64(const std::uint8_t* p) {
    std::uint64_t v = 0;
    for (int i = 0; i < 8; ++i) {
        v = (v << 8) | p[i];
    }
    return v;
}

std::uint64_t SteadyNowUs() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

bool ValidFrameType(std::uint8_t raw) {
    return raw >= static_cast<std::uint8_t>(BridgeFrameType::Hello) &&
           raw <= static_cast<std::uint8_t>(BridgeFrameType::Window);
}

struct BridgedHostAnnouncement {
    std::string host_name;
    std::string unique_id;
    std::string address;
    std::string client_observed_ip;
    std::string wan_token;
    std::uint16_t http_port = 0;
    std::uint16_t https_port = 0;
    std::uint16_t rtsp_port = 0;
    std::uint16_t rom_port = 0;
    std::uint32_t session_id = 0;
    bool is_emuden_host = true;
    bool is_apollo = true;
    bool virtual_display_ready = false;
    bool auto_pair_lan = true;
    bool is_wan = false;
};

std::optional<BridgedHostAnnouncement> ParseAnnouncementJson(std::string_view text) {
    const std::optional<JsonValue> parsed = ParseJson(text);
    if (!parsed || parsed->kind != JsonValue::Kind::Object) {
        return std::nullopt;
    }
    auto u16val = [&](std::string_view key, std::uint16_t fb) -> std::uint16_t {
        const JsonValue* v = parsed->Find(key);
        if (!v || v->kind != JsonValue::Kind::Number) {
            return fb;
        }
        const int n = static_cast<int>(v->number);
        return (n > 0 && n <= 65535) ? static_cast<std::uint16_t>(n) : fb;
    };
    auto u32val = [&](std::string_view key, std::uint32_t fb) -> std::uint32_t {
        const JsonValue* v = parsed->Find(key);
        if (!v || v->kind != JsonValue::Kind::Number || v->number < 0.0) {
            return fb;
        }
        return static_cast<std::uint32_t>(v->number);
    };
    auto bval = [&](std::string_view key, bool fb) -> bool {
        const JsonValue* v = parsed->Find(key);
        return (v && v->kind == JsonValue::Kind::Bool) ? v->boolean : fb;
    };

    BridgedHostAnnouncement a;
    a.host_name = Trim(parsed->String("host_name"));
    a.unique_id = Trim(parsed->String("unique_id"));
    a.address = Trim(parsed->String("address"));
    a.client_observed_ip = Trim(parsed->String("client_observed_ip"));
    a.wan_token = Trim(parsed->String("wan_token"));
    a.http_port = u16val("http_port", 47989);
    a.https_port = u16val("https_port", 47984);
    a.rtsp_port = u16val("rtsp_port", 48010);
    a.rom_port = u16val("rom_port", 0);
    a.session_id = u32val("session_id", 0);
    a.is_emuden_host = bval("is_emuden_host", true);
    a.is_apollo = bval("is_apollo", true);
    a.virtual_display_ready = bval("virtual_display_ready", false);
    a.auto_pair_lan = bval("auto_pair_lan", true);
    a.is_wan = bval("is_wan", false);
    if (a.host_name.empty()) {
        a.host_name = a.address.empty() ? std::string("EmuDEN Host") : a.address;
    }
    if (a.unique_id.empty()) {
        a.unique_id = a.address.empty() ? a.host_name : a.address;
    }
    return a;
}

std::optional<BridgedHostAnnouncement> ParseHelloPayload(std::span<const std::uint8_t> payload) {
    return ParseAnnouncementJson(std::string_view(reinterpret_cast<const char*>(payload.data()), payload.size()));
}

std::string PickClientLanIpForSender(std::uint32_t sender_ip) {
    if ((sender_ip & 0xFF000000u) == 0x7F000000u) {
        return "127.0.0.1";
    }
    const std::vector<pal::net::Interface> ifaces = pal::net::LocalInterfaces();
    for (const pal::net::Interface& iface : ifaces) {
        if ((iface.ip & 0xFFFFFF00u) == (sender_ip & 0xFFFFFF00u)) {
            return pal::net::Address{iface.ip, 0}.ToString();
        }
    }
    for (const pal::net::Interface& iface : ifaces) {
        if (IsPrivateIpv4(iface.ip)) {
            return pal::net::Address{iface.ip, 0}.ToString();
        }
    }
    if (!ifaces.empty()) {
        return pal::net::Address{ifaces.front().ip, 0}.ToString();
    }
    return "127.0.0.1";
}

bool IsInterfaceStillActive(const std::string& client_lan_ip, const std::string& host_punch_ip) {
    const std::vector<pal::net::Interface> ifaces = pal::net::LocalInterfaces();
    if (ifaces.empty()) {
        return false;
    }
    if (!host_punch_ip.empty()) {
        return true; // Sibling-NAT client's observed WAN IP is on parent router, not a local NIC
    }
    if (client_lan_ip == "127.0.0.1") {
        return true;
    }
    const auto parsed = pal::net::Address::Parse(client_lan_ip);
    if (!parsed) {
        return false;
    }
    return std::any_of(ifaces.begin(), ifaces.end(), [&](const pal::net::Interface& iface) {
        return iface.ip == parsed->ip;
    });
}

bool SendAllFrames(pal::net::TcpConnection& conn,
                   std::deque<std::vector<std::uint8_t>>& queue,
                   std::size_t& head_offset,
                   bool& out_did_work) {
    while (!queue.empty()) {
        const std::vector<std::uint8_t>& front = queue.front();
        if (head_offset >= front.size()) {
            queue.pop_front();
            head_offset = 0;
            continue;
        }
        const std::span<const std::uint8_t> rem(front.data() + head_offset, front.size() - head_offset);
        const long sent = conn.Send(rem);
        if (sent < 0) {
            return false;
        }
        if (sent == 0) {
            break;
        }
        out_did_work = true;
        head_offset += static_cast<std::size_t>(sent);
        if (head_offset >= front.size()) {
            queue.pop_front();
            head_offset = 0;
        }
    }
    return true;
}

} // namespace

std::vector<std::uint8_t> EncodeBridgeFrame(BridgeFrameType type,
                                            std::uint32_t stream_id,
                                            std::span<const std::uint8_t> payload) {
    std::vector<std::uint8_t> out;
    out.reserve(kBridgeHeaderBytes + payload.size());
    out.push_back(static_cast<std::uint8_t>(type));
    AppendBe32(out, stream_id);
    AppendBe32(out, static_cast<std::uint32_t>(payload.size()));
    out.insert(out.end(), payload.begin(), payload.end());
    return out;
}

std::vector<std::uint8_t> EncodeBridgeOpenFrame(std::uint32_t stream_id, std::uint16_t target_port) {
    std::array<std::uint8_t, 2> payload{
        static_cast<std::uint8_t>((target_port >> 8) & 0xFFu),
        static_cast<std::uint8_t>(target_port & 0xFFu),
    };
    return EncodeBridgeFrame(BridgeFrameType::Open, stream_id, payload);
}

std::vector<std::uint8_t> EncodeBridgeWindowFrame(std::uint32_t stream_id, std::uint32_t credit_bytes) {
    std::array<std::uint8_t, 4> payload{
        static_cast<std::uint8_t>((credit_bytes >> 24) & 0xFFu),
        static_cast<std::uint8_t>((credit_bytes >> 16) & 0xFFu),
        static_cast<std::uint8_t>((credit_bytes >> 8) & 0xFFu),
        static_cast<std::uint8_t>(credit_bytes & 0xFFu),
    };
    return EncodeBridgeFrame(BridgeFrameType::Window, stream_id, payload);
}

bool TryDecodeBridgeFrame(std::vector<std::uint8_t>& buffer, BridgeFrame& out, bool* out_protocol_error) {
    if (out_protocol_error) {
        *out_protocol_error = false;
    }
    if (buffer.size() < kBridgeHeaderBytes) {
        return false;
    }
    const std::uint8_t raw_type = buffer[0];
    const std::uint32_t sid = ReadBe32(buffer.data() + 1);
    const std::uint32_t len = ReadBe32(buffer.data() + 5);
    if (!ValidFrameType(raw_type) || len > kBridgeMaxFramePayloadBytes) {
        buffer.clear();
        if (out_protocol_error) {
            *out_protocol_error = true;
        }
        return false;
    }
    if (buffer.size() < kBridgeHeaderBytes + len) {
        return false;
    }
    out.type = static_cast<BridgeFrameType>(raw_type);
    out.stream_id = sid;
    out.payload.assign(buffer.begin() + static_cast<std::ptrdiff_t>(kBridgeHeaderBytes),
                       buffer.begin() + static_cast<std::ptrdiff_t>(kBridgeHeaderBytes + len));
    buffer.erase(buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(kBridgeHeaderBytes + len));
    return true;
}

bool IsUdpPunchPacket(std::span<const std::uint8_t> data) {
    return data.size() == kEmudenUdpPunchMagic.size() &&
           std::memcmp(data.data(), kEmudenUdpPunchMagic.data(), kEmudenUdpPunchMagic.size()) == 0;
}

bool IsPrivateIpv4(std::uint32_t ip_host_order) {
    if ((ip_host_order & 0xFF000000u) == 0x0A000000u) { // 10.0.0.0/8
        return true;
    }
    if ((ip_host_order & 0xFFF00000u) == 0xAC100000u) { // 172.16.0.0/12
        return true;
    }
    if ((ip_host_order & 0xFFFF0000u) == 0xC0A80000u) { // 192.168.0.0/16
        return true;
    }
    return false;
}

bool IsPrivateOrLoopbackIpv4(std::uint32_t ip_host_order) {
    if ((ip_host_order & 0xFF000000u) == 0x7F000000u) { // 127.0.0.0/8
        return true;
    }
    if ((ip_host_order & 0xFFFF0000u) == 0xA9FE0000u) { // 169.254.0.0/16
        return true;
    }
    return IsPrivateIpv4(ip_host_order);
}

struct ReverseHostBridge::Impl {
    struct ActiveEntry {
        std::uint64_t tunnel_id = 0;
        BridgedHostAnnouncement info;
        std::string peer_ip;
        std::string client_lan_ip;
        std::string host_punch_ip;
        bool sibling_nat = false;
        bool is_wan = false;
        std::uint16_t local_http = 0;
        std::uint16_t local_https = 0;
        std::uint16_t local_rtsp = 0;
        std::uint16_t local_rom = 0;
        double rtt_ms = -1.0;
    };

    struct TunnelState {
        std::uint64_t tunnel_id = 0;
        std::atomic<bool> stop{false};
        std::thread thread;
    };

    struct ProxiedStream {
        std::uint32_t id = 0;
        std::unique_ptr<pal::net::TcpConnection> local_conn;
        bool remote_opened = false;
        bool remote_closed = false;
        bool local_closed = false;
        std::uint32_t send_credit = kBridgeInitialWindowBytes;
        std::uint32_t consumed_since_window = 0;
        std::deque<std::vector<std::uint8_t>> to_local;
        std::size_t to_local_offset = 0;
    };

    /// Shared multiplexed loopback proxy controller used by both TCP and Sibling-UDP bridges.
    struct MultiplexSession {
        std::uint64_t tunnel_id = 0;
        BridgedHostAnnouncement info;
        std::string peer_ip;
        std::string client_lan_ip;
        std::string host_punch_ip;
        std::unique_ptr<pal::net::TcpListener> http_listener;
        std::unique_ptr<pal::net::TcpListener> https_listener;
        std::unique_ptr<pal::net::TcpListener> rtsp_listener;
        std::unique_ptr<pal::net::TcpListener> rom_listener;
        std::map<std::uint32_t, ProxiedStream> streams;
        std::uint32_t next_stream_id = 1;
        double last_rx_time = 0.0;
        double last_ping_sent = 0.0;
        double last_iface_check = 0.0;
        std::array<std::uint8_t, 32768> local_rx{};

        bool Init(std::uint64_t tid,
                  BridgedHostAnnouncement hello_in,
                  std::string peer_ip_in,
                  std::string client_ip_in,
                  std::string host_punch_ip_in,
                  ActiveEntry& out_entry) {
            auto l_http = pal::net::ListenTcp(0);
            auto l_https = pal::net::ListenTcp(0);
            auto l_rtsp = pal::net::ListenTcp(0);
            if (!l_http || !l_https || !l_rtsp) {
                return false;
            }
            if (hello_in.rom_port != 0) {
                if (auto l_rom = pal::net::ListenTcp(0)) {
                    rom_listener = l_rom.take();
                }
            }
            http_listener = l_http.take();
            https_listener = l_https.take();
            rtsp_listener = l_rtsp.take();
            tunnel_id = tid;
            info = std::move(hello_in);
            peer_ip = std::move(peer_ip_in);
            client_lan_ip = std::move(client_ip_in);
            host_punch_ip = std::move(host_punch_ip_in);
            const double now = pal::NowSeconds();
            last_rx_time = now;
            last_ping_sent = now;
            last_iface_check = now;

            out_entry.tunnel_id = tunnel_id;
            out_entry.info = info;
            out_entry.peer_ip = peer_ip;
            out_entry.client_lan_ip = client_lan_ip;
            out_entry.host_punch_ip = host_punch_ip;
            out_entry.sibling_nat = !host_punch_ip.empty();
            out_entry.is_wan = info.is_wan;
            out_entry.local_http = http_listener->Port();
            out_entry.local_https = https_listener->Port();
            out_entry.local_rtsp = rtsp_listener->Port();
            out_entry.local_rom = rom_listener ? rom_listener->Port() : 0;
            out_entry.rtt_ms = 1.0;
            return true;
        }

        template <typename QueueFn, typename RttFn>
        void HandleFrame(BridgeFrame& frame, QueueFn&& queue_frame, RttFn&& on_rtt) {
            switch (frame.type) {
            case BridgeFrameType::Ping:
                queue_frame(EncodeBridgeFrame(BridgeFrameType::Pong, 0, frame.payload));
                break;
            case BridgeFrameType::Pong:
                if (frame.payload.size() == 8) {
                    const std::uint64_t sent_us = ReadBe64(frame.payload.data());
                    const std::uint64_t now_us = SteadyNowUs();
                    if (now_us >= sent_us) {
                        on_rtt(tunnel_id, static_cast<double>(now_us - sent_us) / 1000.0);
                    }
                }
                break;
            case BridgeFrameType::OpenOk:
                if (auto it = streams.find(frame.stream_id); it != streams.end()) {
                    it->second.remote_opened = true;
                }
                break;
            case BridgeFrameType::Data:
                if (auto it = streams.find(frame.stream_id); it != streams.end() && !frame.payload.empty()) {
                    it->second.to_local.push_back(std::move(frame.payload));
                }
                break;
            case BridgeFrameType::Window:
                if (auto it = streams.find(frame.stream_id); it != streams.end() && frame.payload.size() == 4) {
                    it->second.send_credit += ReadBe32(frame.payload.data());
                }
                break;
            case BridgeFrameType::Close:
                if (auto it = streams.find(frame.stream_id); it != streams.end()) {
                    it->second.remote_closed = true;
                }
                break;
            case BridgeFrameType::Hello:
            case BridgeFrameType::Open:
            default:
                break;
            }
        }

        template <typename QueueFn>
        bool Pump(double now,
                  std::size_t pending_outbound_count,
                  bool& out_did_work,
                  QueueFn&& queue_frame) {
            if (now - last_iface_check >= 1.5) {
                last_iface_check = now;
                if (!IsInterfaceStillActive(client_lan_ip, host_punch_ip)) {
                    log::Info("artemis", "[ReverseBridge] Client interface {} changed; closing bridge to '{}'",
                              client_lan_ip, info.host_name);
                    return false;
                }
            }
            if (now - last_ping_sent >= 5.0) {
                last_ping_sent = now;
                std::vector<std::uint8_t> ts_bytes;
                ts_bytes.reserve(8);
                AppendBe64(ts_bytes, SteadyNowUs());
                queue_frame(EncodeBridgeFrame(BridgeFrameType::Ping, 0, ts_bytes));
                out_did_work = true;
            }
            if (now - last_rx_time >= 20.0) {
                log::Warn("artemis", "[ReverseBridge] Keepalive timed out for host '{}'", info.host_name);
                return false;
            }

            const std::array<std::pair<pal::net::TcpListener*, std::uint16_t>, 4> bindings{{
                {http_listener.get(), info.http_port},
                {https_listener.get(), info.https_port},
                {rtsp_listener.get(), info.rtsp_port},
                {rom_listener.get(), info.rom_port},
            }};
            for (const auto& [listener, target_port] : bindings) {
                if (!listener || target_port == 0) {
                    continue;
                }
                while (auto accepted = listener->Accept()) {
                    out_did_work = true;
                    if (accepted->Peer().ip != 0x7F000001u) {
                        continue; // Reject non-loopback local connections
                    }
                    const std::uint32_t sid = next_stream_id++;
                    ProxiedStream ps;
                    ps.id = sid;
                    ps.local_conn = std::move(accepted);
                    streams.emplace(sid, std::move(ps));
                    queue_frame(EncodeBridgeOpenFrame(sid, target_port));
                }
            }

            std::vector<std::uint32_t> dead_streams;
            for (auto& [sid, ps] : streams) {
                if (!ps.local_conn) {
                    dead_streams.push_back(sid);
                    continue;
                }
                while (!ps.to_local.empty()) {
                    const std::vector<std::uint8_t>& chunk = ps.to_local.front();
                    if (ps.to_local_offset >= chunk.size()) {
                        ps.to_local.pop_front();
                        ps.to_local_offset = 0;
                        continue;
                    }
                    const std::span<const std::uint8_t> rem(
                        chunk.data() + ps.to_local_offset, chunk.size() - ps.to_local_offset);
                    const long w = ps.local_conn->Send(rem);
                    if (w < 0) {
                        ps.local_closed = true;
                        queue_frame(EncodeBridgeFrame(BridgeFrameType::Close, sid));
                        dead_streams.push_back(sid);
                        break;
                    }
                    if (w == 0) {
                        break;
                    }
                    out_did_work = true;
                    ps.to_local_offset += static_cast<std::size_t>(w);
                    ps.consumed_since_window += static_cast<std::uint32_t>(w);
                    if (ps.to_local_offset >= chunk.size()) {
                        ps.to_local.pop_front();
                        ps.to_local_offset = 0;
                    }
                    if (ps.consumed_since_window >= kBridgeWindowAckThreshold) {
                        queue_frame(EncodeBridgeWindowFrame(sid, ps.consumed_since_window));
                        ps.consumed_since_window = 0;
                    }
                }
                if (ps.local_closed) {
                    continue;
                }
                if (ps.consumed_since_window > 0 && ps.to_local.empty()) {
                    queue_frame(EncodeBridgeWindowFrame(sid, ps.consumed_since_window));
                    ps.consumed_since_window = 0;
                }
                if (ps.remote_closed && ps.to_local.empty()) {
                    dead_streams.push_back(sid);
                    continue;
                }
                if (ps.remote_opened && !ps.remote_closed && ps.send_credit > 0 && pending_outbound_count < 256u * 1024u) {
                    const std::size_t max_read = std::min<std::size_t>({
                        local_rx.size(), kBridgeChunkBytes, static_cast<std::size_t>(ps.send_credit)});
                    if (max_read > 0) {
                        const long n = ps.local_conn->Receive(std::span<std::uint8_t>(local_rx.data(), max_read));
                        if (n < 0) {
                            ps.local_closed = true;
                            queue_frame(EncodeBridgeFrame(BridgeFrameType::Close, sid));
                            dead_streams.push_back(sid);
                        } else if (n > 0) {
                            out_did_work = true;
                            ps.send_credit -= static_cast<std::uint32_t>(n);
                            queue_frame(EncodeBridgeFrame(
                                BridgeFrameType::Data, sid, std::span<const std::uint8_t>(local_rx.data(), n)));
                        }
                    }
                }
            }
            for (const std::uint32_t dead_id : dead_streams) {
                streams.erase(dead_id);
            }
            return true;
        }
    };

    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> next_tunnel_id{1};

    std::unique_ptr<pal::net::UdpSocket> beacon_sock;
    std::unique_ptr<pal::net::TcpListener> bridge_listener;
    std::unique_ptr<pal::net::UdpSocket> sibling_sock;
    std::thread beacon_thread;
    std::thread accept_thread;
    std::thread sibling_thread;
    std::thread wan_thread;

    std::mutex test_probe_mutex;
    std::vector<pal::net::Address> test_probe_targets;

    struct WanPunchTarget {
        pal::net::Address addr{};
        std::string token;
        double expires_s = 0.0;
        double last_sent_s = 0.0;
    };

    mutable std::mutex wan_mutex;
    std::condition_variable wan_cv;
    std::filesystem::path gdrive_data_dir;
    bool wan_wake_requested = false;
    bool wan_force_same_ip = false;
    std::string wan_requested_uid;
    std::string wan_requested_addr;
    std::atomic<bool> wan_stun_refresh_requested{false};
    std::string client_wan_ip;
    std::uint16_t client_wan_port = 0;
    std::vector<WanPunchTarget> wan_targets;

    mutable std::mutex mutex;
    std::condition_variable entry_cv;
    std::vector<ActiveEntry> entries;
    std::vector<std::shared_ptr<TunnelState>> tunnels;
    std::function<void()> on_change;

    ~Impl() {
        StopAll();
    }

    void NotifyChanged() {
        std::function<void()> cb;
        {
            std::lock_guard lock(mutex);
            cb = on_change;
        }
        if (cb) {
            cb();
        }
    }

    void RegisterActiveEntry(const ActiveEntry& entry) {
        {
            std::lock_guard lock(mutex);
            for (const ActiveEntry& prev : entries) {
                if (!entry.info.unique_id.empty() && prev.info.unique_id == entry.info.unique_id &&
                    prev.tunnel_id != entry.tunnel_id) {
                    for (const auto& t : tunnels) {
                        if (t->tunnel_id == prev.tunnel_id) {
                            t->stop.store(true, std::memory_order_release);
                        }
                    }
                }
            }
            std::erase_if(entries, [&](const ActiveEntry& e) {
                return (!entry.info.unique_id.empty() && e.info.unique_id == entry.info.unique_id) ||
                       e.tunnel_id == entry.tunnel_id;
            });
            entries.push_back(entry);
        }
        entry_cv.notify_all();
        NotifyChanged();
    }

    void UnregisterEntry(std::uint64_t tunnel_id) {
        bool removed = false;
        {
            std::lock_guard lock(mutex);
            const std::size_t before = entries.size();
            std::erase_if(entries, [&](const ActiveEntry& e) { return e.tunnel_id == tunnel_id; });
            removed = entries.size() != before;
        }
        if (removed) {
            NotifyChanged();
        }
    }

    void UpdateRtt(std::uint64_t tunnel_id, double rtt_ms) {
        std::lock_guard lock(mutex);
        for (ActiveEntry& e : entries) {
            if (e.tunnel_id == tunnel_id) {
                e.rtt_ms = rtt_ms;
                break;
            }
        }
    }

    void StopAll() {
        stop.store(true, std::memory_order_release);
        wan_cv.notify_all();
        entry_cv.notify_all();
        std::vector<std::shared_ptr<TunnelState>> to_join;
        {
            std::lock_guard lock(mutex);
            entries.clear();
            for (const auto& t : tunnels) {
                t->stop.store(true, std::memory_order_release);
                to_join.push_back(t);
            }
            tunnels.clear();
        }
        if (wan_thread.joinable()) {
            wan_thread.join();
        }
        if (beacon_thread.joinable()) {
            beacon_thread.join();
        }
        if (accept_thread.joinable()) {
            accept_thread.join();
        }
        if (sibling_thread.joinable()) {
            sibling_thread.join();
        }
        for (const auto& t : to_join) {
            if (t->thread.joinable()) {
                t->thread.join();
            }
        }
        beacon_sock.reset();
        bridge_listener.reset();
        sibling_sock.reset();
    }

    void RunBeaconLoop(std::uint16_t tcp_bridge_port) {
        while (!stop.load(std::memory_order_acquire) && beacon_sock) {
            bool got = false;
            while (auto dg = beacon_sock->Receive()) {
                got = true;
                if (!IsPrivateOrLoopbackIpv4(dg->from.ip) || dg->from.port == 0) {
                    continue;
                }
                const std::string_view msg(reinterpret_cast<const char*>(dg->data.data()), dg->data.size());
                if (!msg.starts_with(kEmudenHostHelloPrefix)) {
                    continue;
                }
                const std::string client_ip = PickClientLanIpForSender(dg->from.ip);
                const JsonValue reply_obj = JsonObject({
                    {"bridge_port", JsonNumber(tcp_bridge_port)},
                    {"client_ip", JsonString(client_ip)},
                });
                const std::string reply_str = std::string(kEmudenClientBridgePrefix) + WriteJson(reply_obj);
                beacon_sock->SendTo(dg->from, std::span<const std::uint8_t>(
                                                  reinterpret_cast<const std::uint8_t*>(reply_str.data()),
                                                  reply_str.size()));
            }
            if (!got) {
                pal::SleepMs(10);
            }
        }
    }

    void RunAcceptLoop() {
        while (!stop.load(std::memory_order_acquire) && bridge_listener) {
            auto conn = bridge_listener->Accept();
            if (!conn) {
                pal::SleepMs(10);
                continue;
            }
            const pal::net::Address peer = conn->Peer();
            if (!IsPrivateOrLoopbackIpv4(peer.ip)) {
                log::Warn("artemis", "[ReverseBridge] Rejected non-private peer {}", peer.ToString());
                continue;
            }
            auto ts = std::make_shared<TunnelState>();
            ts->tunnel_id = next_tunnel_id.fetch_add(1, std::memory_order_relaxed);
            std::shared_ptr<pal::net::TcpConnection> shared_conn = std::move(conn);
            ts->thread = std::thread([this, ts, conn = std::move(shared_conn), peer]() mutable {
                RunTunnelWorker(ts, std::move(conn), peer);
            });
            std::lock_guard lock(mutex);
            std::erase_if(tunnels, [](const std::shared_ptr<TunnelState>& item) {
                if (item->stop.load(std::memory_order_acquire) && item->thread.joinable()) {
                    item->thread.join();
                    return true;
                }
                return false;
            });
            tunnels.push_back(std::move(ts));
        }
    }

    void RunTunnelWorker(const std::shared_ptr<TunnelState>& ts,
                         std::shared_ptr<pal::net::TcpConnection> conn,
                         pal::net::Address peer) {
        const std::string peer_ip = pal::net::Address{peer.ip, 0}.ToString();
        const std::string client_lan_ip = PickClientLanIpForSender(peer.ip);

        std::vector<std::uint8_t> rx_buf;
        rx_buf.reserve(8192);
        std::array<std::uint8_t, 16384> tmp{};
        std::optional<BridgedHostAnnouncement> hello;
        const double hello_start = pal::NowSeconds();
        while (!stop.load(std::memory_order_acquire) && !ts->stop.load(std::memory_order_acquire) &&
               pal::NowSeconds() - hello_start < 5.0) {
            const long n = conn->Receive(tmp);
            if (n < 0) {
                ts->stop.store(true, std::memory_order_release);
                return;
            }
            if (n > 0) {
                rx_buf.insert(rx_buf.end(), tmp.begin(), tmp.begin() + n);
                BridgeFrame f;
                bool proto_err = false;
                if (TryDecodeBridgeFrame(rx_buf, f, &proto_err)) {
                    if (f.type == BridgeFrameType::Hello) {
                        hello = ParseHelloPayload(f.payload);
                        if (hello) {
                            break;
                        }
                    }
                    ts->stop.store(true, std::memory_order_release);
                    return;
                }
                if (proto_err) {
                    ts->stop.store(true, std::memory_order_release);
                    return;
                }
            } else {
                pal::SleepMs(5);
            }
        }
        if (!hello) {
            ts->stop.store(true, std::memory_order_release);
            return;
        }

        MultiplexSession mux;
        ActiveEntry entry;
        if (!mux.Init(ts->tunnel_id, *hello, peer_ip, client_lan_ip, {}, entry)) {
            ts->stop.store(true, std::memory_order_release);
            return;
        }
        RegisterActiveEntry(entry);
        log::Info("artemis",
                  "[ReverseBridge] Host '{}' ({}) connected via TCP {} (local http={}, https={}, rtsp={}, rom={})",
                  entry.info.host_name, entry.info.address, peer_ip, entry.local_http, entry.local_https,
                  entry.local_rtsp, entry.local_rom);

        std::deque<std::vector<std::uint8_t>> to_bridge;
        std::size_t to_bridge_offset = 0;
        auto queue_frame = [&](std::vector<std::uint8_t> frame) {
            if (!frame.empty()) {
                to_bridge.push_back(std::move(frame));
            }
        };

        while (!stop.load(std::memory_order_acquire) && !ts->stop.load(std::memory_order_acquire)) {
            bool did_work = false;
            const double now = pal::NowSeconds();

            for (int r = 0; r < 8; ++r) {
                const long n = conn->Receive(tmp);
                if (n < 0) {
                    ts->stop.store(true, std::memory_order_release);
                    break;
                }
                if (n == 0) {
                    break;
                }
                did_work = true;
                mux.last_rx_time = now;
                rx_buf.insert(rx_buf.end(), tmp.begin(), tmp.begin() + n);
            }
            if (ts->stop.load(std::memory_order_acquire)) {
                break;
            }

            BridgeFrame frame;
            bool proto_err = false;
            while (TryDecodeBridgeFrame(rx_buf, frame, &proto_err)) {
                did_work = true;
                mux.HandleFrame(frame, queue_frame, [&](std::uint64_t tid, double rtt) { UpdateRtt(tid, rtt); });
            }
            if (proto_err) {
                log::Warn("artemis", "[ReverseBridge] Protocol error from host '{}'; closing", entry.info.host_name);
                break;
            }

            if (!mux.Pump(now, to_bridge.size() * kBridgeChunkBytes, did_work, queue_frame)) {
                break;
            }
            if (!SendAllFrames(*conn, to_bridge, to_bridge_offset, did_work)) {
                break;
            }
            if (!did_work) {
                pal::SleepMs(1);
            }
        }

        ts->stop.store(true, std::memory_order_release);
        UnregisterEntry(ts->tunnel_id);
    }

    void RunSiblingLoop() {
        sibling_sock->SetReceiveBufferSize(2 * 1024 * 1024);

        std::vector<std::uint32_t> parent_slash24s;
        double last_detect_t = -1000.0;
        double last_sweep_t = -1000.0;
        double last_iface_check_t = -1000.0;
        std::vector<std::uint32_t> last_local_ips;
        std::uint32_t hairpin_skip_ip = 0;
        double hairpin_skip_until = 0.0;

        auto snapshot_local_ips = [] {
            std::vector<std::uint32_t> ips;
            for (const pal::net::Interface& iface : pal::net::LocalInterfaces()) {
                ips.push_back(iface.ip);
            }
            std::sort(ips.begin(), ips.end());
            return ips;
        };
        last_local_ips = snapshot_local_ips();

        bool has_peer = false;
        bool mux_ready = false;
        bool peer_is_wan = false;
        std::string peer_wan_token;
        pal::net::Address peer{};
        std::string observed_client_ip;
        std::uint64_t active_tid = 0;
        UdpReliableLink link(1);
        std::vector<uint8_t> rx_buf;
        std::unique_ptr<MultiplexSession> mux;

        struct ActiveStunProbe {
            pal::net::Address server{};
            StunTransactionId txn{};
            std::optional<StunMappedAddress> answer;
        };
        std::vector<ActiveStunProbe> stun_probes;
        double last_stun_sent = -1000.0;

        auto send_stun_probes = [&](double now) {
            const auto servers = ResolveStunServerAddresses();
            if (servers.empty()) {
                return;
            }
            stun_probes.clear();
            const std::size_t n = std::min<std::size_t>(servers.size(), 2);
            for (std::size_t i = 0; i < n; ++i) {
                ActiveStunProbe p;
                p.server = servers[i];
                p.txn = GenerateStunTransactionId();
                const auto pkt = BuildStunBindingRequest(p.txn);
                sibling_sock->SendTo(p.server, pkt);
                stun_probes.push_back(std::move(p));
            }
            last_stun_sent = now;
        };

        auto drop_sibling = [&] {
            if (has_peer && peer.ip != 0 && peer.port != 0) {
                const auto rst = link.BuildRstPacket();
                sibling_sock->SendTo(peer, rst);
            }
            if (active_tid != 0) {
                UnregisterEntry(active_tid);
            }
            has_peer = false;
            mux_ready = false;
            peer_is_wan = false;
            peer_wan_token.clear();
            peer = {};
            observed_client_ip.clear();
            active_tid = 0;
            rx_buf.clear();
            mux.reset();
        };

        auto send_punch = [&](const pal::net::Address& dst,
                              std::uint32_t session_id,
                              bool wan_mode = false,
                              std::string_view wan_token = {}) {
            JsonValue obj = JsonObject({{"proto", JsonNumber(1)}});
            if (session_id != 0) {
                obj.members.emplace_back("session_id", JsonNumber(static_cast<double>(session_id)));
            }
            if (wan_mode) {
                obj.members.emplace_back("wan_mode", JsonBool(true));
            }
            if (!wan_token.empty()) {
                obj.members.emplace_back("wan_token", JsonString(std::string(wan_token)));
            }
            const std::string pkt = std::string(kEmudenClientPunchPrefix) + WriteJson(obj);
            sibling_sock->SendTo(dst, std::span<const std::uint8_t>(
                                          reinterpret_cast<const std::uint8_t*>(pkt.data()), pkt.size()));
        };

        auto match_wan_target_token = [&](std::string_view token, double now) -> bool {
            if (token.empty()) {
                return false;
            }
            std::lock_guard lock(wan_mutex);
            for (const WanPunchTarget& t : wan_targets) {
                if (now <= t.expires_s + 10.0 && ConstantTimeTokenEquals(token, t.token)) {
                    return true;
                }
            }
            return !peer_wan_token.empty() && ConstantTimeTokenEquals(token, peer_wan_token);
        };

        auto drain_udp = [&](double now) -> bool {
            bool did_work = false;
            while (auto dg = sibling_sock->Receive()) {
                did_work = true;
                if (dg->from.port == 0) {
                    continue;
                }
                if (IsStunPacket(dg->data)) {
                    for (ActiveStunProbe& p : stun_probes) {
                        StunMappedAddress mapped;
                        if (ParseStunBindingResponse(dg->data, &p.txn, mapped)) {
                            p.answer = mapped;
                            {
                                std::lock_guard lock(wan_mutex);
                                client_wan_ip = mapped.ip_string;
                                client_wan_port = mapped.port;
                            }
                            wan_cv.notify_all();
                            break;
                        }
                    }
                    continue;
                }

                const bool is_priv = IsPrivateOrLoopbackIpv4(dg->from.ip);
                if (UdpReliableLink::IsReliablePacket(dg->data)) {
                    if (!has_peer) {
                        continue;
                    }
                    if (!is_priv && dg->from.ip != peer.ip) {
                        continue;
                    }
                    if (!link.OnDatagram(dg->data, now)) {
                        log::Info("artemis", "[SiblingBridge] Peer closed or reset UDP session");
                        drop_sibling();
                        continue;
                    }
                    peer = dg->from;
                    if (mux) {
                        mux->last_rx_time = now;
                    }
                    std::vector<std::uint8_t> chunk = link.TakeReceived();
                    if (!chunk.empty()) {
                        rx_buf.insert(rx_buf.end(), chunk.begin(), chunk.end());
                    }
                    continue;
                }

                const std::string_view msg(reinterpret_cast<const char*>(dg->data.data()), dg->data.size());
                if (msg.starts_with(kEmudenHostPunchPrefix)) {
                    const std::string_view json_str = msg.substr(kEmudenHostPunchPrefix.size());
                    auto ann = ParseAnnouncementJson(json_str);
                    if (!ann) {
                        continue;
                    }
                    const bool is_wan_pkt = !is_priv || ann->is_wan;
                    if (is_wan_pkt && !match_wan_target_token(ann->wan_token, now)) {
                        continue; // Reject unauthorized public/WAN host punch packets.
                    }
                    if (!is_wan_pkt && hairpin_skip_ip != 0 && dg->from.ip == hairpin_skip_ip &&
                        now < hairpin_skip_until) {
                        continue;
                    }
                    if (ann->session_id == 0) {
                        // Phase 1 punch probe from host: echo unicast so host allocates session_id + observed IP.
                        send_punch(dg->from, 0, is_wan_pkt, is_wan_pkt ? std::string_view(ann->wan_token) : std::string_view{});
                        continue;
                    }
                    // Phase 2 punch with session_id + observed IP: echo ack and prepare UdpReliableLink.
                    send_punch(dg->from, ann->session_id, is_wan_pkt,
                               is_wan_pkt ? std::string_view(ann->wan_token) : std::string_view{});
                    if (!has_peer || link.SessionId() != ann->session_id) {
                        drop_sibling();
                        has_peer = true;
                        mux_ready = false;
                        peer_is_wan = is_wan_pkt;
                        peer_wan_token = is_wan_pkt ? ann->wan_token : std::string();
                        peer = dg->from;
                        observed_client_ip = ann->client_observed_ip;
                        active_tid = next_tunnel_id.fetch_add(1, std::memory_order_relaxed);
                        link.Reset(ann->session_id);
                        link.QueueSend({}); // Keepalive/SYN trigger via PollOutgoing
                        mux = std::make_unique<MultiplexSession>();
                        mux->last_rx_time = now;
                        log::Info("artemis", "[{}] Punched UDP link to {} (session={}, client_ip={})",
                                  peer_is_wan ? "WanBridge" : "SiblingBridge", peer.ToString(), ann->session_id,
                                  observed_client_ip.empty() ? std::string("<local>") : observed_client_ip);
                    } else {
                        peer = dg->from;
                    }
                }
            }
            return did_work;
        };

        auto flush_reliable = [&](double now) -> bool {
            if (!has_peer || peer.ip == 0 || peer.port == 0) {
                return false;
            }
            auto packets = link.PollOutgoing(now);
            for (const auto& pkt : packets) {
                sibling_sock->SendTo(peer, pkt);
            }
            return !packets.empty();
        };

        while (!stop.load(std::memory_order_acquire) && sibling_sock) {
            const double now = pal::NowSeconds();
            if (now - last_iface_check_t >= 1.0) {
                last_iface_check_t = now;
                std::vector<std::uint32_t> cur_ips = snapshot_local_ips();
                if (cur_ips != last_local_ips) {
                    last_local_ips = std::move(cur_ips);
                    hairpin_skip_ip = 0;
                    hairpin_skip_until = 0.0;
                    last_detect_t = -1000.0;
                    last_sweep_t = -1000.0;
                    if (has_peer && !peer_is_wan) {
                        drop_sibling();
                    }
                }
            }
            bool did_work = drain_udp(now);

            // Handle STUN probe refresh requests (and keepalive every 25s when on WAN).
            if (wan_stun_refresh_requested.exchange(false, std::memory_order_acq_rel) ||
                (has_peer && peer_is_wan && now - last_stun_sent >= 25.0)) {
                send_stun_probes(now);
                did_work = true;
            }

            // Fire outbound WAN punches for active Google Drive targets when no peer is up yet.
            if (!has_peer) {
                std::vector<WanPunchTarget> to_send;
                {
                    std::lock_guard lock(wan_mutex);
                    for (auto it = wan_targets.begin(); it != wan_targets.end();) {
                        if (now >= it->expires_s) {
                            it = wan_targets.erase(it);
                            continue;
                        }
                        if (now - it->last_sent_s >= 0.12) {
                            it->last_sent_s = now;
                            to_send.push_back(*it);
                        }
                        ++it;
                    }
                }
                for (const WanPunchTarget& t : to_send) {
                    send_punch(t.addr, 0, true, t.token);
                    did_work = true;
                }
            }

            // Handle any explicit test probe requests cleanly on this socket thread.
            {
                std::vector<pal::net::Address> probes;
                {
                    std::lock_guard lock(test_probe_mutex);
                    probes.swap(test_probe_targets);
                }
                for (const pal::net::Address& dst : probes) {
                    send_punch(dst, 0);
                    did_work = true;
                }
            }

            if (has_peer) {
                // Decode incoming BridgeFrames from reliable stream.
                BridgeFrame frame;
                bool proto_err = false;
                while (TryDecodeBridgeFrame(rx_buf, frame, &proto_err)) {
                    did_work = true;
                    if (!mux_ready) {
                        if (frame.type == BridgeFrameType::Hello) {
                            if (auto hello = ParseHelloPayload(frame.payload)) {
                                if (peer_is_wan) {
                                    hello->is_wan = true;
                                }
                                const std::string host_wan_ip = pal::net::Address{peer.ip, 0}.ToString();
                                const std::string eff_client_ip =
                                    !observed_client_ip.empty() ? observed_client_ip
                                    : (!hello->client_observed_ip.empty() ? hello->client_observed_ip
                                                                          : PickClientLanIpForSender(peer.ip));
                                const bool peer_is_loopback =
                                    ((peer.ip & 0xFF000000u) == 0x7F000000u);
                                if (!peer_is_wan && !hello->is_wan && !peer_is_loopback &&
                                    !hello->address.empty() && hello->address != "127.0.0.1") {
                                    if (const auto parsed_lan = pal::net::Address::Parse(hello->address);
                                        parsed_lan && IsPrivateIpv4(parsed_lan->ip)) {
                                        const std::uint16_t probe_port =
                                            hello->http_port != 0 ? hello->http_port : 47989;
                                        if (auto direct = pal::net::ConnectTcp(hello->address, probe_port, 300);
                                            direct && (*direct) && (*direct)->IsOpen()) {
                                            log::Info("artemis",
                                                      "[SiblingBridge] Skipping hairpin bridge to '{}' ({}) via {}: directly reachable on LAN",
                                                      hello->host_name, hello->address, host_wan_ip);
                                            hairpin_skip_ip = peer.ip;
                                            hairpin_skip_until = now + 20.0;
                                            last_sweep_t = now + 17.0;
                                            drop_sibling();
                                            break;
                                        }
                                    }
                                }
                                ActiveEntry entry;
                                if (mux && mux->Init(active_tid, *hello, host_wan_ip, eff_client_ip, host_wan_ip, entry)) {
                                    entry.is_wan = peer_is_wan || hello->is_wan;
                                    mux_ready = true;
                                    RegisterActiveEntry(entry);
                                    log::Info("artemis",
                                              "[{}] Host '{}' ({}) bridged via {} (http={}, https={}, rtsp={}, rom={})",
                                              entry.is_wan ? "WanBridge" : "SiblingBridge",
                                              entry.info.host_name, entry.info.address, peer.ToString(),
                                              entry.local_http, entry.local_https, entry.local_rtsp, entry.local_rom);
                                    continue;
                                }
                            }
                        }
                        proto_err = true;
                        break;
                    } else if (mux) {
                        mux->HandleFrame(
                            frame,
                            [&](std::vector<std::uint8_t> out) { link.QueueSend(out); },
                            [&](std::uint64_t tid, double rtt) { UpdateRtt(tid, rtt); });
                    }
                }
                if (proto_err) {
                    drop_sibling();
                    continue;
                }
                if (!has_peer) {
                    continue;
                }

                if (!mux_ready) {
                    if (now - mux->last_rx_time >= 6.0) {
                        drop_sibling();
                        continue;
                    }
                } else if (mux) {
                    const bool alive = mux->Pump(
                        now, link.PendingSendBytes(), did_work,
                        [&](std::vector<std::uint8_t> out) { link.QueueSend(out); });
                    if (!alive) {
                        drop_sibling();
                        continue;
                    }
                }
                if (flush_reliable(now)) {
                    did_work = true;
                }
            } else {
                // Only probe parent /24s while no sibling bridge is connected.
                if (now - last_detect_t >= 60.0) {
                    last_detect_t = now;
                    parent_slash24s = pal::net::DetectParentLanSlash24s();
                }
                if (!parent_slash24s.empty() && now - last_sweep_t >= 3.0) {
                    last_sweep_t = now;
                    for (const std::uint32_t net24 : parent_slash24s) {
                        int batch = 0;
                        for (std::uint32_t host = 1;
                             host <= 254 && !stop.load(std::memory_order_acquire) && !has_peer; ++host) {
                            send_punch({net24 | host, kEmudenSiblingPunchPort}, 0);
                            if (++batch >= 32) {
                                batch = 0;
                                pal::SleepMs(12);
                                drain_udp(pal::NowSeconds());
                            }
                        }
                        if (has_peer) {
                            break;
                        }
                    }
                    did_work = true;
                }
            }

            if (!did_work) {
                pal::SleepMs(has_peer ? 1 : 10);
            }
        }
        drop_sibling();
    }

    std::string ReadLocalSelfHostUniqueId(const std::filesystem::path& data_dir) const {
        if (data_dir.empty()) {
            return {};
        }
        const auto text = ReadTextFile(data_dir / "host" / "host_config.json");
        if (!text) {
            return {};
        }
        const auto parsed = ParseJson(*text);
        if (!parsed || parsed->kind != JsonValue::Kind::Object) {
            return {};
        }
        return Trim(parsed->String("unique_id"));
    }

    std::string ReadOrBuildClientId(const std::filesystem::path& data_dir, std::string& out_name) const {
        const pal::DeviceFacts facts = pal::GetDeviceFacts();
        out_name = !facts.device_name.empty() ? facts.device_name
                                              : (!facts.model.empty() ? facts.model : pal::GetCaps().os);
        if (!data_dir.empty()) {
            if (const auto uid = ReadTextFile(data_dir / "streaming" / "unique_id.txt")) {
                const std::string cleaned = Trim(*uid);
                if (!cleaned.empty()) {
                    return cleaned;
                }
            }
        }
        return std::format("emuden-{:016x}", Fnv1a(FNV_OFFSET, out_name.data(), out_name.size()));
    }

    bool HasActiveEntryFor(std::string_view uid, std::string_view lan_ip) const {
        std::lock_guard lock(mutex);
        for (const ActiveEntry& e : entries) {
            if (!uid.empty() && e.info.unique_id == uid) {
                return true;
            }
            if (!lan_ip.empty() && (e.info.address == lan_ip || e.peer_ip == lan_ip)) {
                return true;
            }
        }
        return false;
    }

    void RunWanClientLoop() {
        // Brief startup grace period so direct LAN / sibling-NAT connects first when at home.
        {
            std::unique_lock lock(wan_mutex);
            wan_cv.wait_for(lock, std::chrono::milliseconds(1500),
                            [&] { return stop.load(std::memory_order_acquire) || wan_wake_requested; });
        }

        while (!stop.load(std::memory_order_acquire)) {
            std::filesystem::path data_dir;
            std::string req_uid;
            std::string req_addr;
            bool force_same_wan = false;
            {
                std::lock_guard lock(wan_mutex);
                data_dir = gdrive_data_dir;
                req_uid = wan_requested_uid;
                req_addr = wan_requested_addr;
                force_same_wan = wan_force_same_ip;
                wan_wake_requested = false;
                wan_force_same_ip = false;
                wan_requested_uid.clear();
                wan_requested_addr.clear();
            }

            if (!data_dir.empty() && sibling_sock) {
                GoogleDriveRendezvousConfig cfg;
                cfg.data_dir = data_dir;
                GoogleDriveRendezvousClient drive(std::move(cfg));

                if (drive.IsAvailable()) {
                    const std::string self_host_uid = ReadLocalSelfHostUniqueId(data_dir);
                    const bool explicit_req = !req_uid.empty() || !req_addr.empty();
                    const bool already_connected = [&] {
                        std::lock_guard lock(mutex);
                        return !entries.empty();
                    }();

                    if (explicit_req || !already_connected) {
                        auto hosts = drive.ListOnlineHosts(240);
                        if (hosts && !hosts->empty()) {
                            // Filter candidates: skip our own local PC host and already-bridged hosts.
                            std::vector<WanHostRecord> targets;
                            for (WanHostRecord& h : *hosts) {
                                if (!self_host_uid.empty() && h.unique_id == self_host_uid) {
                                    continue;
                                }
                                if (HasActiveEntryFor(h.unique_id, h.lan_ip)) {
                                    continue;
                                }
                                if (explicit_req) {
                                    const bool uid_match = !req_uid.empty() && h.unique_id == req_uid;
                                    const bool addr_match = !req_addr.empty() &&
                                                            (h.lan_ip == req_addr || h.wan_ip == req_addr);
                                    if (!uid_match && !addr_match) {
                                        continue;
                                    }
                                }
                                targets.push_back(std::move(h));
                            }

                            if (!targets.empty()) {
                                // Obtain our own live STUN public IP:port on `sibling_sock`.
                                {
                                    std::lock_guard lock(wan_mutex);
                                    client_wan_ip.clear();
                                    client_wan_port = 0;
                                }
                                wan_stun_refresh_requested.store(true, std::memory_order_release);

                                std::string my_wan_ip;
                                std::uint16_t my_wan_port = 0;
                                {
                                    std::unique_lock lock(wan_mutex);
                                    wan_cv.wait_for(lock, std::chrono::milliseconds(850), [&] {
                                        return stop.load(std::memory_order_acquire) ||
                                               (!client_wan_ip.empty() && client_wan_port != 0);
                                    });
                                    my_wan_ip = client_wan_ip;
                                    my_wan_port = client_wan_port;
                                }

                                if (!my_wan_ip.empty() && my_wan_port != 0 && !stop.load(std::memory_order_acquire)) {
                                    std::string client_name;
                                    const std::string client_id = ReadOrBuildClientId(data_dir, client_name);
                                    for (const WanHostRecord& h : targets) {
                                        if (stop.load(std::memory_order_acquire)) {
                                            break;
                                        }
                                        // Same public WAN IP means same home router; skip automatic hairpinning
                                        // unless the caller explicitly asked to connect after LAN failed.
                                        if (!force_same_wan && my_wan_ip == h.wan_ip) {
                                            continue;
                                        }
                                        WanClientKnock knock;
                                        knock.target_host_uid = h.unique_id;
                                        knock.client_id = client_id;
                                        knock.client_name = client_name;
                                        knock.wan_ip = my_wan_ip;
                                        knock.wan_port = my_wan_port;
                                        knock.wan_token = h.wan_token;

                                        if (const auto st = drive.WriteKnock(knock); !st) {
                                            log::Warn("artemis", "[WanBridge] Could not write Google Drive knock for '{}': {}",
                                                      h.host_name, st.error());
                                            continue;
                                        }

                                        const auto parsed_ip = pal::net::Address::Parse(h.wan_ip);
                                        if (!parsed_ip) {
                                            continue;
                                        }
                                        const double now_s = pal::NowSeconds();
                                        {
                                            std::lock_guard lock(wan_mutex);
                                            auto add_target = [&](std::uint16_t port) {
                                                if (port == 0) {
                                                    return;
                                                }
                                                pal::net::Address dst{parsed_ip->ip, port};
                                                std::erase_if(wan_targets, [&](const WanPunchTarget& wt) {
                                                    return wt.addr == dst;
                                                });
                                                wan_targets.push_back({dst, h.wan_token, now_s + 14.0, now_s - 1.0});
                                            };
                                            add_target(h.wan_port);
                                            if (h.wan_port_upnp != 0 && h.wan_port_upnp != h.wan_port) {
                                                add_target(h.wan_port_upnp);
                                            }
                                        }
                                        log::Info("artemis",
                                                  "[WanBridge] Knocked Google Drive for '{}' ({}:{}, client={}:{})",
                                                  h.host_name, h.wan_ip, h.wan_port, my_wan_ip, my_wan_port);
                                    }
                                }
                            }
                        }
                    }
                }
            }

            std::unique_lock lock(wan_mutex);
            wan_cv.wait_for(lock, std::chrono::seconds(45),
                            [&] { return stop.load(std::memory_order_acquire) || wan_wake_requested; });
        }
    }
};

ReverseHostBridge& ReverseHostBridge::Global() {
    static ReverseHostBridge instance;
    return instance;
}

ReverseHostBridge::ReverseHostBridge(std::uint16_t udp_beacon_port,
                                     std::uint16_t tcp_bridge_port,
                                     std::uint16_t sibling_udp_port)
    : impl_(std::make_unique<Impl>()),
      udp_beacon_port_(udp_beacon_port),
      tcp_bridge_port_(tcp_bridge_port),
      sibling_udp_port_(sibling_udp_port) {}

ReverseHostBridge::~ReverseHostBridge() {
    Stop();
}

Status ReverseHostBridge::Start() {
    Stop();
    impl_->stop.store(false, std::memory_order_release);

    auto l_res = pal::net::ListenTcp(tcp_bridge_port_);
    if (!l_res && tcp_bridge_port_ != 0) {
        l_res = pal::net::ListenTcp(0);
    }
    if (!l_res) {
        return Status::Fail("ReverseHostBridge failed to bind TCP listener: " + l_res.error());
    }
    impl_->bridge_listener = l_res.take();
    const std::uint16_t bridge_port = impl_->bridge_listener->Port();
    active_bridge_port_.store(bridge_port, std::memory_order_release);

    auto u_res = pal::net::OpenUdp(udp_beacon_port_, true);
    if (!u_res && udp_beacon_port_ != 0) {
        u_res = pal::net::OpenUdp(0, false);
    }
    if (!u_res) {
        impl_->bridge_listener.reset();
        active_bridge_port_.store(0, std::memory_order_release);
        return Status::Fail("ReverseHostBridge failed to open UDP beacon socket: " + u_res.error());
    }
    impl_->beacon_sock = u_res.take();
    active_beacon_port_.store(impl_->beacon_sock->Port(), std::memory_order_release);

    auto s_res = pal::net::OpenUdp(sibling_udp_port_, true);
    if (!s_res && sibling_udp_port_ != 0) {
        s_res = pal::net::OpenUdp(0, false);
    }
    if (s_res) {
        impl_->sibling_sock = s_res.take();
        active_sibling_port_.store(impl_->sibling_sock->Port(), std::memory_order_release);
    }

    impl_->beacon_thread = std::thread([this, bridge_port] { impl_->RunBeaconLoop(bridge_port); });
    impl_->accept_thread = std::thread([this] { impl_->RunAcceptLoop(); });
    if (impl_->sibling_sock) {
        impl_->sibling_thread = std::thread([this] { impl_->RunSiblingLoop(); });
        impl_->wan_thread = std::thread([this] { impl_->RunWanClientLoop(); });
    }
    running_.store(true, std::memory_order_release);
    log::Info("artemis", "[ReverseBridge] Listening (udp_beacon={}, tcp_bridge={}, sibling_udp={})",
              active_beacon_port_.load(), bridge_port, active_sibling_port_.load());
    return {};
}

void ReverseHostBridge::Stop() {
    if (impl_) {
        impl_->StopAll();
    }
    running_.store(false, std::memory_order_release);
    active_beacon_port_.store(0, std::memory_order_release);
    active_bridge_port_.store(0, std::memory_order_release);
    active_sibling_port_.store(0, std::memory_order_release);
}

void ReverseHostBridge::ConfigureGoogleDrive(std::filesystem::path data_dir) {
    if (!impl_) {
        return;
    }
    {
        std::lock_guard lock(impl_->wan_mutex);
        impl_->gdrive_data_dir = std::move(data_dir);
        impl_->wan_wake_requested = true;
    }
    impl_->wan_cv.notify_all();
}

void ReverseHostBridge::TriggerWanDiscovery() {
    if (!impl_) {
        return;
    }
    {
        std::lock_guard lock(impl_->wan_mutex);
        impl_->wan_wake_requested = true;
    }
    impl_->wan_cv.notify_all();
}

bool ReverseHostBridge::IsGoogleDriveReady() const {
    if (!impl_) {
        return false;
    }
    std::filesystem::path dir;
    {
        std::lock_guard lock(impl_->wan_mutex);
        dir = impl_->gdrive_data_dir;
    }
    if (dir.empty()) {
        return false;
    }
    GoogleDriveRendezvousConfig cfg;
    cfg.data_dir = std::move(dir);
    return GoogleDriveRendezvousClient(std::move(cfg)).IsAvailable();
}

BridgedHostEndpoint ReverseHostBridge::ConnectHostViaWan(const HostProfile& host, int timeout_ms) {
    if (auto existing = ResolveHost(host); existing.active) {
        return existing;
    }
    if (!impl_ || !running_.load(std::memory_order_acquire) || !IsGoogleDriveReady()) {
        return {};
    }
    {
        std::lock_guard lock(impl_->wan_mutex);
        impl_->wan_requested_uid = host.unique_id;
        impl_->wan_requested_addr = host.address;
        impl_->wan_force_same_ip = true;
        impl_->wan_wake_requested = true;
    }
    impl_->wan_cv.notify_all();

    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(std::clamp(timeout_ms, 500, 15000));
    while (!impl_->stop.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline) {
        if (auto ep = ResolveHost(host); ep.active) {
            return ep;
        }
        std::unique_lock lock(impl_->mutex);
        impl_->entry_cv.wait_until(lock, std::min(deadline, std::chrono::steady_clock::now() + std::chrono::milliseconds(200)));
    }
    return ResolveHost(host);
}

void ReverseHostBridge::TriggerSiblingProbeToForTest(const pal::net::Address& target) {
    if (impl_) {
        std::lock_guard lock(impl_->test_probe_mutex);
        impl_->test_probe_targets.push_back(target);
    }
}

void ReverseHostBridge::RegisterWanHostForTest(const pal::net::Address& target, std::string wan_token) {
    if (!impl_) {
        return;
    }
    const double now_s = pal::NowSeconds();
    std::lock_guard lock(impl_->wan_mutex);
    impl_->wan_targets.push_back({target, std::move(wan_token), now_s + 10.0, now_s - 1.0});
}

std::vector<DiscoveredHost> ReverseHostBridge::ListDiscoveredHosts() const {
    std::vector<DiscoveredHost> out;
    if (!impl_) {
        return out;
    }
    std::lock_guard lock(impl_->mutex);
    out.reserve(impl_->entries.size());
    for (const auto& e : impl_->entries) {
        DiscoveredHost d;
        d.name = e.info.host_name;
        d.address = !e.info.address.empty() ? e.info.address : e.peer_ip;
        d.http_port = e.info.http_port != 0 ? e.info.http_port : e.local_http;
        d.https_port = e.info.https_port != 0 ? e.info.https_port : e.local_https;
        d.unique_id = e.info.unique_id;
        d.is_apollo = e.info.is_apollo;
        d.is_emuden_host = e.info.is_emuden_host;
        d.rom_port = e.info.rom_port != 0 ? e.info.rom_port : e.local_rom;
        d.auto_pair_lan = e.info.auto_pair_lan;
        d.is_wan = e.is_wan;
        out.push_back(std::move(d));
    }
    return out;
}

BridgedHostEndpoint ReverseHostBridge::ResolveByKey(std::string_view unique_id,
                                                    std::string_view host_id,
                                                    std::string_view address) const {
    if (!impl_) {
        return {};
    }
    std::lock_guard lock(impl_->mutex);
    auto match = [&](auto pred) -> BridgedHostEndpoint {
        for (const auto& e : impl_->entries) {
            if (pred(e)) {
                BridgedHostEndpoint ep;
                ep.active = true;
                ep.sibling_nat = e.sibling_nat;
                ep.is_wan = e.is_wan;
                ep.address = "127.0.0.1";
                ep.http_port = e.local_http;
                ep.https_port = e.local_https;
                ep.rtsp_port = e.local_rtsp;
                ep.rom_port = e.local_rom;
                ep.client_lan_ip = e.client_lan_ip;
                ep.host_punch_ip = e.host_punch_ip;
                ep.rtt_ms = e.rtt_ms;
                return ep;
            }
        }
        return {};
    };
    if (!unique_id.empty()) {
        if (auto ep = match([&](const Impl::ActiveEntry& e) { return e.info.unique_id == unique_id; }); ep.active) {
            return ep;
        }
    }
    if (!host_id.empty()) {
        if (auto ep = match([&](const Impl::ActiveEntry& e) { return e.info.unique_id == host_id; }); ep.active) {
            return ep;
        }
    }
    if (!address.empty()) {
        if (auto ep = match([&](const Impl::ActiveEntry& e) {
                return e.info.address == address || e.peer_ip == address;
            });
            ep.active) {
            return ep;
        }
    }
    return {};
}

BridgedHostEndpoint ReverseHostBridge::ResolveHost(const HostProfile& host) const {
    return ResolveByKey(host.unique_id, host.id, host.address);
}

void ReverseHostBridge::SetOnChange(std::function<void()> cb) {
    if (impl_) {
        std::lock_guard lock(impl_->mutex);
        impl_->on_change = std::move(cb);
    }
}

BridgedHostEndpoint ResolveHostForBridge(const HostProfile& host) {
    return ReverseHostBridge::Global().ResolveHost(host);
}

} // namespace den::streaming
