// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "den/platform/net.h"

#include <winsock2.h>
#include <ws2tcpip.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>
#include <string>

namespace den::pal::net {

namespace {

void EnsureWinsock() {
    static std::once_flag once;
    std::call_once(once, [] {
        WSADATA data{};
        WSAStartup(MAKEWORD(2, 2), &data);
    });
}

bool WouldBlockWin() {
    const int err = WSAGetLastError();
    return err == WSAEWOULDBLOCK || err == WSAEINPROGRESS || err == WSAEALREADY;
}

class WinTcpSocket final : public TcpSocket {
public:
    WinTcpSocket(SOCKET sock, std::string peer_addr, std::uint16_t peer_port, int timeout_ms)
        : sock_(sock),
          peer_addr_(std::move(peer_addr)),
          peer_port_(peer_port),
          timeout_ms_(std::max(1, timeout_ms)) {
        const int nodelay = 1;
        setsockopt(sock_, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));
    }

    ~WinTcpSocket() override {
        Close();
    }

    bool IsOpen() const override {
        return !closed_.load(std::memory_order_acquire) && sock_ != INVALID_SOCKET;
    }

    void SetTimeoutMs(int timeout_ms) override {
        timeout_ms_.store(std::max(1, timeout_ms), std::memory_order_relaxed);
    }

    bool Send(std::span<const std::uint8_t> data) override {
        if (!IsOpen()) {
            return false;
        }
        std::size_t sent_total = 0;
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms_.load(std::memory_order_relaxed));

        while (sent_total < data.size()) {
            if (closed_.load(std::memory_order_acquire)) {
                return false;
            }
            const auto remaining_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                          deadline - std::chrono::steady_clock::now())
                                          .count();
            if (remaining_ms <= 0) {
                return false;
            }
            WSAPOLLFD pfd{};
            pfd.fd = sock_;
            pfd.events = POLLOUT;
            const int slice = static_cast<int>(std::min<long long>(remaining_ms, 100));
            const int pr = WSAPoll(&pfd, 1, slice);
            if (pr < 0 || (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
                Close();
                return false;
            }
            if (pr == 0) {
                continue;
            }
            const int chunk = static_cast<int>(std::min<std::size_t>(data.size() - sent_total, 1u << 20));
            const int n = ::send(sock_, reinterpret_cast<const char*>(data.data() + sent_total), chunk, 0);
            if (n > 0) {
                sent_total += static_cast<std::size_t>(n);
            } else if (n == 0 || !WouldBlockWin()) {
                Close();
                return false;
            }
        }
        return true;
    }

    long Receive(std::span<std::uint8_t> out) override {
        if (!IsOpen() || out.empty()) {
            return -1;
        }
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms_.load(std::memory_order_relaxed));

        while (true) {
            if (closed_.load(std::memory_order_acquire)) {
                return -1;
            }
            const auto remaining_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                          deadline - std::chrono::steady_clock::now())
                                          .count();
            if (remaining_ms <= 0) {
                return 0;
            }
            WSAPOLLFD pfd{};
            pfd.fd = sock_;
            pfd.events = POLLIN;
            const int slice = static_cast<int>(std::min<long long>(remaining_ms, 100));
            const int pr = WSAPoll(&pfd, 1, slice);
            if (pr < 0) {
                Close();
                return -1;
            }
            if (pr == 0) {
                continue;
            }
            if ((pfd.revents & (POLLERR | POLLNVAL)) != 0) {
                Close();
                return -1;
            }
            const int n = ::recv(sock_, reinterpret_cast<char*>(out.data()),
                                 static_cast<int>(std::min<std::size_t>(out.size(), 1u << 20)), 0);
            if (n > 0) {
                return static_cast<long>(n);
            }
            if (n == 0) {
                Close();
                return -1;
            }
            if (!WouldBlockWin()) {
                Close();
                return -1;
            }
        }
    }

    bool ReceiveExact(std::span<std::uint8_t> out) override {
        std::size_t offset = 0;
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms_.load(std::memory_order_relaxed));
        while (offset < out.size()) {
            if (std::chrono::steady_clock::now() >= deadline) {
                return false;
            }
            const long got = Receive(out.subspan(offset));
            if (got <= 0) {
                return false;
            }
            offset += static_cast<std::size_t>(got);
        }
        return true;
    }

    void Close() override {
        std::lock_guard lock(close_mu_);
        closed_.store(true, std::memory_order_release);
        if (sock_ != INVALID_SOCKET) {
            ::shutdown(sock_, SD_BOTH);
            ::closesocket(sock_);
            sock_ = INVALID_SOCKET;
        }
    }

    std::string PeerAddress() const override {
        return peer_addr_;
    }

    std::uint16_t PeerPort() const override {
        return peer_port_;
    }

private:
    SOCKET sock_ = INVALID_SOCKET;
    std::string peer_addr_;
    std::uint16_t peer_port_ = 0;
    std::atomic<int> timeout_ms_{5000};
    std::atomic<bool> closed_{false};
    std::mutex close_mu_;
};

} // namespace

Result<std::unique_ptr<TcpSocket>> ConnectTcp(const std::string& address,
                                              std::uint16_t port,
                                              int timeout_ms) {
    EnsureWinsock();
    if (address.empty() || port == 0) {
        return Status::Fail("Invalid TCP destination address or port.");
    }

    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;

    const std::string port_str = std::to_string(port);
    addrinfo* list = nullptr;
    const int gai = ::getaddrinfo(address.c_str(), port_str.c_str(), &hints, &list);
    if (gai != 0 || !list) {
        return Status::Fail("Could not resolve TCP host: " + address);
    }

    SOCKET connected = INVALID_SOCKET;
    const int eff_timeout = std::max(50, timeout_ms);
    for (addrinfo* rp = list; rp != nullptr; rp = rp->ai_next) {
        SOCKET s = ::socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
        if (s == INVALID_SOCKET) {
            continue;
        }
        u_long nonblock = 1;
        ioctlsocket(s, FIONBIO, &nonblock);

        const int rc = ::connect(s, rp->ai_addr, static_cast<int>(rp->ai_addrlen));
        if (rc == 0) {
            connected = s;
            break;
        }
        if (WouldBlockWin()) {
            WSAPOLLFD pfd{};
            pfd.fd = s;
            pfd.events = POLLOUT;
            const int pr = WSAPoll(&pfd, 1, eff_timeout);
            if (pr > 0 && (pfd.revents & POLLOUT) != 0) {
                int so_err = 0;
                int err_len = sizeof(so_err);
                if (getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&so_err), &err_len) == 0 &&
                    so_err == 0) {
                    connected = s;
                    break;
                }
            }
        }
        ::closesocket(s);
    }
    ::freeaddrinfo(list);

    if (connected == INVALID_SOCKET) {
        return Status::Fail("TCP connect timed out or refused for " + address + ":" + port_str);
    }
    return std::unique_ptr<TcpSocket>(new WinTcpSocket(connected, address, port, eff_timeout));
}

std::optional<std::uint32_t> ResolveIpv4(std::string_view host) {
    if (host.empty()) {
        return std::nullopt;
    }
    const std::string host_str(host);
    if (const auto parsed = Address::Parse(host_str)) {
        return parsed->ip;
    }
    EnsureWinsock();
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    addrinfo* list = nullptr;
    if (::getaddrinfo(host_str.c_str(), nullptr, &hints, &list) != 0 || !list) {
        return std::nullopt;
    }
    std::optional<std::uint32_t> out;
    for (addrinfo* rp = list; rp != nullptr; rp = rp->ai_next) {
        if (rp->ai_family == AF_INET && rp->ai_addr && rp->ai_addrlen >= sizeof(sockaddr_in)) {
            const auto* sin = reinterpret_cast<const sockaddr_in*>(rp->ai_addr);
            const std::uint32_t ip = ntohl(sin->sin_addr.s_addr);
            if (ip != 0) {
                out = ip;
                break;
            }
        }
    }
    ::freeaddrinfo(list);
    return out;
}

} // namespace den::pal::net
