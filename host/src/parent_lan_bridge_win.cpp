// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "den/host/parent_lan_bridge_win.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <icmpapi.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <format>
#include <map>
#include <mutex>
#include <random>
#include <thread>
#include <utility>

#include "den/base/files.h"
#include "den/base/json.h"
#include "den/base/log.h"
#include "den/platform/net.h"
#include "den/platform/pal.h"
#include "den/streaming/reverse_bridge.h"
#include "den/streaming/udp_reliable.h"

namespace den::host {

namespace {

int MaskPrefixLength(std::uint32_t mask) {
    int bits = 0;
    for (int i = 31; i >= 0; --i) {
        if ((mask & (1u << i)) != 0) {
            ++bits;
        } else {
            break;
        }
    }
    return bits;
}

std::uint32_t PrefixToMask(int prefix) {
    if (prefix <= 0) {
        return 0;
    }
    if (prefix >= 32) {
        return 0xFFFFFFFFu;
    }
    return 0xFFFFFFFFu << (32 - prefix);
}

std::uint16_t ReadBe16(const std::uint8_t* p) {
    return static_cast<std::uint16_t>((static_cast<std::uint16_t>(p[0]) << 8) | p[1]);
}

std::uint32_t ReadBe32(const std::uint8_t* p) {
    return (static_cast<std::uint32_t>(p[0]) << 24) |
           (static_cast<std::uint32_t>(p[1]) << 16) |
           (static_cast<std::uint32_t>(p[2]) << 8) |
           static_cast<std::uint32_t>(p[3]);
}

bool SetNonBlocking(SOCKET s) {
    u_long mode = 1;
    return ioctlsocket(s, FIONBIO, &mode) == 0;
}

bool WouldBlockError(int err) {
    return err == WSAEWOULDBLOCK || err == WSAEINPROGRESS || err == WSAEALREADY;
}

std::string BuildHostAnnouncementJson(const ParentBridgeHostAdvertisement& a,
                                      std::uint32_t session_id = 0,
                                      std::string_view client_observed_ip = {}) {
    JsonValue obj = JsonObject({
        {"host_name", JsonString(a.host_name)},
        {"unique_id", JsonString(a.unique_id)},
        {"address", JsonString(a.local_ip)},
        {"http_port", JsonNumber(a.http_port)},
        {"https_port", JsonNumber(a.https_port)},
        {"rtsp_port", JsonNumber(a.rtsp_port)},
        {"rom_port", JsonNumber(a.rom_port)},
        {"is_emuden_host", JsonBool(true)},
        {"is_apollo", JsonBool(true)},
        {"virtual_display_ready", JsonBool(a.virtual_display_ready)},
        {"auto_pair_lan", JsonBool(a.auto_pair_lan)},
    });
    if (session_id != 0) {
        obj.members.emplace_back("session_id", JsonNumber(static_cast<double>(session_id)));
    }
    if (!client_observed_ip.empty()) {
        obj.members.emplace_back("client_observed_ip", JsonString(std::string(client_observed_ip)));
    }
    return WriteJson(obj);
}

/// Shared host-side stream multiplexer (connects whitelisted local ports to TCP/UDP bridge frames).
struct HostForwardMux {
    struct ForwardStream {
        std::uint32_t id = 0;
        SOCKET sock = INVALID_SOCKET;
        bool connecting = true;
        bool remote_closed = false;
        bool local_closed = false;
        std::uint32_t send_credit = streaming::kBridgeInitialWindowBytes;
        std::uint32_t consumed_since_window = 0;
        std::deque<std::vector<std::uint8_t>> to_target;
        std::size_t to_target_offset = 0;
    };

    std::string connect_ip = "127.0.0.1";
    std::map<std::uint32_t, ForwardStream> streams;
    std::array<std::uint8_t, 32768> tmp{};

    ~HostForwardMux() {
        CloseAll();
    }

    void CloseAll() {
        for (auto& [sid, st] : streams) {
            if (st.sock != INVALID_SOCKET) {
                closesocket(st.sock);
                st.sock = INVALID_SOCKET;
            }
        }
        streams.clear();
    }

    template <typename QueueFn>
    void HandleFrame(streaming::BridgeFrame& frame,
                     const ParentBridgeHostAdvertisement& adv,
                     QueueFn&& queue_frame) {
        auto is_allowed_port = [&](std::uint16_t port) -> bool {
            return port != 0 && (port == adv.http_port || port == adv.https_port ||
                                 port == adv.rtsp_port || port == adv.rom_port);
        };

        switch (frame.type) {
        case streaming::BridgeFrameType::Ping:
            queue_frame(streaming::EncodeBridgeFrame(streaming::BridgeFrameType::Pong, 0, frame.payload));
            break;
        case streaming::BridgeFrameType::Open: {
            if (frame.payload.size() != 2) {
                queue_frame(streaming::EncodeBridgeFrame(streaming::BridgeFrameType::Close, frame.stream_id));
                break;
            }
            const std::uint16_t target_port = ReadBe16(frame.payload.data());
            if (!is_allowed_port(target_port)) {
                log::Warn("host", "ParentLanBridge blocked disallowed target port {}", target_port);
                queue_frame(streaming::EncodeBridgeFrame(streaming::BridgeFrameType::Close, frame.stream_id));
                break;
            }
            SOCKET tsock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            if (tsock == INVALID_SOCKET) {
                queue_frame(streaming::EncodeBridgeFrame(streaming::BridgeFrameType::Close, frame.stream_id));
                break;
            }
            int tnodelay = 1;
            setsockopt(tsock, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&tnodelay), sizeof(tnodelay));
            (void)SetNonBlocking(tsock);
            in_addr target_ip{};
            if (inet_pton(AF_INET, connect_ip.c_str(), &target_ip) != 1) {
                inet_pton(AF_INET, "127.0.0.1", &target_ip);
            }
            sockaddr_in ta{};
            ta.sin_family = AF_INET;
            ta.sin_addr = target_ip;
            ta.sin_port = htons(target_port);
            const int rc = connect(tsock, reinterpret_cast<const sockaddr*>(&ta), sizeof(ta));
            const bool immediate_ok = (rc == 0);
            if (rc != 0 && !WouldBlockError(WSAGetLastError())) {
                closesocket(tsock);
                queue_frame(streaming::EncodeBridgeFrame(streaming::BridgeFrameType::Close, frame.stream_id));
                break;
            }
            ForwardStream fs;
            fs.id = frame.stream_id;
            fs.sock = tsock;
            fs.connecting = !immediate_ok;
            streams.emplace(frame.stream_id, std::move(fs));
            if (immediate_ok) {
                queue_frame(streaming::EncodeBridgeFrame(streaming::BridgeFrameType::OpenOk, frame.stream_id));
            }
            break;
        }
        case streaming::BridgeFrameType::Data:
            if (auto it = streams.find(frame.stream_id); it != streams.end() && !frame.payload.empty()) {
                it->second.to_target.push_back(std::move(frame.payload));
            }
            break;
        case streaming::BridgeFrameType::Window:
            if (auto it = streams.find(frame.stream_id); it != streams.end() && frame.payload.size() == 4) {
                it->second.send_credit += ReadBe32(frame.payload.data());
            }
            break;
        case streaming::BridgeFrameType::Close:
            if (auto it = streams.find(frame.stream_id); it != streams.end()) {
                it->second.remote_closed = true;
            }
            break;
        default:
            break;
        }
    }

    template <typename QueueFn>
    void Pump(std::size_t pending_outbound_bytes, bool& out_did_work, QueueFn&& queue_frame) {
        std::vector<std::uint32_t> dead_streams;
        for (auto& [sid, fs] : streams) {
            if (fs.sock == INVALID_SOCKET) {
                dead_streams.push_back(sid);
                continue;
            }
            if (fs.connecting) {
                fd_set wfds;
                fd_set efds;
                FD_ZERO(&wfds);
                FD_ZERO(&efds);
                FD_SET(fs.sock, &wfds);
                FD_SET(fs.sock, &efds);
                timeval tv{0, 0};
                if (select(0, nullptr, &wfds, &efds, &tv) > 0) {
                    if (FD_ISSET(fs.sock, &efds)) {
                        fs.local_closed = true;
                        queue_frame(streaming::EncodeBridgeFrame(streaming::BridgeFrameType::Close, sid));
                        dead_streams.push_back(sid);
                        continue;
                    }
                    if (FD_ISSET(fs.sock, &wfds)) {
                        int so_err = 0;
                        int slen = sizeof(so_err);
                        getsockopt(fs.sock, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&so_err), &slen);
                        if (so_err != 0) {
                            fs.local_closed = true;
                            queue_frame(streaming::EncodeBridgeFrame(streaming::BridgeFrameType::Close, sid));
                            dead_streams.push_back(sid);
                            continue;
                        }
                        fs.connecting = false;
                        out_did_work = true;
                        queue_frame(streaming::EncodeBridgeFrame(streaming::BridgeFrameType::OpenOk, sid));
                    }
                }
                if (fs.connecting) {
                    continue;
                }
            }

            while (!fs.to_target.empty()) {
                const std::vector<std::uint8_t>& chunk = fs.to_target.front();
                if (fs.to_target_offset >= chunk.size()) {
                    fs.to_target.pop_front();
                    fs.to_target_offset = 0;
                    continue;
                }
                const int w = send(
                    fs.sock, reinterpret_cast<const char*>(chunk.data() + fs.to_target_offset),
                    static_cast<int>(chunk.size() - fs.to_target_offset), 0);
                if (w < 0) {
                    if (!WouldBlockError(WSAGetLastError())) {
                        fs.local_closed = true;
                        queue_frame(streaming::EncodeBridgeFrame(streaming::BridgeFrameType::Close, sid));
                        dead_streams.push_back(sid);
                    }
                    break;
                }
                if (w == 0) {
                    break;
                }
                out_did_work = true;
                fs.to_target_offset += static_cast<std::size_t>(w);
                fs.consumed_since_window += static_cast<std::uint32_t>(w);
                if (fs.to_target_offset >= chunk.size()) {
                    fs.to_target.pop_front();
                    fs.to_target_offset = 0;
                }
                if (fs.consumed_since_window >= streaming::kBridgeWindowAckThreshold) {
                    queue_frame(streaming::EncodeBridgeWindowFrame(sid, fs.consumed_since_window));
                    fs.consumed_since_window = 0;
                }
            }
            if (fs.local_closed) {
                continue;
            }
            if (fs.consumed_since_window > 0 && fs.to_target.empty()) {
                queue_frame(streaming::EncodeBridgeWindowFrame(sid, fs.consumed_since_window));
                fs.consumed_since_window = 0;
            }
            if (fs.remote_closed && fs.to_target.empty()) {
                dead_streams.push_back(sid);
                continue;
            }
            if (!fs.remote_closed && fs.send_credit > 0 && pending_outbound_bytes < 256u * 1024u) {
                const std::size_t max_read = std::min<std::size_t>({
                    tmp.size(), streaming::kBridgeChunkBytes, static_cast<std::size_t>(fs.send_credit)});
                const int n = recv(fs.sock, reinterpret_cast<char*>(tmp.data()), static_cast<int>(max_read), 0);
                if (n == 0) {
                    fs.local_closed = true;
                    queue_frame(streaming::EncodeBridgeFrame(streaming::BridgeFrameType::Close, sid));
                    dead_streams.push_back(sid);
                } else if (n > 0) {
                    out_did_work = true;
                    fs.send_credit -= static_cast<std::uint32_t>(n);
                    queue_frame(streaming::EncodeBridgeFrame(
                        streaming::BridgeFrameType::Data, sid,
                        std::span<const std::uint8_t>(tmp.data(), static_cast<std::size_t>(n))));
                } else if (!WouldBlockError(WSAGetLastError())) {
                    fs.local_closed = true;
                    queue_frame(streaming::EncodeBridgeFrame(streaming::BridgeFrameType::Close, sid));
                    dead_streams.push_back(sid);
                }
            }
        }
        for (const std::uint32_t dead_id : dead_streams) {
            auto it = streams.find(dead_id);
            if (it != streams.end()) {
                if (it->second.sock != INVALID_SOCKET) {
                    closesocket(it->second.sock);
                }
                streams.erase(it);
            }
        }
    }
};

} // namespace

std::optional<Ipv4Subnet> ParseIpv4Cidr(std::string_view text) {
    const std::string trimmed = Trim(text);
    if (trimmed.empty()) {
        return std::nullopt;
    }
    const std::size_t slash = trimmed.find('/');
    const std::string ip_part = slash == std::string::npos ? trimmed : trimmed.substr(0, slash);
    int prefix = 24;
    if (slash != std::string::npos) {
        const std::string pfx_str = Trim(trimmed.substr(slash + 1));
        if (pfx_str.empty()) {
            return std::nullopt;
        }
        char* end = nullptr;
        const long val = std::strtol(pfx_str.c_str(), &end, 10);
        if (!end || *end != '\0' || val < 8 || val > 32) {
            return std::nullopt;
        }
        prefix = static_cast<int>(val);
    }
    in_addr a{};
    if (inet_pton(AF_INET, ip_part.c_str(), &a) != 1) {
        return std::nullopt;
    }
    const std::uint32_t mask = PrefixToMask(prefix);
    const std::uint32_t net = ntohl(a.s_addr) & mask;
    return Ipv4Subnet{net, mask};
}

std::string FormatIpv4Subnet(const Ipv4Subnet& s) {
    return std::format("{}/{}", pal::net::Address{s.network, 0}.ToString(), MaskPrefixLength(s.mask));
}

bool IsIpInSubnets(std::uint32_t ip_host_order, std::span<const Ipv4Subnet> subnets) {
    for (const Ipv4Subnet& s : subnets) {
        if ((ip_host_order & s.mask) == s.network) {
            return true;
        }
    }
    return false;
}

std::vector<Ipv4Subnet> CollectLocalIpv4Subnets() {
    std::vector<Ipv4Subnet> out;
    ULONG size = 16384;
    std::vector<std::uint8_t> buf(size);
    auto* addrs = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
    if (GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST, nullptr, addrs, &size) == ERROR_BUFFER_OVERFLOW) {
        buf.resize(size);
        addrs = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
        if (GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST, nullptr, addrs, &size) != ERROR_SUCCESS) {
            return out;
        }
    }
    for (const IP_ADAPTER_ADDRESSES* cur = addrs; cur != nullptr; cur = cur->Next) {
        if (cur->OperStatus != IfOperStatusUp || cur->IfType == IF_TYPE_SOFTWARE_LOOPBACK) {
            continue;
        }
        for (const auto* u = cur->FirstUnicastAddress; u != nullptr; u = u->Next) {
            if (!u->Address.lpSockaddr || u->Address.lpSockaddr->sa_family != AF_INET) {
                continue;
            }
            const auto* sin = reinterpret_cast<const sockaddr_in*>(u->Address.lpSockaddr);
            const std::uint32_t ip = ntohl(sin->sin_addr.s_addr);
            if ((ip & 0xFF000000u) == 0x7F000000u) {
                continue;
            }
            const int prefix = std::clamp<int>(u->OnLinkPrefixLength, 8, 32);
            const std::uint32_t mask = PrefixToMask(prefix);
            const Ipv4Subnet sub{ip & mask, mask};
            if (std::none_of(out.begin(), out.end(), [&](const Ipv4Subnet& x) {
                    return x.network == sub.network && x.mask == sub.mask;
                })) {
                out.push_back(sub);
            }
        }
    }
    return out;
}

std::vector<Ipv4Subnet> DetectParentLanSubnets(std::span<const Ipv4Subnet> local_subnets,
                                               std::span<const std::string> extra_cidrs) {
    std::vector<Ipv4Subnet> found;
    auto add_unique = [&](const Ipv4Subnet& sub) {
        if (std::none_of(found.begin(), found.end(), [&](const Ipv4Subnet& x) {
                return x.network == sub.network && x.mask == sub.mask;
            })) {
            found.push_back(sub);
        }
    };

    for (const std::string& raw : extra_cidrs) {
        if (auto parsed = ParseIpv4Cidr(raw)) {
            if (!IsIpInSubnets(parsed->network, local_subnets)) {
                add_unique(*parsed);
            }
        }
    }

    HANDLE icmp = IcmpCreateFile();
    if (icmp != INVALID_HANDLE_VALUE) {
        static constexpr std::array<std::uint32_t, 2> kProbes{0x01010101u, 0x08080808u};
        static constexpr std::array<char, 8> kPayload{'E', 'M', 'U', 'D', 'E', 'N', 'P', 'R'};
        std::array<std::uint8_t, sizeof(ICMP_ECHO_REPLY) + 64> reply_buf{};

        for (const std::uint32_t dst_host : kProbes) {
            bool got_parent_for_probe = false;
            for (UCHAR ttl = 1; ttl <= 3; ++ttl) {
                IP_OPTION_INFORMATION opts{};
                opts.Ttl = ttl;
                const DWORD n = IcmpSendEcho(
                    icmp, htonl(dst_host),
                    const_cast<char*>(kPayload.data()), static_cast<WORD>(kPayload.size()),
                    &opts, reply_buf.data(), static_cast<DWORD>(reply_buf.size()), 450);
                if (n == 0) {
                    continue;
                }
                const auto* reply = reinterpret_cast<const ICMP_ECHO_REPLY*>(reply_buf.data());
                if (reply->Status != IP_SUCCESS && reply->Status != IP_TTL_EXPIRED_TRANSIT) {
                    continue;
                }
                const std::uint32_t hop_ip = ntohl(reply->Address);
                if (streaming::IsPrivateIpv4(hop_ip) && !IsIpInSubnets(hop_ip, local_subnets)) {
                    add_unique(Ipv4Subnet{hop_ip & 0xFFFFFF00u, 0xFFFFFF00u});
                    got_parent_for_probe = true;
                }
            }
            if (got_parent_for_probe) {
                break;
            }
        }
        IcmpCloseHandle(icmp);
    }

    return found;
}

struct ParentLanBridge::Impl {
    struct ClientWorker {
        std::string client_ip;
        std::uint16_t bridge_port = 0;
        std::atomic<bool> connected{false};
        std::atomic<bool> stop{false};
        std::thread thread;
    };

    mutable std::mutex adv_mutex;
    ParentBridgeHostAdvertisement adv;
    std::vector<std::string> extra_subnets;
    std::vector<std::string> detected_subnets_text;
    std::vector<Ipv4Subnet> cached_parent_subnets;

    std::atomic<bool> stop{false};
    bool enable_scanner = true;
    std::uint16_t sibling_bind_port = streaming::kEmudenSiblingPunchPort;
    std::atomic<std::uint16_t> active_sibling_port{0};
    std::thread scanner_thread;
    std::thread sibling_thread;

    std::mutex test_punch_mutex;
    std::vector<std::pair<std::string, std::uint16_t>> test_punch_targets;

    mutable std::mutex workers_mutex;
    std::vector<std::shared_ptr<ClientWorker>> workers;
    std::vector<BridgedClientStatus> sibling_clients;

    ~Impl() {
        StopAll();
    }

    ParentBridgeHostAdvertisement SnapshotAdv() const {
        std::lock_guard lock(adv_mutex);
        return adv;
    }

    std::vector<Ipv4Subnet> SnapshotOrDetectSubnets() {
        std::vector<Ipv4Subnet> subs;
        {
            std::lock_guard lock(adv_mutex);
            subs = cached_parent_subnets;
        }
        if (!subs.empty()) {
            return subs;
        }
        const std::vector<Ipv4Subnet> local_subs = CollectLocalIpv4Subnets();
        std::vector<std::string> extra;
        {
            std::lock_guard lock(adv_mutex);
            extra = extra_subnets;
        }
        subs = DetectParentLanSubnets(local_subs, extra);
        std::vector<std::string> formatted;
        formatted.reserve(subs.size());
        for (const Ipv4Subnet& s : subs) {
            formatted.push_back(FormatIpv4Subnet(s));
        }
        {
            std::lock_guard lock(adv_mutex);
            cached_parent_subnets = subs;
            detected_subnets_text = std::move(formatted);
        }
        return subs;
    }

    void StopAll() {
        stop.store(true, std::memory_order_release);
        if (scanner_thread.joinable()) {
            scanner_thread.join();
        }
        if (sibling_thread.joinable()) {
            sibling_thread.join();
        }
        active_sibling_port.store(0, std::memory_order_release);
        std::vector<std::shared_ptr<ClientWorker>> to_join;
        {
            std::lock_guard lock(workers_mutex);
            sibling_clients.clear();
            for (const auto& w : workers) {
                w->stop.store(true, std::memory_order_release);
                to_join.push_back(w);
            }
            workers.clear();
        }
        for (const auto& w : to_join) {
            if (w->thread.joinable()) {
                w->thread.join();
            }
        }
    }

    void PruneFinishedWorkersLocked(std::vector<std::shared_ptr<ClientWorker>>& to_join) {
        for (auto it = workers.begin(); it != workers.end();) {
            if ((*it)->stop.load(std::memory_order_acquire)) {
                to_join.push_back(*it);
                it = workers.erase(it);
            } else {
                ++it;
            }
        }
    }

    void ConnectToClient(std::string client_ip, std::uint16_t bridge_port) {
        if (stop.load(std::memory_order_acquire) || client_ip.empty() || bridge_port == 0) {
            return;
        }
        std::vector<std::shared_ptr<ClientWorker>> to_join;
        {
            std::lock_guard lock(workers_mutex);
            PruneFinishedWorkersLocked(to_join);
            for (const auto& w : workers) {
                if (w->client_ip == client_ip && w->bridge_port == bridge_port &&
                    !w->stop.load(std::memory_order_acquire)) {
                    for (auto& dead : to_join) {
                        if (dead->thread.joinable()) {
                            dead->thread.join();
                        }
                    }
                    return;
                }
                if (w->client_ip == client_ip && w->bridge_port != bridge_port) {
                    w->stop.store(true, std::memory_order_release);
                }
            }
            auto w = std::make_shared<ClientWorker>();
            w->client_ip = client_ip;
            w->bridge_port = bridge_port;
            w->thread = std::thread([this, w] { RunClientWorker(w); });
            workers.push_back(std::move(w));
        }
        for (auto& dead : to_join) {
            if (dead->thread.joinable()) {
                dead->thread.join();
            }
        }
    }

    void RunScannerLoop() {
        WSADATA wsa{};
        WSAStartup(MAKEWORD(2, 2), &wsa);

        SOCKET udp = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (udp == INVALID_SOCKET) {
            return;
        }
        int bcast = 1;
        setsockopt(udp, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&bcast), sizeof(bcast));
        sockaddr_in bind_addr{};
        bind_addr.sin_family = AF_INET;
        bind_addr.sin_addr.s_addr = htonl(INADDR_ANY);
        bind_addr.sin_port = htons(0);
        if (bind(udp, reinterpret_cast<const sockaddr*>(&bind_addr), sizeof(bind_addr)) != 0) {
            closesocket(udp);
            return;
        }

        std::vector<Ipv4Subnet> cached_subnets;
        auto last_detect = std::chrono::steady_clock::now() - std::chrono::seconds(120);
        auto last_scan = std::chrono::steady_clock::now() - std::chrono::seconds(120);
        std::array<char, 2048> rx{};

        auto drain_replies = [&](int wait_ms) {
            fd_set fds;
            FD_ZERO(&fds);
            FD_SET(udp, &fds);
            timeval tv{0, wait_ms * 1000};
            if (select(0, &fds, nullptr, nullptr, &tv) <= 0) {
                return;
            }
            while (true) {
                u_long avail = 0;
                if (ioctlsocket(udp, FIONREAD, &avail) != 0 || avail == 0) {
                    break;
                }
                sockaddr_in from{};
                int flen = sizeof(from);
                const int n = recvfrom(udp, rx.data(), static_cast<int>(rx.size()), 0,
                                       reinterpret_cast<sockaddr*>(&from), &flen);
                if (n <= 0) {
                    break;
                }
                const std::uint32_t from_ip = ntohl(from.sin_addr.s_addr);
                if (!streaming::IsPrivateOrLoopbackIpv4(from_ip)) {
                    continue;
                }
                const std::string_view msg(rx.data(), static_cast<std::size_t>(n));
                if (!msg.starts_with(streaming::kEmudenClientBridgePrefix)) {
                    continue;
                }
                const std::string_view json_part = msg.substr(streaming::kEmudenClientBridgePrefix.size());
                const std::optional<JsonValue> parsed = ParseJson(json_part);
                if (!parsed || parsed->kind != JsonValue::Kind::Object) {
                    continue;
                }
                const JsonValue* bp = parsed->Find("bridge_port");
                if (!bp || bp->kind != JsonValue::Kind::Number) {
                    continue;
                }
                const int port_int = static_cast<int>(bp->number);
                if (port_int <= 0 || port_int > 65535) {
                    continue;
                }
                const std::string from_ip_str = pal::net::Address{from_ip, 0}.ToString();
                ConnectToClient(from_ip_str, static_cast<std::uint16_t>(port_int));
            }
        };

        while (!stop.load(std::memory_order_acquire)) {
            const auto now = std::chrono::steady_clock::now();
            if (now - last_detect >= std::chrono::seconds(60)) {
                last_detect = now;
                const std::vector<Ipv4Subnet> local_subs = CollectLocalIpv4Subnets();
                std::vector<std::string> extra;
                {
                    std::lock_guard lock(adv_mutex);
                    extra = extra_subnets;
                }
                cached_subnets = DetectParentLanSubnets(local_subs, extra);
                std::vector<std::string> formatted;
                formatted.reserve(cached_subnets.size());
                for (const Ipv4Subnet& s : cached_subnets) {
                    formatted.push_back(FormatIpv4Subnet(s));
                }
                {
                    std::lock_guard lock(adv_mutex);
                    cached_parent_subnets = cached_subnets;
                    detected_subnets_text = std::move(formatted);
                }
                if (!cached_subnets.empty()) {
                    log::Info("host", "Detected {} parent LAN subnet(s) for cross-router bridge (first={})",
                              cached_subnets.size(), FormatIpv4Subnet(cached_subnets.front()));
                }
            }

            const bool has_clients = !BridgedClientsSnapshot(false).empty();
            const auto scan_interval = has_clients ? std::chrono::seconds(15) : std::chrono::seconds(5);
            if (!cached_subnets.empty() && now - last_scan >= scan_interval) {
                last_scan = now;
                const ParentBridgeHostAdvertisement a = SnapshotAdv();
                const std::string hello_pkt =
                    std::string(streaming::kEmudenHostHelloPrefix) + BuildHostAnnouncementJson(a);

                for (const Ipv4Subnet& sub : cached_subnets) {
                    const std::uint32_t host_count = std::min<std::uint32_t>(~sub.mask, 1023u);
                    int batch = 0;
                    for (std::uint32_t offset = 1; offset < host_count && !stop.load(std::memory_order_acquire);
                         ++offset) {
                        sockaddr_in dst{};
                        dst.sin_family = AF_INET;
                        dst.sin_addr.s_addr = htonl(sub.network | offset);
                        dst.sin_port = htons(streaming::kEmudenClientBeaconPort);
                        sendto(udp, hello_pkt.data(), static_cast<int>(hello_pkt.size()), 0,
                               reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
                        if (++batch >= 32) {
                            batch = 0;
                            drain_replies(15);
                        }
                    }
                    drain_replies(30);
                }
            } else {
                drain_replies(200);
            }
        }

        closesocket(udp);
    }

    void RunSiblingLoop() {
        WSADATA wsa{};
        WSAStartup(MAKEWORD(2, 2), &wsa);

        SOCKET udp = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (udp == INVALID_SOCKET) {
            return;
        }
        int reuse = 1;
        int bcast = 1;
        int rcvbuf = 2 * 1024 * 1024;
        setsockopt(udp, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));
        setsockopt(udp, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&bcast), sizeof(bcast));
        setsockopt(udp, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&rcvbuf), sizeof(rcvbuf));

        auto try_bind = [&](std::uint16_t p) -> bool {
            sockaddr_in a{};
            a.sin_family = AF_INET;
            a.sin_addr.s_addr = htonl(INADDR_ANY);
            a.sin_port = htons(p);
            return bind(udp, reinterpret_cast<const sockaddr*>(&a), sizeof(a)) == 0;
        };
        if (!try_bind(sibling_bind_port) && (sibling_bind_port == 0 || !try_bind(0))) {
            closesocket(udp);
            return;
        }
        (void)SetNonBlocking(udp);

        sockaddr_in bound{};
        int blen = sizeof(bound);
        if (getsockname(udp, reinterpret_cast<sockaddr*>(&bound), &blen) == 0) {
            active_sibling_port.store(ntohs(bound.sin_port), std::memory_order_release);
        }
        log::Info("host", "ParentLanBridge sibling UDP hole-punch listening on port {}", active_sibling_port.load());

        struct SiblingPeer {
            sockaddr_in addr{};
            std::string ip_str;
            std::uint16_t port = 0;
            std::uint32_t session_id = 0;
            bool handshake_acked = false;
            bool hello_queued = false;
            streaming::UdpReliableLink link{1};
            std::vector<std::uint8_t> rx_buf;
            HostForwardMux mux;
            std::chrono::steady_clock::time_point last_rx{};
        };

        std::map<std::uint64_t, SiblingPeer> peers;
        std::random_device rd;
        std::uint32_t seq_seed = static_cast<std::uint32_t>(rd()) | 1u;

        auto make_peer_key = [](std::uint32_t ip_host, std::uint16_t port) -> std::uint64_t {
            return (static_cast<std::uint64_t>(ip_host) << 16) | port;
        };

        auto update_client_status = [&] {
            std::vector<BridgedClientStatus> list;
            for (const auto& [k, sp] : peers) {
                list.push_back({sp.ip_str, sp.port, sp.handshake_acked});
            }
            std::lock_guard lock(workers_mutex);
            sibling_clients = std::move(list);
        };

        auto queue_hello_if_ready = [&](SiblingPeer& sp, const ParentBridgeHostAdvertisement& cur_adv) {
            if (!sp.handshake_acked || sp.hello_queued) {
                return;
            }
            sp.hello_queued = true;
            const std::string hello_json = BuildHostAnnouncementJson(cur_adv, sp.session_id, sp.ip_str);
            const auto frame = streaming::EncodeBridgeFrame(
                streaming::BridgeFrameType::Hello, 0,
                std::span<const std::uint8_t>(
                    reinterpret_cast<const std::uint8_t*>(hello_json.data()), hello_json.size()));
            sp.link.QueueSend(frame);
            log::Info("host", "ParentLanBridge sibling UDP bridge established with {}:{} (session={})",
                      sp.ip_str, sp.port, sp.session_id);
            update_client_status();
        };

        auto send_host_punch = [&](const sockaddr_in& dst,
                                   const ParentBridgeHostAdvertisement& cur_adv,
                                   std::uint32_t sid,
                                   std::string_view obs_ip) {
            const std::string pkt =
                std::string(streaming::kEmudenHostPunchPrefix) + BuildHostAnnouncementJson(cur_adv, sid, obs_ip);
            sendto(udp, pkt.data(), static_cast<int>(pkt.size()), 0,
                   reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
        };

        std::array<std::uint8_t, 2048> rx{};
        auto last_scan = std::chrono::steady_clock::now() - std::chrono::seconds(60);

        while (!stop.load(std::memory_order_acquire)) {
            bool did_work = false;
            const auto now = std::chrono::steady_clock::now();
            const double now_s = pal::NowSeconds();
            const ParentBridgeHostAdvertisement cur_adv = SnapshotAdv();

            // 0. Drain any test punch targets.
            {
                std::vector<std::pair<std::string, std::uint16_t>> targets;
                {
                    std::lock_guard lock(test_punch_mutex);
                    targets.swap(test_punch_targets);
                }
                for (const auto& [ip_str, port] : targets) {
                    in_addr ia{};
                    if (inet_pton(AF_INET, ip_str.c_str(), &ia) == 1 && port != 0) {
                        sockaddr_in sa{};
                        sa.sin_family = AF_INET;
                        sa.sin_addr = ia;
                        sa.sin_port = htons(port);
                        send_host_punch(sa, cur_adv, 0, {});
                        did_work = true;
                    }
                }
            }

            // 1. Drain incoming sibling UDP datagrams.
            bool peers_changed = false;
            while (true) {
                sockaddr_in from{};
                int flen = sizeof(from);
                const int n = recvfrom(udp, reinterpret_cast<char*>(rx.data()), static_cast<int>(rx.size()), 0,
                                       reinterpret_cast<sockaddr*>(&from), &flen);
                if (n <= 0) {
                    break;
                }
                did_work = true;
                const std::uint32_t from_ip = ntohl(from.sin_addr.s_addr);
                const std::uint16_t from_port = ntohs(from.sin_port);
                if (!streaming::IsPrivateOrLoopbackIpv4(from_ip) || from_port == 0) {
                    continue;
                }
                const std::span<const std::uint8_t> dgram(rx.data(), static_cast<std::size_t>(n));
                const std::uint64_t key = make_peer_key(from_ip, from_port);

                if (streaming::UdpReliableLink::IsReliablePacket(dgram)) {
                    auto it = peers.find(key);
                    if (it == peers.end()) {
                        continue;
                    }
                    SiblingPeer& sp = it->second;
                    if (!sp.link.OnDatagram(dgram, now_s)) {
                        log::Info("host", "ParentLanBridge sibling peer {}:{} reset/closed", sp.ip_str, sp.port);
                        peers.erase(it);
                        peers_changed = true;
                        continue;
                    }
                    sp.last_rx = now;
                    sp.handshake_acked = true;
                    queue_hello_if_ready(sp, cur_adv);
                    const auto chunk = sp.link.TakeReceived();
                    if (!chunk.empty()) {
                        sp.rx_buf.insert(sp.rx_buf.end(), chunk.begin(), chunk.end());
                    }
                    continue;
                }

                const std::string_view msg(reinterpret_cast<const char*>(rx.data()), static_cast<std::size_t>(n));
                if (!msg.starts_with(streaming::kEmudenClientPunchPrefix)) {
                    continue;
                }
                std::uint32_t client_sid = 0;
                if (const auto parsed = ParseJson(msg.substr(streaming::kEmudenClientPunchPrefix.size()));
                    parsed && parsed->kind == JsonValue::Kind::Object) {
                    if (const JsonValue* sv = parsed->Find("session_id");
                        sv && sv->kind == JsonValue::Kind::Number && sv->number > 0.0) {
                        client_sid = static_cast<std::uint32_t>(sv->number);
                    }
                }

                auto it = peers.find(key);
                if (it == peers.end() ||
                    (client_sid == 0 && it->second.handshake_acked &&
                     now - it->second.last_rx > std::chrono::seconds(4))) {
                    const std::string connect_ip = !cur_adv.target_connect_ip.empty()
                                                       ? cur_adv.target_connect_ip
                                                       : (!cur_adv.local_ip.empty() ? cur_adv.local_ip
                                                                                    : std::string("127.0.0.1"));
                    SiblingPeer& sp = peers[key];
                    sp.addr = from;
                    sp.ip_str = pal::net::Address{from_ip, 0}.ToString();
                    sp.port = from_port;
                    sp.session_id = (seq_seed += 0x9E37u);
                    if (sp.session_id == 0) {
                        sp.session_id = 1;
                    }
                    sp.handshake_acked = false;
                    sp.hello_queued = false;
                    sp.link.Reset(sp.session_id);
                    sp.rx_buf.clear();
                    sp.mux.CloseAll();
                    sp.mux.connect_ip = connect_ip;
                    sp.last_rx = now;
                    it = peers.find(key);
                    peers_changed = true;
                }

                SiblingPeer& sp = it->second;
                sp.last_rx = now;
                if (client_sid == sp.session_id && client_sid != 0) {
                    sp.handshake_acked = true;
                    queue_hello_if_ready(sp, cur_adv);
                } else {
                    send_host_punch(sp.addr, cur_adv, sp.session_id, sp.ip_str);
                }
            }

            // 2. Process decoded frames, pump sockets, flush UDP reliable packets, expire silent peers.
            for (auto it = peers.begin(); it != peers.end();) {
                SiblingPeer& sp = it->second;
                if (now - sp.last_rx >= std::chrono::seconds(25)) {
                    const auto rst = sp.link.BuildRstPacket();
                    sendto(udp, reinterpret_cast<const char*>(rst.data()), static_cast<int>(rst.size()), 0,
                           reinterpret_cast<const sockaddr*>(&sp.addr), sizeof(sp.addr));
                    log::Info("host", "ParentLanBridge sibling peer {}:{} timed out", sp.ip_str, sp.port);
                    it = peers.erase(it);
                    peers_changed = true;
                    continue;
                }

                streaming::BridgeFrame frame;
                bool proto_err = false;
                while (streaming::TryDecodeBridgeFrame(sp.rx_buf, frame, &proto_err)) {
                    did_work = true;
                    sp.mux.HandleFrame(frame, cur_adv, [&](const std::vector<std::uint8_t>& out) {
                        sp.link.QueueSend(out);
                    });
                }
                if (proto_err) {
                    it = peers.erase(it);
                    peers_changed = true;
                    continue;
                }

                if (sp.handshake_acked) {
                    sp.mux.Pump(sp.link.PendingSendBytes(), did_work, [&](const std::vector<std::uint8_t>& out) {
                        sp.link.QueueSend(out);
                    });
                }
                auto outgoing = sp.link.PollOutgoing(now_s);
                if (!outgoing.empty()) {
                    did_work = true;
                    for (const auto& pkt : outgoing) {
                        sendto(udp, reinterpret_cast<const char*>(pkt.data()), static_cast<int>(pkt.size()), 0,
                               reinterpret_cast<const sockaddr*>(&sp.addr), sizeof(sp.addr));
                    }
                }
                ++it;
            }
            if (peers_changed) {
                update_client_status();
            }

            // 3. Periodic parent-subnet punch sweep so sibling-NAT clients discover us too.
            if (enable_scanner) {
                const bool has_acked = std::any_of(peers.begin(), peers.end(), [](const auto& kv) {
                    return kv.second.handshake_acked;
                });
                const auto scan_interval = has_acked ? std::chrono::seconds(15) : std::chrono::seconds(4);
                if (now - last_scan >= scan_interval) {
                    last_scan = now;
                    const std::vector<Ipv4Subnet> subs = SnapshotOrDetectSubnets();
                    if (!subs.empty()) {
                        const std::string hello_pkt =
                            std::string(streaming::kEmudenHostPunchPrefix) + BuildHostAnnouncementJson(cur_adv);
                        for (const Ipv4Subnet& sub : subs) {
                            const std::uint32_t host_count = std::min<std::uint32_t>(~sub.mask, 1023u);
                            int batch = 0;
                            for (std::uint32_t offset = 1;
                                 offset < host_count && !stop.load(std::memory_order_acquire); ++offset) {
                                sockaddr_in dst{};
                                dst.sin_family = AF_INET;
                                dst.sin_addr.s_addr = htonl(sub.network | offset);
                                dst.sin_port = htons(streaming::kEmudenSiblingPunchPort);
                                sendto(udp, hello_pkt.data(), static_cast<int>(hello_pkt.size()), 0,
                                       reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
                                if (++batch >= 32) {
                                    batch = 0;
                                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                                }
                            }
                        }
                        did_work = true;
                    }
                }
            }

            if (!did_work) {
                std::this_thread::sleep_for(std::chrono::milliseconds(peers.empty() ? 10 : 1));
            }
        }

        for (auto& [k, sp] : peers) {
            const auto rst = sp.link.BuildRstPacket();
            sendto(udp, reinterpret_cast<const char*>(rst.data()), static_cast<int>(rst.size()), 0,
                   reinterpret_cast<const sockaddr*>(&sp.addr), sizeof(sp.addr));
        }
        peers.clear();
        update_client_status();
        closesocket(udp);
    }

    std::vector<BridgedClientStatus> BridgedClientsSnapshot(bool include_disconnected) const {
        std::vector<BridgedClientStatus> out;
        std::lock_guard lock(workers_mutex);
        for (const auto& w : workers) {
            if (!include_disconnected && !w->connected.load(std::memory_order_acquire)) {
                continue;
            }
            if (w->stop.load(std::memory_order_acquire)) {
                continue;
            }
            out.push_back({w->client_ip, w->bridge_port, w->connected.load(std::memory_order_acquire)});
        }
        for (const BridgedClientStatus& s : sibling_clients) {
            if (!include_disconnected && !s.connected) {
                continue;
            }
            out.push_back(s);
        }
        return out;
    }

    void RunClientWorker(const std::shared_ptr<ClientWorker>& worker) {
        WSADATA wsa{};
        WSAStartup(MAKEWORD(2, 2), &wsa);

        in_addr dst_addr{};
        if (inet_pton(AF_INET, worker->client_ip.c_str(), &dst_addr) != 1) {
            worker->stop.store(true, std::memory_order_release);
            return;
        }

        SOCKET bridge = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (bridge == INVALID_SOCKET) {
            worker->stop.store(true, std::memory_order_release);
            return;
        }
        struct BridgeCloser {
            SOCKET s;
            ~BridgeCloser() {
                if (s != INVALID_SOCKET) {
                    closesocket(s);
                }
            }
        } closer{bridge};

        DWORD conn_tmo = 3000;
        setsockopt(bridge, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&conn_tmo), sizeof(conn_tmo));
        setsockopt(bridge, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&conn_tmo), sizeof(conn_tmo));
        int nodelay = 1;
        setsockopt(bridge, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));

        sockaddr_in sa{};
        sa.sin_family = AF_INET;
        sa.sin_addr = dst_addr;
        sa.sin_port = htons(worker->bridge_port);
        if (connect(bridge, reinterpret_cast<const sockaddr*>(&sa), sizeof(sa)) != 0) {
            worker->stop.store(true, std::memory_order_release);
            return;
        }

        (void)SetNonBlocking(bridge);
        worker->connected.store(true, std::memory_order_release);

        const ParentBridgeHostAdvertisement a = SnapshotAdv();
        const std::string connect_ip = !a.target_connect_ip.empty()
                                           ? a.target_connect_ip
                                           : (!a.local_ip.empty() ? a.local_ip : std::string("127.0.0.1"));
        const std::string hello_json = BuildHostAnnouncementJson(a);

        HostForwardMux mux;
        mux.connect_ip = connect_ip;

        std::deque<std::vector<std::uint8_t>> to_bridge;
        std::size_t to_bridge_offset = 0;
        auto queue_frame = [&](std::vector<std::uint8_t> f) {
            if (!f.empty()) {
                to_bridge.push_back(std::move(f));
            }
        };
        queue_frame(streaming::EncodeBridgeFrame(
            streaming::BridgeFrameType::Hello, 0,
            std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(hello_json.data()),
                                          hello_json.size())));

        log::Info("host", "ParentLanBridge connected to client {}:{}", worker->client_ip, worker->bridge_port);

        std::vector<std::uint8_t> rx_buf;
        rx_buf.reserve(8192);
        std::array<std::uint8_t, 32768> tmp{};
        auto last_rx_time = std::chrono::steady_clock::now();

        while (!stop.load(std::memory_order_acquire) && !worker->stop.load(std::memory_order_acquire)) {
            bool did_work = false;
            const auto now = std::chrono::steady_clock::now();
            if (now - last_rx_time >= std::chrono::seconds(25)) {
                break;
            }

            for (int r = 0; r < 8; ++r) {
                const int n = recv(bridge, reinterpret_cast<char*>(tmp.data()), static_cast<int>(tmp.size()), 0);
                if (n == 0) {
                    worker->stop.store(true, std::memory_order_release);
                    break;
                }
                if (n < 0) {
                    if (!WouldBlockError(WSAGetLastError())) {
                        worker->stop.store(true, std::memory_order_release);
                    }
                    break;
                }
                did_work = true;
                last_rx_time = now;
                rx_buf.insert(rx_buf.end(), tmp.begin(), tmp.begin() + n);
            }
            if (worker->stop.load(std::memory_order_acquire)) {
                break;
            }

            streaming::BridgeFrame frame;
            bool proto_err = false;
            while (streaming::TryDecodeBridgeFrame(rx_buf, frame, &proto_err)) {
                did_work = true;
                mux.HandleFrame(frame, adv, queue_frame);
            }
            if (proto_err) {
                break;
            }

            mux.Pump(to_bridge.size() * streaming::kBridgeChunkBytes, did_work, queue_frame);

            bool bridge_dead = false;
            while (!to_bridge.empty()) {
                const std::vector<std::uint8_t>& front = to_bridge.front();
                if (to_bridge_offset >= front.size()) {
                    to_bridge.pop_front();
                    to_bridge_offset = 0;
                    continue;
                }
                const int sent = send(
                    bridge,
                    reinterpret_cast<const char*>(front.data() + to_bridge_offset),
                    static_cast<int>(front.size() - to_bridge_offset), 0);
                if (sent < 0) {
                    if (!WouldBlockError(WSAGetLastError())) {
                        bridge_dead = true;
                    }
                    break;
                }
                if (sent == 0) {
                    break;
                }
                did_work = true;
                to_bridge_offset += static_cast<std::size_t>(sent);
                if (to_bridge_offset >= front.size()) {
                    to_bridge.pop_front();
                    to_bridge_offset = 0;
                }
            }
            if (bridge_dead) {
                break;
            }

            if (!did_work) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }

        mux.CloseAll();
        worker->connected.store(false, std::memory_order_release);
        worker->stop.store(true, std::memory_order_release);
        log::Info("host", "ParentLanBridge disconnected from client {}:{}", worker->client_ip, worker->bridge_port);
    }
};

ParentLanBridge::ParentLanBridge() : impl_(std::make_unique<Impl>()) {}

ParentLanBridge::~ParentLanBridge() {
    Stop();
}

void ParentLanBridge::Start(ParentBridgeHostAdvertisement adv,
                            std::vector<std::string> extra_parent_subnets,
                            bool enable_scanner,
                            std::uint16_t sibling_port) {
    Stop();
    impl_->stop.store(false, std::memory_order_release);
    impl_->enable_scanner = enable_scanner;
    impl_->sibling_bind_port = sibling_port;
    {
        std::lock_guard lock(impl_->adv_mutex);
        impl_->adv = std::move(adv);
        impl_->extra_subnets = std::move(extra_parent_subnets);
        impl_->detected_subnets_text.clear();
        impl_->cached_parent_subnets.clear();
    }
    if (enable_scanner) {
        impl_->scanner_thread = std::thread([this] { impl_->RunScannerLoop(); });
    }
    impl_->sibling_thread = std::thread([this] { impl_->RunSiblingLoop(); });
}

void ParentLanBridge::Stop() {
    if (impl_) {
        impl_->StopAll();
    }
}

void ParentLanBridge::UpdateAdvertisement(ParentBridgeHostAdvertisement adv) {
    if (impl_) {
        std::lock_guard lock(impl_->adv_mutex);
        impl_->adv = std::move(adv);
    }
}

void ParentLanBridge::ConnectToClient(std::string client_ip, std::uint16_t bridge_port) {
    if (impl_) {
        impl_->ConnectToClient(std::move(client_ip), bridge_port);
    }
}

void ParentLanBridge::SendSiblingPunchToForTest(std::string client_ip, std::uint16_t port) {
    if (impl_) {
        std::lock_guard lock(impl_->test_punch_mutex);
        impl_->test_punch_targets.emplace_back(std::move(client_ip), port);
    }
}

std::uint16_t ParentLanBridge::SiblingPort() const {
    return impl_ ? impl_->active_sibling_port.load(std::memory_order_acquire) : 0;
}

std::vector<std::string> ParentLanBridge::ParentSubnets() const {
    if (!impl_) {
        return {};
    }
    std::lock_guard lock(impl_->adv_mutex);
    return impl_->detected_subnets_text;
}

std::vector<BridgedClientStatus> ParentLanBridge::BridgedClients() const {
    if (!impl_) {
        return {};
    }
    return impl_->BridgedClientsSnapshot(true);
}

bool ParentLanBridge::HasBridgedClientIp(std::string_view ip) const {
    if (!impl_ || ip.empty()) {
        return false;
    }
    std::lock_guard lock(impl_->workers_mutex);
    const bool in_tcp = std::any_of(impl_->workers.begin(), impl_->workers.end(), [&](const auto& w) {
        return !w->stop.load(std::memory_order_acquire) && w->client_ip == ip;
    });
    const bool in_udp = std::any_of(impl_->sibling_clients.begin(), impl_->sibling_clients.end(),
                                    [&](const BridgedClientStatus& s) { return s.connected && s.client_ip == ip; });
    return in_tcp || in_udp;
}

} // namespace den::host
