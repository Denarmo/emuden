// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Sockets on the local network, for playing together (den::net): UDP datagrams with
// broadcast, and TCP connections. Everything here is non-blocking; callers poll once a frame.

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "den/base/result.h"

namespace den::pal::net {

/// An IPv4 address and port, both in host order.
struct Address {
    std::uint32_t ip = 0;
    std::uint16_t port = 0;

    /// "192.168.1.20:47951" (no port when it is 0).
    std::string ToString() const;
    /// "192.168.1.20" or "192.168.1.20:47951"; nullopt when it is not one.
    static std::optional<Address> Parse(const std::string& text);
    static Address Loopback(std::uint16_t port) {
        return {0x7f000001u, port};
    }
    bool operator==(const Address&) const = default;
};

class UdpSocket {
public:
    virtual ~UdpSocket() = default;
    virtual std::uint16_t Port() const = 0;
    virtual bool SendTo(const Address& to, std::span<const std::uint8_t> data) = 0;
    struct Datagram {
        Address from;
        std::vector<std::uint8_t> data;
    };
    /// The next datagram that arrived, if any.
    virtual std::optional<Datagram> Receive() = 0;
    /// Waits up to `timeout_ms` for a datagram to become readable; returns true if readable.
    virtual bool WaitReadable(int timeout_ms) {
        (void)timeout_ms;
        return false;
    }
    /// Hints the OS socket receive buffer size (SO_RCVBUF); returns true if updated.
    virtual bool SetReceiveBufferSize(int bytes) {
        (void)bytes;
        return false;
    }
};

/// Binds every socket opened from now on to loopback instead of every interface. For tests: a
/// program listening on the network makes Windows Firewall ask for administrator rights, once
/// for every new path of the program (every build folder).
void SetLoopbackOnly(bool only);

/// Bound to `port` on every interface (0: one the system picks), broadcast allowed. `shared`
/// lets other sockets of this and other programs bind the same port (discovery).
Result<std::unique_ptr<UdpSocket>> OpenUdp(std::uint16_t port, bool shared);

class TcpConnection {
public:
    virtual ~TcpConnection() = default;
    /// False while a connection made by Connect is still being set up.
    virtual bool Ready() = 0;
    /// Bytes written (maybe fewer than given; 0 when the system's buffer is full), -1 once the
    /// connection is gone.
    virtual long Send(std::span<const std::uint8_t> data) = 0;
    /// Bytes read into `out`, 0 when nothing is waiting, -1 once the connection is closed.
    virtual long Receive(std::span<std::uint8_t> out) = 0;
    virtual Address Peer() const = 0;
};

class TcpListener {
public:
    virtual ~TcpListener() = default;
    virtual std::uint16_t Port() const = 0;
    /// A connection that is waiting, if any.
    virtual std::unique_ptr<TcpConnection> Accept() = 0;
};

/// Listens on every interface; port 0 lets the system pick one.
Result<std::unique_ptr<TcpListener>> ListenTcp(std::uint16_t port);
/// Starts connecting; Ready() says when it is done, Send and Receive fail when it failed.
Result<std::unique_ptr<TcpConnection>> ConnectTcp(const Address& to);

/// Blocking-with-timeout / cancellable TCP stream socket (for RTSP and control streams).
class TcpSocket {
public:
    virtual ~TcpSocket() = default;
    virtual bool IsOpen() const = 0;
    virtual void SetTimeoutMs(int timeout_ms) = 0;
    /// Sends all bytes in `data`; returns false on error, close, or timeout.
    virtual bool Send(std::span<const std::uint8_t> data) = 0;
    bool SendText(std::string_view text) {
        return Send(std::span<const std::uint8_t>(
            reinterpret_cast<const std::uint8_t*>(text.data()), text.size()));
    }
    /// Waits up to the configured timeout and receives up to `out.size()` bytes.
    /// Returns >0 bytes read, 0 on timeout, or -1 on EOF / error / closed.
    virtual long Receive(std::span<std::uint8_t> out) = 0;
    /// Receives exact `out.size()` bytes within the timeout; returns false on EOF / error / timeout.
    virtual bool ReceiveExact(std::span<std::uint8_t> out) = 0;
    virtual void Close() = 0;
    virtual std::string PeerAddress() const = 0;
    virtual std::uint16_t PeerPort() const = 0;
};

/// Connects a TCP socket to `address` (IPv4 or hostname) on `port` within `timeout_ms`.
Result<std::unique_ptr<TcpSocket>> ConnectTcp(const std::string& address,
                                              std::uint16_t port,
                                              int timeout_ms = 5000);

struct Interface {
    std::uint32_t ip = 0;        // host order
    std::uint32_t broadcast = 0; // the subnet's broadcast address
};
/// The device's IPv4 interfaces that are up, loopback left out.
std::vector<Interface> LocalInterfaces();

/// Upstream RFC1918 `/24` parent-LAN network bases (host order, e.g. `0xC0A80100` for
/// `192.168.1.0/24`) detected via TTL-limited probes outside local interface subnets.
std::vector<std::uint32_t> DetectParentLanSlash24s();

/// Resolves a numeric IPv4 literal or DNS hostname to an IPv4 address in host byte order.
std::optional<std::uint32_t> ResolveIpv4(std::string_view host);

} // namespace den::pal::net
