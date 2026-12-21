// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "den/streaming/stun.h"

#include <algorithm>
#include <cstring>
#include <mutex>
#include <random>

#include "den/platform/pal.h"

namespace den::streaming {

namespace {

std::uint16_t ReadBe16(const std::uint8_t* p) {
    return static_cast<std::uint16_t>((static_cast<std::uint16_t>(p[0]) << 8) | p[1]);
}

std::uint32_t ReadBe32(const std::uint8_t* p) {
    return (static_cast<std::uint32_t>(p[0]) << 24) |
           (static_cast<std::uint32_t>(p[1]) << 16) |
           (static_cast<std::uint32_t>(p[2]) << 8) |
           static_cast<std::uint32_t>(p[3]);
}

void WriteBe16(std::uint8_t* p, std::uint16_t v) {
    p[0] = static_cast<std::uint8_t>((v >> 8) & 0xFFu);
    p[1] = static_cast<std::uint8_t>(v & 0xFFu);
}

void WriteBe32(std::uint8_t* p, std::uint32_t v) {
    p[0] = static_cast<std::uint8_t>((v >> 24) & 0xFFu);
    p[1] = static_cast<std::uint8_t>((v >> 16) & 0xFFu);
    p[2] = static_cast<std::uint8_t>((v >> 8) & 0xFFu);
    p[3] = static_cast<std::uint8_t>(v & 0xFFu);
}

} // namespace

StunTransactionId GenerateStunTransactionId() {
    StunTransactionId id{};
    std::random_device rd;
    for (std::size_t i = 0; i < id.size(); i += 4) {
        const std::uint32_t v = rd();
        id[i] = static_cast<std::uint8_t>((v >> 24) & 0xFFu);
        id[i + 1] = static_cast<std::uint8_t>((v >> 16) & 0xFFu);
        id[i + 2] = static_cast<std::uint8_t>((v >> 8) & 0xFFu);
        id[i + 3] = static_cast<std::uint8_t>(v & 0xFFu);
    }
    return id;
}

std::array<std::uint8_t, 20> BuildStunBindingRequest(const StunTransactionId& txn_id) {
    std::array<std::uint8_t, 20> pkt{};
    WriteBe16(pkt.data() + 0, kStunBindingRequest);
    WriteBe16(pkt.data() + 2, 0); // message length = 0 attributes
    WriteBe32(pkt.data() + 4, kStunMagicCookie);
    std::memcpy(pkt.data() + 8, txn_id.data(), txn_id.size());
    return pkt;
}

std::vector<std::uint8_t> BuildStunBindingResponse(const StunTransactionId& txn_id,
                                                   std::uint32_t mapped_ip_host_order,
                                                   std::uint16_t mapped_port,
                                                   bool xor_mapped) {
    std::vector<std::uint8_t> pkt(32, 0);
    WriteBe16(pkt.data() + 0, kStunBindingSuccess);
    WriteBe16(pkt.data() + 2, 12); // one 12-byte attribute (4B header + 8B IPv4 address)
    WriteBe32(pkt.data() + 4, kStunMagicCookie);
    std::memcpy(pkt.data() + 8, txn_id.data(), txn_id.size());

    const std::uint16_t attr_type = xor_mapped ? 0x0020u : 0x0001u;
    const std::uint16_t wire_port =
        xor_mapped ? static_cast<std::uint16_t>(mapped_port ^ static_cast<std::uint16_t>(kStunMagicCookie >> 16))
                   : mapped_port;
    const std::uint32_t wire_ip = xor_mapped ? (mapped_ip_host_order ^ kStunMagicCookie) : mapped_ip_host_order;

    WriteBe16(pkt.data() + 20, attr_type);
    WriteBe16(pkt.data() + 22, 8);
    pkt[24] = 0x00u;
    pkt[25] = 0x01u; // IPv4
    WriteBe16(pkt.data() + 26, wire_port);
    WriteBe32(pkt.data() + 28, wire_ip);
    return pkt;
}

bool IsStunPacket(std::span<const std::uint8_t> packet) {
    if (packet.size() < 20) {
        return false;
    }
    if ((packet[0] & 0xC0u) != 0) {
        return false; // Top 2 bits must be 00 per RFC 5389 Section 6
    }
    if (ReadBe32(packet.data() + 4) != kStunMagicCookie) {
        return false;
    }
    const std::uint16_t msg_len = ReadBe16(packet.data() + 2);
    return (msg_len & 0x03u) == 0 && (20u + msg_len) <= packet.size();
}

bool ParseStunBindingResponse(std::span<const std::uint8_t> packet,
                              const StunTransactionId* expected_txn,
                              StunMappedAddress& out) {
    if (!IsStunPacket(packet)) {
        return false;
    }
    const std::uint16_t msg_type = ReadBe16(packet.data() + 0);
    if (msg_type != kStunBindingSuccess) {
        return false;
    }
    if (expected_txn != nullptr &&
        std::memcmp(packet.data() + 8, expected_txn->data(), expected_txn->size()) != 0) {
        return false;
    }
    const std::size_t end = 20u + ReadBe16(packet.data() + 2);
    std::size_t off = 20;
    std::optional<StunMappedAddress> fallback_mapped;

    while (off + 4 <= end) {
        const std::uint16_t attr_type = ReadBe16(packet.data() + off);
        const std::uint16_t attr_len = ReadBe16(packet.data() + off + 2);
        off += 4;
        if (off + attr_len > end) {
            break;
        }
        if ((attr_type == 0x0020u || attr_type == 0x0001u) && attr_len >= 8) {
            const std::uint8_t family = packet[off + 1];
            if (family == 0x01u) { // IPv4
                const std::uint16_t raw_port = ReadBe16(packet.data() + off + 2);
                const std::uint32_t raw_ip = ReadBe32(packet.data() + off + 4);
                StunMappedAddress addr;
                if (attr_type == 0x0020u) {
                    addr.port = static_cast<std::uint16_t>(raw_port ^ static_cast<std::uint16_t>(kStunMagicCookie >> 16));
                    addr.ip = raw_ip ^ kStunMagicCookie;
                } else {
                    addr.port = raw_port;
                    addr.ip = raw_ip;
                }
                if (addr.ip != 0 && addr.port != 0) {
                    addr.ip_string = pal::net::Address{addr.ip, 0}.ToString();
                    if (attr_type == 0x0020u) {
                        out = std::move(addr);
                        return true;
                    }
                    fallback_mapped = std::move(addr);
                }
            }
        }
        const std::size_t padded = (static_cast<std::size_t>(attr_len) + 3u) & ~std::size_t{3};
        off += padded;
    }

    if (fallback_mapped) {
        out = std::move(*fallback_mapped);
        return true;
    }
    return false;
}

std::vector<StunServerSpec> DefaultStunServers() {
    return {
        {"stun.l.google.com", 19302},
        {"stun.cloudflare.com", 3478},
        {"stun1.l.google.com", 19302},
    };
}

std::vector<pal::net::Address> ResolveStunServerAddresses(std::span<const StunServerSpec> specs) {
    const bool use_default = specs.empty();
    static std::mutex cache_mu;
    static double cached_at = -1000.0;
    static std::vector<pal::net::Address> cached_defaults;

    if (use_default) {
        std::lock_guard lock(cache_mu);
        if (!cached_defaults.empty() && pal::NowSeconds() - cached_at < 300.0) {
            return cached_defaults;
        }
    }

    const std::vector<StunServerSpec> defaults = use_default ? DefaultStunServers() : std::vector<StunServerSpec>{};
    const std::span<const StunServerSpec> list = use_default ? std::span<const StunServerSpec>(defaults) : specs;
    std::vector<pal::net::Address> out;
    for (const StunServerSpec& s : list) {
        if (const auto ip = pal::net::ResolveIpv4(s.host)) {
            const pal::net::Address addr{*ip, s.port};
            if (std::find(out.begin(), out.end(), addr) == out.end()) {
                out.push_back(addr);
            }
        }
    }

    if (use_default && !out.empty()) {
        std::lock_guard lock(cache_mu);
        cached_defaults = out;
        cached_at = pal::NowSeconds();
    }
    return out;
}

StunProbeResult ProbeStunOnUdpSocket(pal::net::UdpSocket& sock,
                                     int timeout_ms,
                                     std::span<const pal::net::Address> servers,
                                     std::vector<pal::net::UdpSocket::Datagram>* deferred_non_stun) {
    StunProbeResult result;
    std::vector<pal::net::Address> resolved;
    if (servers.empty()) {
        resolved = ResolveStunServerAddresses();
    } else {
        resolved.assign(servers.begin(), servers.end());
    }
    if (resolved.empty()) {
        return result;
    }

    // Use up to 2 servers so we both survive a single server hiccup and detect symmetric NAT.
    const std::size_t count = std::min<std::size_t>(resolved.size(), 2);
    struct PendingReq {
        pal::net::Address server;
        StunTransactionId txn{};
        std::array<std::uint8_t, 20> packet{};
        std::optional<StunMappedAddress> answer;
    };
    std::vector<PendingReq> reqs(count);
    for (std::size_t i = 0; i < count; ++i) {
        reqs[i].server = resolved[i];
        reqs[i].txn = GenerateStunTransactionId();
        reqs[i].packet = BuildStunBindingRequest(reqs[i].txn);
        sock.SendTo(reqs[i].server, reqs[i].packet);
    }

    const double start = pal::NowSeconds();
    const double limit_s = std::clamp(timeout_ms, 80, 3000) / 1000.0;
    bool resent = false;
    std::size_t answered = 0;
    double first_answer_time = 0.0;

    while (pal::NowSeconds() - start < limit_s) {
        const double now = pal::NowSeconds();
        if (!resent && now - start >= 0.16 && answered < count) {
            resent = true;
            for (const PendingReq& r : reqs) {
                if (!r.answer) {
                    sock.SendTo(r.server, r.packet);
                }
            }
        }
        bool got = false;
        while (auto dg = sock.Receive()) {
            got = true;
            if (IsStunPacket(dg->data)) {
                for (PendingReq& r : reqs) {
                    if (r.answer) {
                        continue;
                    }
                    StunMappedAddress mapped;
                    if (ParseStunBindingResponse(dg->data, &r.txn, mapped)) {
                        r.answer = mapped;
                        if (answered == 0) {
                            first_answer_time = now;
                        }
                        ++answered;
                        break;
                    }
                }
            } else if (deferred_non_stun != nullptr) {
                deferred_non_stun->push_back(std::move(*dg));
            }
        }
        if (answered >= count) {
            break;
        }
        // Once we have one valid answer, wait at most 120ms for the second server (NAT check).
        if (answered >= 1 && now - first_answer_time >= 0.12) {
            break;
        }
        if (!got) {
            pal::SleepMs(5);
        }
    }

    for (const PendingReq& r : reqs) {
        if (r.answer) {
            if (!result.ok) {
                result.ok = true;
                result.mapped = *r.answer;
            } else if (r.answer->port != result.mapped.port || r.answer->ip != result.mapped.ip) {
                result.symmetric_nat = true;
            }
        }
    }
    return result;
}

} // namespace den::streaming
