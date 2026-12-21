// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "den/platform/net.h"

#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>
#include <string>

namespace den::pal::net {

namespace {

bool WouldBlockPosix() {
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINPROGRESS || errno == EINTR;
}

class PosixTcpSocket final : public TcpSocket {
public:
    PosixTcpSocket(int fd, std::string peer_addr, std::uint16_t peer_port, int timeout_ms)
        : fd_(fd),
          peer_addr_(std::move(peer_addr)),
          peer_port_(peer_port),
          timeout_ms_(std::max(1, timeout_ms)) {
        const int nodelay = 1;
        setsockopt(fd_, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
    }

    ~PosixTcpSocket() override {
        Close();
    }

    bool IsOpen() const override {
        return !closed_.load(std::memory_order_acquire) && fd_ >= 0;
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
            pollfd pfd{};
            pfd.fd = fd_;
            pfd.events = POLLOUT;
            const int slice = static_cast<int>(std::min<long long>(remaining_ms, 100));
            const int pr = ::poll(&pfd, 1, slice);
            if (pr < 0) {
                if (errno == EINTR) {
                    continue;
                }
                Close();
                return false;
            }
            if (pr == 0) {
                continue;
            }
            if ((pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
                Close();
                return false;
            }
            const std::size_t chunk = std::min<std::size_t>(data.size() - sent_total, 1u << 20);
#ifdef MSG_NOSIGNAL
            const ssize_t n = ::send(fd_, data.data() + sent_total, chunk, MSG_NOSIGNAL);
#else
            const ssize_t n = ::send(fd_, data.data() + sent_total, chunk, 0);
#endif
            if (n > 0) {
                sent_total += static_cast<std::size_t>(n);
            } else if (n == 0 || !WouldBlockPosix()) {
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
            pollfd pfd{};
            pfd.fd = fd_;
            pfd.events = POLLIN;
            const int slice = static_cast<int>(std::min<long long>(remaining_ms, 100));
            const int pr = ::poll(&pfd, 1, slice);
            if (pr < 0) {
                if (errno == EINTR) {
                    continue;
                }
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
            const ssize_t n =
                ::recv(fd_, out.data(), std::min<std::size_t>(out.size(), 1u << 20), 0);
            if (n > 0) {
                return static_cast<long>(n);
            }
            if (n == 0) {
                Close();
                return -1;
            }
            if (!WouldBlockPosix()) {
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
        if (fd_ >= 0) {
            ::shutdown(fd_, SHUT_RDWR);
            ::close(fd_);
            fd_ = -1;
        }
    }

    std::string PeerAddress() const override {
        return peer_addr_;
    }

    std::uint16_t PeerPort() const override {
        return peer_port_;
    }

private:
    int fd_ = -1;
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

    int connected = -1;
    const int eff_timeout = std::max(50, timeout_ms);
    for (addrinfo* rp = list; rp != nullptr; rp = rp->ai_next) {
        const int fd = ::socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
        if (fd < 0) {
            continue;
        }
        const int flags = ::fcntl(fd, F_GETFL, 0);
        if (flags >= 0) {
            ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
        }

        const int rc = ::connect(fd, rp->ai_addr, rp->ai_addrlen);
        if (rc == 0) {
            connected = fd;
            break;
        }
        if (errno == EINPROGRESS || errno == EAGAIN) {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(eff_timeout);
            bool ok = false;
            while (true) {
                const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
                                     deadline - std::chrono::steady_clock::now())
                                     .count();
                if (rem <= 0) {
                    break;
                }
                pollfd pfd{};
                pfd.fd = fd;
                pfd.events = POLLOUT;
                const int pr = ::poll(&pfd, 1, static_cast<int>(rem));
                if (pr < 0 && errno == EINTR) {
                    continue;
                }
                if (pr > 0 && (pfd.revents & POLLOUT) != 0) {
                    int so_err = 0;
                    socklen_t err_len = sizeof(so_err);
                    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &err_len) == 0 && so_err == 0) {
                        ok = true;
                    }
                }
                break;
            }
            if (ok) {
                connected = fd;
                break;
            }
        }
        ::close(fd);
    }
    ::freeaddrinfo(list);

    if (connected < 0) {
        return Status::Fail("TCP connect timed out or refused for " + address + ":" + port_str);
    }
    return std::unique_ptr<TcpSocket>(new PosixTcpSocket(connected, address, port, eff_timeout));
}

std::optional<std::uint32_t> ResolveIpv4(std::string_view host) {
    if (host.empty()) {
        return std::nullopt;
    }
    const std::string host_str(host);
    if (const auto parsed = Address::Parse(host_str)) {
        return parsed->ip;
    }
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
