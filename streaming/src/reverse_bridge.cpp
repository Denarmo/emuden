// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "den/streaming/reverse_bridge.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <deque>
#include <map>
#include <utility>

#include "den/base/files.h"
#include "den/base/json.h"
#include "den/base/log.h"
#include "den/platform/pal.h"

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
    std::uint16_t http_port = 0;
    std::uint16_t https_port = 0;
    std::uint16_t rtsp_port = 0;
    std::uint16_t rom_port = 0;
    bool is_emuden_host = true;
    bool is_apollo = true;
    bool virtual_display_ready = false;
    bool auto_pair_lan = true;
};

std::optional<BridgedHostAnnouncement> ParseHelloPayload(std::span<const std::uint8_t> payload) {
    const std::string_view text(reinterpret_cast<const char*>(payload.data()), payload.size());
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
    auto bval = [&](std::string_view key, bool fb) -> bool {
        const JsonValue* v = parsed->Find(key);
        return (v && v->kind == JsonValue::Kind::Bool) ? v->boolean : fb;
    };

    BridgedHostAnnouncement a;
    a.host_name = Trim(parsed->String("host_name"));
    a.unique_id = Trim(parsed->String("unique_id"));
    a.address = Trim(parsed->String("address"));
    a.http_port = u16val("http_port", 47989);
    a.https_port = u16val("https_port", 47984);
    a.rtsp_port = u16val("rtsp_port", 48010);
    a.rom_port = u16val("rom_port", 0);
    a.is_emuden_host = bval("is_emuden_host", true);
    a.is_apollo = bval("is_apollo", true);
    a.virtual_display_ready = bval("virtual_display_ready", false);
    a.auto_pair_lan = bval("auto_pair_lan", true);
    if (a.host_name.empty()) {
        a.host_name = a.address.empty() ? std::string("EmuDEN Host") : a.address;
    }
    if (a.unique_id.empty()) {
        a.unique_id = a.address.empty() ? a.host_name : a.address;
    }
    return a;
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

    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> next_tunnel_id{1};

    std::unique_ptr<pal::net::UdpSocket> beacon_sock;
    std::unique_ptr<pal::net::TcpListener> bridge_listener;
    std::thread beacon_thread;
    std::thread accept_thread;

    mutable std::mutex mutex;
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

    void StopAll() {
        stop.store(true, std::memory_order_release);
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
        beacon_sock.reset();
        bridge_listener.reset();
        if (beacon_thread.joinable()) {
            beacon_thread.join();
        }
        if (accept_thread.joinable()) {
            accept_thread.join();
        }
        for (const auto& t : to_join) {
            if (t->thread.joinable()) {
                t->thread.join();
            }
        }
    }

    void RunBeaconLoop(std::uint16_t tcp_bridge_port) {
        std::array<std::uint8_t, 2048> rx{};
        (void)rx;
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

        // Wait up to 5s for the initial HELLO frame from the host.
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

        // Open 4 loopback-only proxy listeners for HTTP, HTTPS, RTSP, and optional LAN ROM HTTP.
        auto l_http = pal::net::ListenTcp(0);
        auto l_https = pal::net::ListenTcp(0);
        auto l_rtsp = pal::net::ListenTcp(0);
        std::unique_ptr<pal::net::TcpListener> rom_listener;
        if (!l_http || !l_https || !l_rtsp) {
            ts->stop.store(true, std::memory_order_release);
            return;
        }
        if (hello->rom_port != 0) {
            if (auto l_rom = pal::net::ListenTcp(0)) {
                rom_listener = l_rom.take();
            }
        }
        auto http_listener = l_http.take();
        auto https_listener = l_https.take();
        auto rtsp_listener = l_rtsp.take();

        struct ListenerBinding {
            pal::net::TcpListener* listener = nullptr;
            std::uint16_t target_port = 0;
        };
        std::array<ListenerBinding, 4> bindings{{
            {http_listener.get(), hello->http_port},
            {https_listener.get(), hello->https_port},
            {rtsp_listener.get(), hello->rtsp_port},
            {rom_listener.get(), hello->rom_port},
        }};

        ActiveEntry entry;
        entry.tunnel_id = ts->tunnel_id;
        entry.info = *hello;
        entry.peer_ip = peer_ip;
        entry.client_lan_ip = client_lan_ip;
        entry.local_http = http_listener->Port();
        entry.local_https = https_listener->Port();
        entry.local_rtsp = rtsp_listener->Port();
        entry.local_rom = rom_listener ? rom_listener->Port() : 0;
        entry.rtt_ms = 1.0;

        std::vector<std::shared_ptr<TunnelState>> replaced_tunnels;
        {
            std::lock_guard lock(mutex);
            for (const ActiveEntry& prev : entries) {
                if (!hello->unique_id.empty() && prev.info.unique_id == hello->unique_id &&
                    prev.tunnel_id != ts->tunnel_id) {
                    for (const auto& t : tunnels) {
                        if (t->tunnel_id == prev.tunnel_id) {
                            t->stop.store(true, std::memory_order_release);
                        }
                    }
                }
            }
            std::erase_if(entries, [&](const ActiveEntry& e) {
                return !hello->unique_id.empty() && e.info.unique_id == hello->unique_id;
            });
            entries.push_back(entry);
        }
        NotifyChanged();
        log::Info("artemis",
                  "[ReverseBridge] Host '{}' ({}) connected via {} (local http={}, https={}, rtsp={}, rom={})",
                  hello->host_name, hello->address, peer_ip, entry.local_http, entry.local_https, entry.local_rtsp,
                  entry.local_rom);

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

        std::map<std::uint32_t, ProxiedStream> streams;
        std::uint32_t next_stream_id = 1;
        std::deque<std::vector<std::uint8_t>> to_bridge;
        std::size_t to_bridge_offset = 0;

        auto queue_bridge_frame = [&](std::vector<std::uint8_t> frame) {
            if (!frame.empty()) {
                to_bridge.push_back(std::move(frame));
            }
        };

        const double start_t = pal::NowSeconds();
        double last_rx_time = start_t;
        double last_ping_sent = start_t;
        double last_iface_check = start_t;
        std::array<std::uint8_t, 32768> local_rx{};

        while (!stop.load(std::memory_order_acquire) && !ts->stop.load(std::memory_order_acquire)) {
            bool did_work = false;
            const double now = pal::NowSeconds();

            // Periodically verify our client interface is still present (e.g., detect Wi-Fi switch back to BatCasa).
            if (client_lan_ip != "127.0.0.1" && now - last_iface_check >= 1.5) {
                last_iface_check = now;
                const auto parsed_lan = pal::net::Address::Parse(client_lan_ip);
                bool still_up = false;
                if (parsed_lan) {
                    for (const pal::net::Interface& iface : pal::net::LocalInterfaces()) {
                        if (iface.ip == parsed_lan->ip) {
                            still_up = true;
                            break;
                        }
                    }
                }
                if (!still_up) {
                    log::Info("artemis", "[ReverseBridge] Client interface {} changed; closing bridge to '{}'",
                              client_lan_ip, hello->host_name);
                    break;
                }
            }

            // Keepalive / RTT ping every 5s; disconnect after 20s of silence.
            if (now - last_ping_sent >= 5.0) {
                last_ping_sent = now;
                std::vector<std::uint8_t> ts_bytes;
                ts_bytes.reserve(8);
                AppendBe64(ts_bytes, SteadyNowUs());
                queue_bridge_frame(EncodeBridgeFrame(BridgeFrameType::Ping, 0, ts_bytes));
            }
            if (now - last_rx_time >= 20.0) {
                log::Warn("artemis", "[ReverseBridge] Keepalive timed out for host '{}'", hello->host_name);
                break;
            }

            // 1. Accept new loopback proxy connections and send OPEN frames.
            for (const ListenerBinding& b : bindings) {
                if (!b.listener || b.target_port == 0) {
                    continue;
                }
                while (auto accepted = b.listener->Accept()) {
                    did_work = true;
                    if (accepted->Peer().ip != 0x7F000001u) {
                        continue; // Reject any non-loopback connection to local proxy ports
                    }
                    const std::uint32_t sid = next_stream_id++;
                    ProxiedStream ps;
                    ps.id = sid;
                    ps.local_conn = std::move(accepted);
                    streams.emplace(sid, std::move(ps));
                    queue_bridge_frame(EncodeBridgeOpenFrame(sid, b.target_port));
                }
            }

            // 2. Receive frames from bridge connection.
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
                last_rx_time = now;
                rx_buf.insert(rx_buf.end(), tmp.begin(), tmp.begin() + n);
            }
            if (ts->stop.load(std::memory_order_acquire)) {
                break;
            }

            BridgeFrame frame;
            bool proto_err = false;
            while (TryDecodeBridgeFrame(rx_buf, frame, &proto_err)) {
                did_work = true;
                switch (frame.type) {
                case BridgeFrameType::Ping:
                    queue_bridge_frame(EncodeBridgeFrame(BridgeFrameType::Pong, 0, frame.payload));
                    break;
                case BridgeFrameType::Pong:
                    if (frame.payload.size() == 8) {
                        const std::uint64_t sent_us = ReadBe64(frame.payload.data());
                        const std::uint64_t now_us = SteadyNowUs();
                        if (now_us >= sent_us) {
                            const double rtt = static_cast<double>(now_us - sent_us) / 1000.0;
                            std::lock_guard lock(mutex);
                            for (ActiveEntry& e : entries) {
                                if (e.tunnel_id == ts->tunnel_id) {
                                    e.rtt_ms = rtt;
                                    break;
                                }
                            }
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
            if (proto_err) {
                log::Warn("artemis", "[ReverseBridge] Protocol error from host '{}'; closing bridge", hello->host_name);
                break;
            }

            // 3. Pump data between local loopback sockets and the bridge queue.
            std::vector<std::uint32_t> dead_streams;
            for (auto& [sid, ps] : streams) {
                if (!ps.local_conn) {
                    dead_streams.push_back(sid);
                    continue;
                }

                // Flush bridge -> local data first.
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
                        queue_bridge_frame(EncodeBridgeFrame(BridgeFrameType::Close, sid));
                        dead_streams.push_back(sid);
                        break;
                    }
                    if (w == 0) {
                        break;
                    }
                    did_work = true;
                    ps.to_local_offset += static_cast<std::size_t>(w);
                    ps.consumed_since_window += static_cast<std::uint32_t>(w);
                    if (ps.to_local_offset >= chunk.size()) {
                        ps.to_local.pop_front();
                        ps.to_local_offset = 0;
                    }
                    if (ps.consumed_since_window >= kBridgeWindowAckThreshold) {
                        queue_bridge_frame(EncodeBridgeWindowFrame(sid, ps.consumed_since_window));
                        ps.consumed_since_window = 0;
                    }
                }
                if (ps.local_closed) {
                    continue;
                }
                if (ps.consumed_since_window > 0 && ps.to_local.empty()) {
                    queue_bridge_frame(EncodeBridgeWindowFrame(sid, ps.consumed_since_window));
                    ps.consumed_since_window = 0;
                }
                if (ps.remote_closed && ps.to_local.empty()) {
                    dead_streams.push_back(sid);
                    continue;
                }

                // Read local -> bridge if opened and credit + outbound queue allow.
                if (ps.remote_opened && !ps.remote_closed && ps.send_credit > 0 && to_bridge.size() < 256) {
                    const std::size_t max_read = std::min<std::size_t>({
                        local_rx.size(), kBridgeChunkBytes, static_cast<std::size_t>(ps.send_credit)});
                    if (max_read > 0) {
                        const long n = ps.local_conn->Receive(std::span<std::uint8_t>(local_rx.data(), max_read));
                        if (n < 0) {
                            ps.local_closed = true;
                            queue_bridge_frame(EncodeBridgeFrame(BridgeFrameType::Close, sid));
                            dead_streams.push_back(sid);
                        } else if (n > 0) {
                            did_work = true;
                            ps.send_credit -= static_cast<std::uint32_t>(n);
                            queue_bridge_frame(EncodeBridgeFrame(
                                BridgeFrameType::Data, sid, std::span<const std::uint8_t>(local_rx.data(), n)));
                        }
                    }
                }
            }
            for (const std::uint32_t dead_id : dead_streams) {
                streams.erase(dead_id);
            }

            // 4. Flush outbound bridge frames.
            if (!SendAllFrames(*conn, to_bridge, to_bridge_offset, did_work)) {
                break;
            }

            if (!did_work) {
                pal::SleepMs(1);
            }
        }

        ts->stop.store(true, std::memory_order_release);
        bool removed = false;
        {
            std::lock_guard lock(mutex);
            const std::size_t before = entries.size();
            std::erase_if(entries, [&](const ActiveEntry& e) { return e.tunnel_id == ts->tunnel_id; });
            removed = entries.size() != before;
        }
        if (removed) {
            NotifyChanged();
        }
    }
};

ReverseHostBridge& ReverseHostBridge::Global() {
    static ReverseHostBridge instance;
    return instance;
}

ReverseHostBridge::ReverseHostBridge(std::uint16_t udp_beacon_port, std::uint16_t tcp_bridge_port)
    : impl_(std::make_unique<Impl>()),
      udp_beacon_port_(udp_beacon_port),
      tcp_bridge_port_(tcp_bridge_port) {}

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

    impl_->beacon_thread = std::thread([this, bridge_port] { impl_->RunBeaconLoop(bridge_port); });
    impl_->accept_thread = std::thread([this] { impl_->RunAcceptLoop(); });
    running_.store(true, std::memory_order_release);
    log::Info("artemis", "[ReverseBridge] Listening (udp_beacon={}, tcp_bridge={})",
              active_beacon_port_.load(), bridge_port);
    return {};
}

void ReverseHostBridge::Stop() {
    if (impl_) {
        impl_->StopAll();
    }
    running_.store(false, std::memory_order_release);
    active_beacon_port_.store(0, std::memory_order_release);
    active_bridge_port_.store(0, std::memory_order_release);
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
                ep.address = "127.0.0.1";
                ep.http_port = e.local_http;
                ep.https_port = e.local_https;
                ep.rtsp_port = e.local_rtsp;
                ep.rom_port = e.local_rom;
                ep.client_lan_ip = e.client_lan_ip;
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
