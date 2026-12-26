// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "den/streaming/stream_session.h"

#include <SDL3/SDL_audio.h>
#include <SDL3/SDL_init.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <format>
#include <mutex>
#include <random>
#include <utility>

#include "den/base/files.h"
#include "den/base/log.h"
#include "den/platform/artemis_crypto.h"
#include "den/platform/net.h"
#include "den/platform/pal.h"
#include "den/streaming/denwave.h"
#include "den/streaming/fec.h"
#include "den/streaming/frame_pacer.h"
#include "den/streaming/network_quality.h"
#include "den/streaming/reverse_bridge.h"
#include "den/streaming/stun.h"

namespace den::streaming {

namespace {

// --- Endian helpers -----------------------------------------------------------------------------

std::uint16_t ReadBe16(std::span<const std::uint8_t> d, std::size_t off) {
    return static_cast<std::uint16_t>((static_cast<std::uint16_t>(d[off]) << 8) | d[off + 1]);
}

std::uint32_t ReadBe32(std::span<const std::uint8_t> d, std::size_t off) {
    return (static_cast<std::uint32_t>(d[off]) << 24) |
           (static_cast<std::uint32_t>(d[off + 1]) << 16) |
           (static_cast<std::uint32_t>(d[off + 2]) << 8) |
           static_cast<std::uint32_t>(d[off + 3]);
}

std::uint16_t ReadLe16(std::span<const std::uint8_t> d, std::size_t off) {
    return static_cast<std::uint16_t>(d[off] | (static_cast<std::uint16_t>(d[off + 1]) << 8));
}

std::uint32_t ReadLe32(std::span<const std::uint8_t> d, std::size_t off) {
    return static_cast<std::uint32_t>(d[off]) |
           (static_cast<std::uint32_t>(d[off + 1]) << 8) |
           (static_cast<std::uint32_t>(d[off + 2]) << 16) |
           (static_cast<std::uint32_t>(d[off + 3]) << 24);
}

void AppendBe16(std::vector<std::uint8_t>& out, std::uint16_t v) {
    out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>(v & 0xFFu));
}

void AppendBe32(std::vector<std::uint8_t>& out, std::uint32_t v) {
    out.push_back(static_cast<std::uint8_t>((v >> 24) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 16) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>(v & 0xFFu));
}

void AppendLe16(std::vector<std::uint8_t>& out, std::uint16_t v) {
    out.push_back(static_cast<std::uint8_t>(v & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFFu));
}

void AppendLe32(std::vector<std::uint8_t>& out, std::uint32_t v) {
    out.push_back(static_cast<std::uint8_t>(v & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 16) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 24) & 0xFFu));
}

std::uint16_t MonotonicMs16() {
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                        .count();
    return static_cast<std::uint16_t>(ms & 0xFFFF);
}

// --- Pure C++ AES-128-GCM (FIPS-197 + NIST SP 800-38D) -----------------------------------------

constexpr std::array<std::uint8_t, 256> kAesSbox = {
    0x63, 0x7c, 0x77, 0x7b, 0xf2, 0x6b, 0x6f, 0xc5, 0x30, 0x01, 0x67, 0x2b, 0xfe, 0xd7, 0xab, 0x76,
    0xca, 0x82, 0xc9, 0x7d, 0xfa, 0x59, 0x47, 0xf0, 0xad, 0xd4, 0xa2, 0xaf, 0x9c, 0xa4, 0x72, 0xc0,
    0xb7, 0xfd, 0x93, 0x26, 0x36, 0x3f, 0xf7, 0xcc, 0x34, 0xa5, 0xe5, 0xf1, 0x71, 0xd8, 0x31, 0x15,
    0x04, 0xc7, 0x23, 0xc3, 0x18, 0x96, 0x05, 0x9a, 0x07, 0x12, 0x80, 0xe2, 0xeb, 0x27, 0xb2, 0x75,
    0x09, 0x83, 0x2c, 0x1a, 0x1b, 0x6e, 0x5a, 0xa0, 0x52, 0x3b, 0xd6, 0xb3, 0x29, 0xe3, 0x2f, 0x84,
    0x53, 0xd1, 0x00, 0xed, 0x20, 0xfc, 0xb1, 0x5b, 0x6a, 0xcb, 0xbe, 0x39, 0x4a, 0x4c, 0x58, 0xcf,
    0xd0, 0xef, 0xaa, 0xfb, 0x43, 0x4d, 0x33, 0x85, 0x45, 0xf9, 0x02, 0x7f, 0x50, 0x3c, 0x9f, 0xa8,
    0x51, 0xa3, 0x40, 0x8f, 0x92, 0x9d, 0x38, 0xf5, 0xbc, 0xb6, 0xda, 0x21, 0x10, 0xff, 0xf3, 0xd2,
    0xcd, 0x0c, 0x13, 0xec, 0x5f, 0x97, 0x44, 0x17, 0xc4, 0xa7, 0x7e, 0x3d, 0x64, 0x5d, 0x19, 0x73,
    0x60, 0x81, 0x4f, 0xdc, 0x22, 0x2a, 0x90, 0x88, 0x46, 0xee, 0xb8, 0x14, 0xde, 0x5e, 0x0b, 0xdb,
    0xe0, 0x32, 0x3a, 0x0a, 0x49, 0x06, 0x24, 0x5c, 0xc2, 0xd3, 0xac, 0x62, 0x91, 0x95, 0xe4, 0x79,
    0xe7, 0xc8, 0x37, 0x6d, 0x8d, 0xd5, 0x4e, 0xa9, 0x6c, 0x56, 0xf4, 0xea, 0x65, 0x7a, 0xae, 0x08,
    0xba, 0x78, 0x25, 0x2e, 0x1c, 0xa6, 0xb4, 0xc6, 0xe8, 0xdd, 0x74, 0x1f, 0x4b, 0xbd, 0x8b, 0x8a,
    0x70, 0x3e, 0xb5, 0x66, 0x48, 0x03, 0xf6, 0x0e, 0x61, 0x35, 0x57, 0xb9, 0x86, 0xc1, 0x1d, 0x9e,
    0xe1, 0xf8, 0x98, 0x11, 0x69, 0xd9, 0x8e, 0x94, 0x9b, 0x1e, 0x87, 0xe9, 0xce, 0x55, 0x28, 0xdf,
    0x8c, 0xa1, 0x89, 0x0d, 0xbf, 0xe6, 0x42, 0x68, 0x41, 0x99, 0x2d, 0x0f, 0xb0, 0x54, 0xbb, 0x16};

std::uint8_t Xtime(std::uint8_t x) {
    return static_cast<std::uint8_t>((x << 1) ^ ((x & 0x80u) ? 0x1Bu : 0x00u));
}

std::array<std::uint8_t, 176> ExpandAes128Key(std::span<const std::uint8_t> key16) {
    static constexpr std::array<std::uint8_t, 11> kRcon = {
        0x00, 0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80, 0x1b, 0x36};
    std::array<std::uint8_t, 176> rk{};
    std::memcpy(rk.data(), key16.data(), 16);
    for (std::size_t i = 4; i < 44; ++i) {
        std::array<std::uint8_t, 4> temp = {
            rk[(i - 1) * 4 + 0], rk[(i - 1) * 4 + 1], rk[(i - 1) * 4 + 2], rk[(i - 1) * 4 + 3]};
        if ((i % 4) == 0) {
            const std::uint8_t t = temp[0];
            temp[0] = kAesSbox[temp[1]] ^ kRcon[i / 4];
            temp[1] = kAesSbox[temp[2]];
            temp[2] = kAesSbox[temp[3]];
            temp[3] = kAesSbox[t];
        }
        for (std::size_t j = 0; j < 4; ++j) {
            rk[i * 4 + j] = rk[(i - 4) * 4 + j] ^ temp[j];
        }
    }
    return rk;
}

std::array<std::uint8_t, 16> Aes128EncryptBlock(const std::array<std::uint8_t, 176>& rk,
                                                const std::array<std::uint8_t, 16>& in) {
    std::array<std::uint8_t, 16> s = in;
    auto add_rk = [&](std::size_t round) {
        for (std::size_t i = 0; i < 16; ++i) {
            s[i] ^= rk[round * 16 + i];
        }
    };
    add_rk(0);
    for (std::size_t round = 1; round <= 10; ++round) {
        for (std::size_t i = 0; i < 16; ++i) {
            s[i] = kAesSbox[s[i]];
        }
        // ShiftRows (column-major state)
        std::uint8_t t = s[1];
        s[1] = s[5]; s[5] = s[9]; s[9] = s[13]; s[13] = t;
        std::swap(s[2], s[10]); std::swap(s[6], s[14]);
        t = s[15];
        s[15] = s[11]; s[11] = s[7]; s[7] = s[3]; s[3] = t;

        if (round < 10) {
            for (std::size_t c = 0; c < 4; ++c) {
                const std::size_t o = c * 4;
                const std::uint8_t a0 = s[o], a1 = s[o + 1], a2 = s[o + 2], a3 = s[o + 3];
                const std::uint8_t xr = a0 ^ a1 ^ a2 ^ a3;
                s[o + 0] ^= xr ^ Xtime(a0 ^ a1);
                s[o + 1] ^= xr ^ Xtime(a1 ^ a2);
                s[o + 2] ^= xr ^ Xtime(a2 ^ a3);
                s[o + 3] ^= xr ^ Xtime(a3 ^ a0);
            }
        }
        add_rk(round);
    }
    return s;
}

void Gf128Mul(std::array<std::uint8_t, 16>& x, const std::array<std::uint8_t, 16>& y) {
    std::array<std::uint8_t, 16> z{};
    std::array<std::uint8_t, 16> v = y;
    for (std::size_t byte = 0; byte < 16; ++byte) {
        for (int bit = 7; bit >= 0; --bit) {
            if ((x[byte] >> bit) & 1u) {
                for (std::size_t k = 0; k < 16; ++k) {
                    z[k] ^= v[k];
                }
            }
            const bool lsb = (v[15] & 1u) != 0;
            for (int k = 15; k > 0; --k) {
                v[k] = static_cast<std::uint8_t>((v[k] >> 1) | ((v[k - 1] & 1u) << 7));
            }
            v[0] >>= 1;
            if (lsb) {
                v[0] ^= 0xE1u;
            }
        }
    }
    x = z;
}

void GhashUpdate(std::array<std::uint8_t, 16>& acc,
                 const std::array<std::uint8_t, 16>& h,
                 std::span<const std::uint8_t> data) {
    std::size_t off = 0;
    while (off < data.size()) {
        const std::size_t take = std::min<std::size_t>(16, data.size() - off);
        for (std::size_t i = 0; i < take; ++i) {
            acc[i] ^= data[off + i];
        }
        Gf128Mul(acc, h);
        off += take;
    }
}

std::array<std::uint8_t, 16> ComputeJ0(const std::array<std::uint8_t, 16>& h,
                                       std::span<const std::uint8_t> iv) {
    std::array<std::uint8_t, 16> j0{};
    if (iv.size() == 12) {
        std::memcpy(j0.data(), iv.data(), 12);
        j0[15] = 1;
        return j0;
    }
    GhashUpdate(j0, h, iv);
    std::array<std::uint8_t, 16> len_block{};
    const std::uint64_t iv_bits = static_cast<std::uint64_t>(iv.size()) * 8ULL;
    for (int i = 0; i < 8; ++i) {
        len_block[8 + i] = static_cast<std::uint8_t>((iv_bits >> ((7 - i) * 8)) & 0xFFu);
    }
    GhashUpdate(j0, h, len_block);
    return j0;
}

void Inc32(std::array<std::uint8_t, 16>& ctr) {
    for (int i = 15; i >= 12; --i) {
        if (++ctr[static_cast<std::size_t>(i)] != 0) {
            break;
        }
    }
}

void GctrCrypt(const std::array<std::uint8_t, 176>& rk,
               const std::array<std::uint8_t, 16>& icb,
               std::span<const std::uint8_t> in,
               std::vector<std::uint8_t>& out) {
    out.resize(in.size());
    std::array<std::uint8_t, 16> cb = icb;
    std::size_t off = 0;
    while (off < in.size()) {
        const auto ks = Aes128EncryptBlock(rk, cb);
        Inc32(cb);
        const std::size_t take = std::min<std::size_t>(16, in.size() - off);
        for (std::size_t i = 0; i < take; ++i) {
            out[off + i] = in[off + i] ^ ks[i];
        }
        off += take;
    }
}

// --- RTSP client helpers ------------------------------------------------------------------------

struct RtspEndpoint {
    std::string host;
    std::uint16_t port = 48010;
};

RtspEndpoint ParseRtspEndpoint(std::string_view url, const std::string& fallback_host) {
    RtspEndpoint ep;
    ep.host = fallback_host;
    std::string_view rest = url;
    if (const std::size_t scheme = rest.find("://"); scheme != std::string_view::npos) {
        rest = rest.substr(scheme + 3);
    }
    if (const std::size_t slash = rest.find('/'); slash != std::string_view::npos) {
        rest = rest.substr(0, slash);
    }
    if (!rest.empty() && rest.front() == '[') {
        if (const std::size_t close = rest.find(']'); close != std::string_view::npos) {
            ep.host = std::string(rest.substr(1, close - 1));
            if (close + 1 < rest.size() && rest[close + 1] == ':') {
                const int p = std::atoi(std::string(rest.substr(close + 2)).c_str());
                if (p > 0 && p <= 65535) {
                    ep.port = static_cast<std::uint16_t>(p);
                }
            }
        }
        return ep;
    }
    if (const std::size_t colon = rest.rfind(':'); colon != std::string_view::npos) {
        const std::string h(rest.substr(0, colon));
        if (!h.empty()) {
            ep.host = h;
        }
        const int p = std::atoi(std::string(rest.substr(colon + 1)).c_str());
        if (p > 0 && p <= 65535) {
            ep.port = static_cast<std::uint16_t>(p);
        }
    } else if (!rest.empty()) {
        ep.host = std::string(rest);
    }
    return ep;
}

std::uint16_t ParseServerPortFromTransport(std::string_view transport, std::uint16_t fallback) {
    const std::string low = ToLower(transport);
    const std::size_t pos = low.find("server_port=");
    if (pos == std::string::npos) {
        return fallback;
    }
    const int p = std::atoi(low.c_str() + pos + 12);
    return (p > 0 && p <= 65535) ? static_cast<std::uint16_t>(p) : fallback;
}

std::string CleanRtspSessionId(std::string_view raw) {
    const std::size_t semi = raw.find(';');
    return Trim(semi == std::string_view::npos ? raw : raw.substr(0, semi));
}

} // namespace

// --- Public Wire Protocol Helpers ---------------------------------------------------------------

bool Aes128GcmEncrypt(std::span<const std::uint8_t> key16,
                      std::span<const std::uint8_t> iv,
                      std::span<const std::uint8_t> plaintext,
                      std::array<std::uint8_t, 16>& out_tag,
                      std::vector<std::uint8_t>& out_ciphertext) {
    if (key16.size() != 16 || iv.empty()) {
        return false;
    }
    const auto rk = ExpandAes128Key(key16);
    const std::array<std::uint8_t, 16> zero_block{};
    const auto h = Aes128EncryptBlock(rk, zero_block);
    const auto j0 = ComputeJ0(h, iv);
    auto cb1 = j0;
    Inc32(cb1);
    GctrCrypt(rk, cb1, plaintext, out_ciphertext);

    std::array<std::uint8_t, 16> s{};
    GhashUpdate(s, h, out_ciphertext);
    std::array<std::uint8_t, 16> len_block{};
    const std::uint64_t c_bits = static_cast<std::uint64_t>(out_ciphertext.size()) * 8ULL;
    for (int i = 0; i < 8; ++i) {
        len_block[8 + i] = static_cast<std::uint8_t>((c_bits >> ((7 - i) * 8)) & 0xFFu);
    }
    GhashUpdate(s, h, len_block);

    const auto enc_j0 = Aes128EncryptBlock(rk, j0);
    for (std::size_t i = 0; i < 16; ++i) {
        out_tag[i] = s[i] ^ enc_j0[i];
    }
    return true;
}

bool Aes128GcmDecrypt(std::span<const std::uint8_t> key16,
                      std::span<const std::uint8_t> iv,
                      std::span<const std::uint8_t> ciphertext,
                      std::span<const std::uint8_t> tag16,
                      std::vector<std::uint8_t>& out_plaintext) {
    if (key16.size() != 16 || iv.empty() || tag16.size() != 16) {
        return false;
    }
    const auto rk = ExpandAes128Key(key16);
    const std::array<std::uint8_t, 16> zero_block{};
    const auto h = Aes128EncryptBlock(rk, zero_block);
    const auto j0 = ComputeJ0(h, iv);

    std::array<std::uint8_t, 16> s{};
    GhashUpdate(s, h, ciphertext);
    std::array<std::uint8_t, 16> len_block{};
    const std::uint64_t c_bits = static_cast<std::uint64_t>(ciphertext.size()) * 8ULL;
    for (int i = 0; i < 8; ++i) {
        len_block[8 + i] = static_cast<std::uint8_t>((c_bits >> ((7 - i) * 8)) & 0xFFu);
    }
    GhashUpdate(s, h, len_block);

    const auto enc_j0 = Aes128EncryptBlock(rk, j0);
    std::uint8_t diff = 0;
    for (std::size_t i = 0; i < 16; ++i) {
        diff |= static_cast<std::uint8_t>((s[i] ^ enc_j0[i]) ^ tag16[i]);
    }
    if (diff != 0) {
        return false;
    }
    auto cb1 = j0;
    Inc32(cb1);
    GctrCrypt(rk, cb1, ciphertext, out_plaintext);
    return true;
}

std::vector<std::uint8_t> BuildSsPingPacket(std::string_view ping_payload_16,
                                            std::uint32_t sequence_number) {
    if (ping_payload_16.empty()) {
        return {0x50, 0x49, 0x4E, 0x47}; // Legacy "PING"
    }
    std::vector<std::uint8_t> pkt(20, 0);
    const std::size_t copy_n = std::min<std::size_t>(16, ping_payload_16.size());
    std::memcpy(pkt.data(), ping_payload_16.data(), copy_n);
    pkt[16] = static_cast<std::uint8_t>((sequence_number >> 24) & 0xFFu);
    pkt[17] = static_cast<std::uint8_t>((sequence_number >> 16) & 0xFFu);
    pkt[18] = static_cast<std::uint8_t>((sequence_number >> 8) & 0xFFu);
    pkt[19] = static_cast<std::uint8_t>(sequence_number & 0xFFu);
    return pkt;
}

Result<RtspResponse> SendRtspTransaction(const std::string& host,
                                         std::uint16_t port,
                                         std::string_view request,
                                         int timeout_ms) {
    const int effective_timeout = std::max(100, timeout_ms);
    auto sock_res = pal::net::ConnectTcp(host, port, effective_timeout);
    if (!sock_res) {
        return Status::Fail("RTSP connect failed: " + sock_res.error());
    }
    auto sock = sock_res.take();
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(effective_timeout);

    auto remaining_ms = [&] {
        return static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                    deadline - std::chrono::steady_clock::now())
                                    .count());
    };

    sock->SetTimeoutMs(effective_timeout);
    if (!sock->SendText(request)) {
        sock->Close();
        return Status::Fail("Failed to send RTSP request.");
    }

    std::string rx_buf;
    std::array<std::uint8_t, 4096> chunk{};
    std::size_t hdr_end = std::string::npos;
    while ((hdr_end = rx_buf.find("\r\n\r\n")) == std::string::npos) {
        const int rem = remaining_ms();
        if (rem <= 0) {
            sock->Close();
            return Status::Fail("Timed out reading RTSP response headers.");
        }
        sock->SetTimeoutMs(rem);
        const long got = sock->Receive(chunk);
        if (got <= 0) {
            sock->Close();
            return Status::Fail(got == 0 ? "Timed out reading RTSP response."
                                         : "Connection closed while reading RTSP response.");
        }
        rx_buf.append(reinterpret_cast<const char*>(chunk.data()), static_cast<std::size_t>(got));
        if (rx_buf.size() > 256 * 1024) {
            sock->Close();
            return Status::Fail("RTSP response exceeded size limit.");
        }
    }

    auto parsed = ParseRtspResponse(std::string_view(rx_buf.data(), hdr_end + 4));
    if (!parsed) {
        sock->Close();
        return parsed.status();
    }

    const std::size_t body_start = hdr_end + 4;
    const auto cl_it = parsed->headers.find("content-length");
    if (cl_it != parsed->headers.end()) {
        char* end = nullptr;
        const unsigned long long cl_val = std::strtoull(cl_it->second.c_str(), &end, 10);
        const std::size_t content_len =
            (end != cl_it->second.c_str())
                ? static_cast<std::size_t>(std::min<unsigned long long>(cl_val, 256ULL * 1024ULL))
                : 0u;
        const std::size_t total_len = body_start + content_len;
        while (rx_buf.size() < total_len) {
            const int rem = remaining_ms();
            if (rem <= 0) {
                sock->Close();
                return Status::Fail("Timed out reading RTSP body.");
            }
            sock->SetTimeoutMs(rem);
            const long got = sock->Receive(chunk);
            if (got <= 0) {
                sock->Close();
                return Status::Fail(got == 0 ? "Timed out reading RTSP body."
                                             : "Connection closed while reading RTSP body.");
            }
            rx_buf.append(reinterpret_cast<const char*>(chunk.data()), static_cast<std::size_t>(got));
        }
        parsed->body = rx_buf.substr(body_start, content_len);
    } else {
        // Apollo closes the TCP socket after every RTSP response and omits Content-Length.
        // Read until clean EOF or a short idle window if the peer keeps the socket open.
        const auto ct_it = parsed->headers.find("content-type");
        const bool is_sdp = ct_it != parsed->headers.end() &&
                            ToLower(ct_it->second).find("application/sdp") != std::string::npos;
        const int idle_slice_ms = is_sdp ? 200 : 100;
        while (rx_buf.size() < 256 * 1024) {
            const int rem = remaining_ms();
            if (rem <= 0) {
                break;
            }
            sock->SetTimeoutMs(std::min(rem, idle_slice_ms));
            const long got = sock->Receive(chunk);
            if (got <= 0) {
                break;
            }
            rx_buf.append(reinterpret_cast<const char*>(chunk.data()), static_cast<std::size_t>(got));
        }
        parsed->body = rx_buf.substr(body_start);
    }

    sock->Close();
    return parsed;
}

std::vector<std::uint8_t> BuildEncryptedControlMessage(std::span<const std::uint8_t> key16,
                                                       std::uint32_t seq,
                                                       std::uint16_t ptype,
                                                       std::span<const std::uint8_t> payload,
                                                       bool enc_v2) {
    std::vector<std::uint8_t> pt;
    pt.reserve(4 + payload.size());
    AppendLe16(pt, ptype);
    AppendLe16(pt, static_cast<std::uint16_t>(payload.size()));
    pt.insert(pt.end(), payload.begin(), payload.end());

    std::vector<std::uint8_t> iv;
    if (enc_v2) {
        iv.assign(12, 0);
        iv[0] = static_cast<std::uint8_t>(seq & 0xFFu);
        iv[1] = static_cast<std::uint8_t>((seq >> 8) & 0xFFu);
        iv[2] = static_cast<std::uint8_t>((seq >> 16) & 0xFFu);
        iv[3] = static_cast<std::uint8_t>((seq >> 24) & 0xFFu);
        iv[10] = 'C';
        iv[11] = 'C';
    } else {
        iv.assign(16, 0);
        iv[0] = static_cast<std::uint8_t>(seq & 0xFFu);
        iv[1] = static_cast<std::uint8_t>((seq >> 8) & 0xFFu);
        iv[2] = static_cast<std::uint8_t>((seq >> 16) & 0xFFu);
        iv[3] = static_cast<std::uint8_t>((seq >> 24) & 0xFFu);
    }

    std::array<std::uint8_t, 16> tag{};
    std::vector<std::uint8_t> ct;
    if (!Aes128GcmEncrypt(key16, iv, pt, tag, ct)) {
        return {};
    }

    std::vector<std::uint8_t> out;
    out.reserve(8 + 16 + ct.size());
    AppendLe16(out, 0x0001u); // control_encrypted_t::encryptedHeaderType
    AppendLe16(out, static_cast<std::uint16_t>(4 + 16 + ct.size()));
    AppendLe32(out, seq);
    out.insert(out.end(), tag.begin(), tag.end());
    out.insert(out.end(), ct.begin(), ct.end());
    return out;
}

std::vector<std::uint8_t> BuildEnetConnectPacket(std::uint32_t connect_id,
                                                 std::uint32_t connect_data,
                                                 std::uint16_t sent_time_ms,
                                                 std::uint16_t outgoing_peer_id) {
    std::vector<std::uint8_t> pkt;
    pkt.reserve(52);
    // ENetProtocolHeader: peerID = 0x0FFF | SENT_TIME(0x8000)
    AppendBe16(pkt, 0x8FFFu);
    AppendBe16(pkt, sent_time_ms);
    // ENetProtocolConnect (48 bytes)
    pkt.push_back(0x82u); // ENET_PROTOCOL_COMMAND_CONNECT | ACKNOWLEDGE
    pkt.push_back(0xFFu); // channelID
    AppendBe16(pkt, 1);   // reliableSequenceNumber
    AppendBe16(pkt, outgoing_peer_id);
    pkt.push_back(0xFFu); // incomingSessionID
    pkt.push_back(0xFFu); // outgoingSessionID
    AppendBe32(pkt, 1400);  // mtu
    AppendBe32(pkt, 32768); // windowSize
    AppendBe32(pkt, 2);     // channelCount
    AppendBe32(pkt, 0);     // incomingBandwidth
    AppendBe32(pkt, 0);     // outgoingBandwidth
    AppendBe32(pkt, 5000);  // packetThrottleInterval
    AppendBe32(pkt, 2);     // packetThrottleAcceleration
    AppendBe32(pkt, 2);     // packetThrottleDeceleration
    AppendBe32(pkt, connect_id);
    AppendBe32(pkt, connect_data);
    return pkt;
}

bool ParseEnetVerifyConnect(std::span<const std::uint8_t> datagram, EnetVerifyConnectInfo& out) {
    if (datagram.size() < 2) {
        return false;
    }
    const std::uint16_t peer_field = ReadBe16(datagram, 0);
    const bool has_sent_time = (peer_field & 0x8000u) != 0;
    const std::size_t hdr_size = has_sent_time ? 4u : 2u;
    if (datagram.size() < hdr_size + 44u) {
        return false;
    }
    out.header_sent_time = has_sent_time ? ReadBe16(datagram, 2) : 0;
    const auto cmd = datagram.subspan(hdr_size);
    if ((cmd[0] & 0x0Fu) != 3u) { // ENET_PROTOCOL_COMMAND_VERIFY_CONNECT
        return false;
    }
    out.reliable_seq = ReadBe16(cmd, 2);
    out.server_peer_id = ReadBe16(cmd, 4);
    out.incoming_session_id = cmd[6];
    out.outgoing_session_id = cmd[7];
    out.connect_id = ReadBe32(cmd, 40);
    return true;
}

std::vector<std::uint8_t> BuildEnetAckPacket(std::uint16_t server_peer_id,
                                             std::uint8_t outgoing_session_id,
                                             std::uint8_t channel_id,
                                             std::uint16_t recv_reliable_seq,
                                             std::uint16_t recv_sent_time,
                                             std::uint16_t sent_time_ms) {
    std::vector<std::uint8_t> pkt;
    pkt.reserve(12);
    const std::uint16_t peer_hdr = static_cast<std::uint16_t>(
        0x8000u | ((static_cast<std::uint16_t>(outgoing_session_id) & 0x03u) << 12) |
        (server_peer_id & 0x0FFFu));
    AppendBe16(pkt, peer_hdr);
    AppendBe16(pkt, sent_time_ms);
    pkt.push_back(0x01u); // ENET_PROTOCOL_COMMAND_ACKNOWLEDGE
    pkt.push_back(channel_id);
    AppendBe16(pkt, 0);
    AppendBe16(pkt, recv_reliable_seq);
    AppendBe16(pkt, recv_sent_time);
    return pkt;
}

std::vector<std::uint8_t> BuildEnetSendReliablePacket(std::uint16_t server_peer_id,
                                                      std::uint8_t outgoing_session_id,
                                                      std::uint8_t channel_id,
                                                      std::uint16_t reliable_seq,
                                                      std::uint16_t sent_time_ms,
                                                      std::span<const std::uint8_t> data) {
    std::vector<std::uint8_t> pkt;
    pkt.reserve(10 + data.size());
    const std::uint16_t peer_hdr = static_cast<std::uint16_t>(
        0x8000u | ((static_cast<std::uint16_t>(outgoing_session_id) & 0x03u) << 12) |
        (server_peer_id & 0x0FFFu));
    AppendBe16(pkt, peer_hdr);
    AppendBe16(pkt, sent_time_ms);
    pkt.push_back(0x86u); // ENET_PROTOCOL_COMMAND_SEND_RELIABLE | ACKNOWLEDGE
    pkt.push_back(channel_id);
    AppendBe16(pkt, reliable_seq);
    AppendBe16(pkt, static_cast<std::uint16_t>(data.size()));
    pkt.insert(pkt.end(), data.begin(), data.end());
    return pkt;
}

std::vector<std::uint8_t> BuildEnetPingPacket(std::uint16_t server_peer_id,
                                              std::uint8_t outgoing_session_id,
                                              std::uint16_t reliable_seq,
                                              std::uint16_t sent_time_ms) {
    std::vector<std::uint8_t> pkt;
    pkt.reserve(8);
    const std::uint16_t peer_hdr = static_cast<std::uint16_t>(
        0x8000u | ((static_cast<std::uint16_t>(outgoing_session_id) & 0x03u) << 12) |
        (server_peer_id & 0x0FFFu));
    AppendBe16(pkt, peer_hdr);
    AppendBe16(pkt, sent_time_ms);
    pkt.push_back(0x85u); // ENET_PROTOCOL_COMMAND_PING | ACKNOWLEDGE
    pkt.push_back(0xFFu);
    AppendBe16(pkt, reliable_seq);
    return pkt;
}

std::vector<std::uint8_t> BuildEnetDisconnectPacket(std::uint16_t server_peer_id,
                                                    std::uint8_t outgoing_session_id,
                                                    std::uint16_t reliable_seq,
                                                    std::uint16_t sent_time_ms) {
    std::vector<std::uint8_t> pkt;
    pkt.reserve(12);
    const std::uint16_t peer_hdr = static_cast<std::uint16_t>(
        0x8000u | ((static_cast<std::uint16_t>(outgoing_session_id) & 0x03u) << 12) |
        (server_peer_id & 0x0FFFu));
    AppendBe16(pkt, peer_hdr);
    AppendBe16(pkt, sent_time_ms);
    pkt.push_back(0x84u); // ENET_PROTOCOL_COMMAND_DISCONNECT | ACKNOWLEDGE
    pkt.push_back(0xFFu);
    AppendBe16(pkt, reliable_seq);
    AppendBe32(pkt, 0);
    return pkt;
}

bool ParseApolloVideoPacket(std::span<const std::uint8_t> datagram, ParsedVideoPacket& out) {
    if (datagram.size() < 12) {
        return false;
    }
    const std::uint8_t rtp_hdr = datagram[0];
    if ((rtp_hdr & 0xC0u) != 0x80u) { // Require RTP v2; filters SS_PING / non-video packets
        return false;
    }
    const std::size_t rtp_size = (rtp_hdr & 0x10u) ? 16u : 12u; // FLAG_EXTENSION = 0x10
    if (datagram.size() < rtp_size + 16u) {
        return false;
    }
    out.rtp_header_size = rtp_size;
    out.rtp_sequence = ReadBe16(datagram, 2);
    out.rtp_timestamp_90khz = ReadBe32(datagram, 4);

    const auto nv = datagram.subspan(rtp_size, 16);
    out.stream_packet_index = ReadLe32(nv, 0);
    out.frame_index = ReadLe32(nv, 4);
    out.flags = nv[8];
    out.extra_flags = nv[9];
    out.fec_block_index = static_cast<std::uint8_t>((nv[11] >> 4) & 0x03u);
    out.fec_block_count = static_cast<std::uint8_t>(((nv[11] >> 6) & 0x03u) + 1u);
    if (out.fec_block_index >= out.fec_block_count) {
        return false;
    }

    const std::uint32_t fec_info = ReadLe32(nv, 12);
    out.fec_shard_index = static_cast<std::uint16_t>((fec_info >> 12) & 0x3FFu);
    out.fec_data_shards = static_cast<std::uint16_t>((fec_info >> 22) & 0x3FFu);
    out.fec_percentage = static_cast<std::uint8_t>((fec_info >> 4) & 0xFFu);
    if (out.fec_data_shards == 0) {
        out.fec_data_shards = 1;
        out.fec_shard_index = 0;
    }
    out.fec_parity_shards = out.fec_percentage > 0
                                ? static_cast<std::uint16_t>((out.fec_data_shards * out.fec_percentage + 99u) / 100u)
                                : 0;
    out.raw_shard = datagram;
    out.payload = datagram.subspan(rtp_size + 16u);
    return true;
}

bool ParseApolloFrameHeader(std::span<const std::uint8_t> payload,
                            ParsedFrameHeader& out,
                            int app_version_minor) {
    if (payload.size() < 8) {
        return false;
    }
    out.header_type = payload[0];
    out.processing_latency_tenth_ms = ReadLe16(payload, 1);
    out.frame_type = payload[3];
    out.last_payload_len = ReadLe16(payload, 4);
    if (out.header_type == 0x01u) {
        out.header_size = 8;
    } else if (out.header_type == 0x81u) {
        out.header_size = app_version_minor >= 450 ? 44u : (app_version_minor >= 446 ? 41u : 24u);
    } else {
        return false;
    }
    return payload.size() >= out.header_size;
}

// --- ApolloVideoDepacketizer --------------------------------------------------------------------

ApolloVideoDepacketizer::ApolloVideoDepacketizer(Codec codec, std::uint32_t max_reorder_frames)
    : codec_(codec), max_reorder_frames_(std::max<std::uint32_t>(1, max_reorder_frames)) {}

void ApolloVideoDepacketizer::SetCodec(Codec codec) {
    codec_ = codec;
}

void ApolloVideoDepacketizer::Reset() {
    waiting_for_idr_ = true;
    has_last_emitted_ = false;
    last_emitted_frame_ = 0;
    highest_frame_seen_ = 0;
    frames_.clear();
    stats_ = {};
}

void ApolloVideoDepacketizer::RequestRecovery() {
    waiting_for_idr_ = true;
}

bool ApolloVideoDepacketizer::TryCompleteBlock(BlockSlot& blk) {
    if (blk.completed) {
        return true;
    }
    if (blk.data_received == blk.data_count) {
        blk.completed = true;
        return true;
    }
    const std::size_t missing = blk.data_count - blk.data_received;
    if (missing <= blk.parity_received &&
        RecoverNanoRsDataShards(blk.data_shards, blk.data_present, blk.parity_shards, blk.parity_present)) {
        blk.completed = true;
        blk.recovered = true;
        blk.recovered_count = static_cast<int>(missing);
        stats_.packets_recovered_fec += missing;
        return true;
    }
    return false;
}

bool ApolloVideoDepacketizer::TryEmitFrame(FrameAssembly& fa, DepacketizedFrame& out) {
    if (fa.blocks.size() < fa.block_count) {
        return false;
    }
    for (std::uint8_t b = 0; b < fa.block_count; ++b) {
        auto it = fa.blocks.find(b);
        if (it == fa.blocks.end() || !TryCompleteBlock(it->second)) {
            return false;
        }
    }

    auto& b0 = fa.blocks.at(0);
    if (b0.data_shards.empty()) {
        return false;
    }
    const std::size_t hdr_offset0 = b0.rtp_header_size + 16u;
    if (b0.data_shards[0].size() <= hdr_offset0) {
        return false;
    }
    const std::span<const std::uint8_t> payload0(
        b0.data_shards[0].data() + hdr_offset0, b0.data_shards[0].size() - hdr_offset0);
    ParsedFrameHeader fhdr{};
    if (!ParseApolloFrameHeader(payload0, fhdr)) {
        return false;
    }

    out = {};
    out.frame_index = fa.frame_index;
    out.timestamp_us = fa.timestamp_us;
    out.host_latency_tenth_ms = fhdr.processing_latency_tenth_ms;
    out.is_idr = (fhdr.frame_type == 2);

    std::size_t total_data_shards = 0;
    for (std::uint8_t b = 0; b < fa.block_count; ++b) {
        const auto& blk = fa.blocks.at(b);
        total_data_shards += blk.data_shards.size();
        if (blk.recovered) {
            out.recovered_via_fec = true;
            out.recovered_shards += blk.recovered_count;
        }
    }

    std::size_t seen_shard = 0;
    for (std::uint8_t b = 0; b < fa.block_count; ++b) {
        const auto& blk = fa.blocks.at(b);
        const std::size_t base_off = blk.rtp_header_size + 16u;
        for (std::size_t s = 0; s < blk.data_shards.size(); ++s) {
            const auto& shard = blk.data_shards[s];
            std::size_t start = base_off;
            if (b == 0 && s == 0) {
                start += fhdr.header_size;
            }
            if (start >= shard.size()) {
                ++seen_shard;
                continue;
            }
            std::size_t len = shard.size() - start;
            const bool is_last_shard = (seen_shard + 1 == total_data_shards);
            if (is_last_shard && fhdr.last_payload_len > 0) {
                if (total_data_shards == 1) {
                    if (fhdr.last_payload_len <= fhdr.header_size) {
                        return false;
                    }
                    len = std::min<std::size_t>(len, fhdr.last_payload_len - fhdr.header_size);
                } else {
                    len = std::min<std::size_t>(len, fhdr.last_payload_len);
                }
            }
            out.bitstream.insert(out.bitstream.end(), shard.begin() + static_cast<std::ptrdiff_t>(start),
                                 shard.begin() + static_cast<std::ptrdiff_t>(start + len));
            ++seen_shard;
        }
    }

    return !out.bitstream.empty();
}

std::vector<DepacketizedFrame> ApolloVideoDepacketizer::PushDatagram(
    std::span<const std::uint8_t> datagram,
    bool& out_needs_idr) {
    out_needs_idr = false;
    std::vector<DepacketizedFrame> emitted;

    ParsedVideoPacket pkt{};
    if (!ParseApolloVideoPacket(datagram, pkt)) {
        return emitted;
    }
    if (pkt.fec_data_shards == 0 ||
        static_cast<std::size_t>(pkt.fec_data_shards) + pkt.fec_parity_shards > 255u ||
        pkt.fec_shard_index >= pkt.fec_data_shards + pkt.fec_parity_shards) {
        return emitted;
    }

    ++stats_.packets_received;
    if (has_last_emitted_ && pkt.frame_index <= last_emitted_frame_) {
        return emitted;
    }
    if (pkt.frame_index > highest_frame_seen_) {
        highest_frame_seen_ = pkt.frame_index;
    }

    auto [f_it, f_ins] = frames_.try_emplace(pkt.frame_index);
    FrameAssembly& fa = f_it->second;
    if (f_ins) {
        fa.frame_index = pkt.frame_index;
        fa.timestamp_us = (static_cast<std::uint64_t>(pkt.rtp_timestamp_90khz) * 1000ULL) / 90ULL;
        fa.block_count = std::max<std::uint8_t>(1, pkt.fec_block_count);
    }

    auto [b_it, b_ins] = fa.blocks.try_emplace(pkt.fec_block_index);
    BlockSlot& blk = b_it->second;
    if (b_ins) {
        blk.data_count = pkt.fec_data_shards;
        blk.parity_count = pkt.fec_parity_shards;
        blk.rtp_header_size = pkt.rtp_header_size;
        blk.data_shards.resize(blk.data_count);
        blk.data_present.assign(blk.data_count, false);
        blk.parity_shards.resize(blk.parity_count);
        blk.parity_present.assign(blk.parity_count, false);
    } else if (pkt.fec_data_shards != blk.data_count || pkt.fec_parity_shards != blk.parity_count) {
        return emitted;
    }

    if (pkt.fec_shard_index < blk.data_count) {
        if (!blk.data_present[pkt.fec_shard_index]) {
            blk.data_shards[pkt.fec_shard_index].assign(pkt.raw_shard.begin(), pkt.raw_shard.end());
            blk.data_present[pkt.fec_shard_index] = true;
            blk.max_shard_size = std::max(blk.max_shard_size, pkt.raw_shard.size());
            ++blk.data_received;
        }
    } else {
        const std::size_t p_idx = pkt.fec_shard_index - blk.data_count;
        if (p_idx < blk.parity_count && !blk.parity_present[p_idx]) {
            blk.parity_shards[p_idx].assign(pkt.raw_shard.begin(), pkt.raw_shard.end());
            blk.parity_present[p_idx] = true;
            blk.max_shard_size = std::max(blk.max_shard_size, pkt.raw_shard.size());
            ++blk.parity_received;
        }
    }

    while (!frames_.empty()) {
        auto oldest = frames_.begin();
        const std::uint32_t fidx = oldest->first;

        // Detect completely missing frame(s) where zero packets arrived for [last_emitted_frame_ + 1, fidx).
        if (has_last_emitted_ && fidx > last_emitted_frame_ + 1) {
            const std::uint32_t missing_frame = last_emitted_frame_ + 1;
            const std::uint32_t gap = fidx - missing_frame;
            if (waiting_for_idr_) {
                stats_.frames_dropped += gap;
                last_emitted_frame_ = fidx - 1;
            } else if (highest_frame_seen_ <= missing_frame + max_reorder_frames_) {
                DepacketizedFrame probe;
                if (TryEmitFrame(oldest->second, probe) && probe.is_idr) {
                    stats_.frames_dropped += gap;
                    waiting_for_idr_ = false;
                    last_emitted_frame_ = fidx;
                    ++stats_.frames_completed;
                    emitted.push_back(std::move(probe));
                    frames_.erase(oldest);
                    continue;
                }
                break;
            } else {
                stats_.frames_dropped += gap;
                waiting_for_idr_ = true;
                out_needs_idr = true;
                last_emitted_frame_ = fidx - 1;
            }
        }

        DepacketizedFrame df;
        if (TryEmitFrame(oldest->second, df)) {
            has_last_emitted_ = true;
            last_emitted_frame_ = fidx;
            frames_.erase(oldest);
            if (df.is_idr) {
                waiting_for_idr_ = false;
                ++stats_.frames_completed;
                emitted.push_back(std::move(df));
            } else if (waiting_for_idr_) {
                ++stats_.frames_dropped;
                out_needs_idr = true;
            } else {
                ++stats_.frames_completed;
                emitted.push_back(std::move(df));
            }
            continue;
        }
        if (highest_frame_seen_ > fidx + max_reorder_frames_) {
            ++stats_.frames_dropped;
            waiting_for_idr_ = true;
            out_needs_idr = true;
            has_last_emitted_ = true;
            last_emitted_frame_ = fidx;
            frames_.erase(oldest);
            continue;
        }
        break;
    }
    return emitted;
}

// --- StreamSession ------------------------------------------------------------------------------

StreamSession::~StreamSession() {
    Stop();
}

void StreamSession::Start(const StreamSessionConfig& config) {
    Stop();
    {
        std::lock_guard lock(stop_mu_);
        stop_requested_.store(false, std::memory_order_release);
        suspended_.store(false, std::memory_order_release);
        resume_idr_pending_.store(false, std::memory_order_release);
        idr_requested_.store(false, std::memory_order_release);
        alt_f4_requested_.store(false, std::memory_order_release);
        bitrate_update_pending_.store(false, std::memory_order_release);
        remote_cursor_visible_.store(config.settings.trackpad_mode != TrackpadMode::Off,
                                     std::memory_order_release);
        cursor_vis_update_pending_.store(true, std::memory_order_release);
        bitrate_override_kbps_.store(0, std::memory_order_release);
        initial_bitrate_kbps_.store(0, std::memory_order_release);
        target_fps_.store(60, std::memory_order_release);
        is_emuden_host_.store(config.host.is_emuden_host, std::memory_order_release);
        frame_pacing_mode_.store(config.settings.frame_pacing, std::memory_order_release);
        decoder_recovery_requested_.store(false, std::memory_order_release);
        launch_attempted_.store(false, std::memory_order_release);
        session_launched_.store(false, std::memory_order_release);
        cancelled_.store(false, std::memory_order_release);
        connection_lost_.store(false, std::memory_order_release);
        keepalive_timeout_s_.store(config.keepalive_timeout_seconds, std::memory_order_release);
        last_peer_rx_s_.store(0.0, std::memory_order_release);
        {
            std::lock_guard state_lock(state_mu_);
            active_host_ = config.host;
            active_identity_ = {};
        }
        custom_transport_ = config.custom_transport;
        {
            std::lock_guard in_lock(input_mu_);
            input_queue_.clear();
        }
        {
            std::lock_guard vq_lock(video_queue_mu_);
            video_frame_queue_.clear();
        }
        {
            std::lock_guard f_lock(frame_mu_);
            latest_frame_ = {};
            latest_frame_seq_ = 0;
            latest_frame_ready_ = false;
            last_frame_take_s_ = -1.0;
        }
        {
            std::lock_guard state_lock(state_mu_);
            stats_.is_emuden_host = config.host.is_emuden_host;
            stats_.frame_pacing = config.settings.frame_pacing;
            latest_text_input_state_ = {};
        }
        on_rumble_ = config.on_rumble;
        SetStatus(StreamState::Connecting, "Connecting to " + config.host.name + "...");
        startup_thread_ = std::thread(&StreamSession::RunSession, this, config);
    }
}

void StreamSession::Stop() {
    std::lock_guard lock(stop_mu_);
    stop_requested_.store(true, std::memory_order_release);
    video_queue_cv_.notify_all();

    if (startup_thread_.joinable()) {
        startup_thread_.join();
    }
    if (control_thread_.joinable()) {
        control_thread_.join();
    }
    if (video_thread_.joinable()) {
        video_thread_.join();
    }
    if (video_decode_thread_.joinable()) {
        video_decode_thread_.join();
    }
    if (audio_thread_.joinable()) {
        audio_thread_.join();
    }

    const bool was_launched = session_launched_.load(std::memory_order_acquire);
    const bool was_launch_attempted = launch_attempted_.load(std::memory_order_acquire);
    if ((was_launched || was_launch_attempted) && !cancelled_.exchange(true)) {
        if (connection_lost_.load(std::memory_order_acquire)) {
            log::Info("artemis", "Skipping blocking /cancel because stream connection was already lost/ended.");
        } else {
            SetStatus(StreamState::Stopping, "Restoring PC displays...");
            HostProfile cancel_host;
            ClientIdentity cancel_identity;
            {
                std::lock_guard state_lock(state_mu_);
                cancel_host = active_host_;
                cancel_identity = active_identity_;
            }
            Status cancel_status = CancelStreamSession(cancel_host, cancel_identity, custom_transport_);
            if (!cancel_status) {
                log::Warn("artemis", "CancelStreamSession attempt 1 failed ({}); retrying in 250 ms...",
                          cancel_status.error);
                pal::SleepMs(250);
                cancel_status = CancelStreamSession(cancel_host, cancel_identity, custom_transport_);
            }
            if (cancel_status) {
                log::Info("artemis", "CancelStreamSession succeeded for {} ({})",
                          cancel_host.name.empty() ? cancel_host.address : cancel_host.name,
                          cancel_host.address);
            } else {
                log::Warn("artemis", "CancelStreamSession failed after retry for {} ({}): {}",
                          cancel_host.name.empty() ? cancel_host.address : cancel_host.name,
                          cancel_host.address, cancel_status.error);
            }
        }
        session_launched_.store(false, std::memory_order_release);
        launch_attempted_.store(false, std::memory_order_release);
    }
    SetStatus(StreamState::Disconnected, "Disconnected");
}

StreamState StreamSession::State() const {
    std::lock_guard lock(state_mu_);
    return stats_.state;
}

StreamStats StreamSession::Stats() const {
    std::lock_guard lock(state_mu_);
    return stats_;
}

bool StreamSession::TakeLatestFrame(std::uint64_t& in_out_seq,
                                    pal::media::DecodedVideoFrame& out_frame) {
    std::lock_guard lock(frame_mu_);
    if (!latest_frame_ready_ || latest_frame_seq_ <= in_out_seq || !latest_frame_.HasData()) {
        return false;
    }
    const FramePacingMode mode = frame_pacing_mode_.load(std::memory_order_acquire);
    const double now_s = pal::NowSeconds();
    if (mode != FramePacingMode::WarpLowLatency && last_frame_take_s_ >= 0.0) {
        const double fps = static_cast<double>(std::max(30, target_fps_.load(std::memory_order_acquire)));
        const double interval_s = 1.0 / fps;
        const double gate_frac = (mode == FramePacingMode::Smooth) ? 0.90 : 0.50;
        if ((now_s - last_frame_take_s_) < interval_s * gate_frac) {
            return false;
        }
    }
    std::swap(out_frame, latest_frame_);
    latest_frame_ready_ = false;
    in_out_seq = latest_frame_seq_;
    last_frame_take_s_ = now_s;
    return true;
}

void StreamSession::SendInputPacket(std::span<const std::uint8_t> input_payload) {
    if (input_payload.empty() || stop_requested_.load(std::memory_order_acquire)) {
        return;
    }
    std::lock_guard lock(input_mu_);
    if (input_queue_.size() >= 128) {
        input_queue_.pop_front();
    }
    input_queue_.emplace_back(input_payload.begin(), input_payload.end());
}

void StreamSession::SendGamepad(const GamepadInputState& state) {
    const std::vector<std::uint8_t> pkt = EncodeGamepadPacket(state);
    SendInputPacket(pkt);
}

void StreamSession::SendUtf8Text(std::string_view utf8_text) {
    if (utf8_text.empty() || stop_requested_.load(std::memory_order_acquire)) {
        return;
    }
    const std::vector<std::uint8_t> pkt = EncodeUtf8TextPacket(utf8_text);
    if (!pkt.empty()) {
        SendInputPacket(pkt);
    }
}

void StreamSession::SendKeyTap(std::uint16_t virtual_key, std::uint8_t modifiers) {
    if (virtual_key == 0 || stop_requested_.load(std::memory_order_acquire)) {
        return;
    }
    SendInputPacket(EncodeKeyboardPacket(virtual_key, true, modifiers));
    SendInputPacket(EncodeKeyboardPacket(virtual_key, false, modifiers));
}

TextInputFocusEvent StreamSession::LatestTextInputState() const {
    std::lock_guard lock(state_mu_);
    return latest_text_input_state_;
}

void StreamSession::SendAltF4() {
    if (stop_requested_.load(std::memory_order_acquire)) {
        return;
    }
    alt_f4_requested_.store(true, std::memory_order_release);
}

void StreamSession::SetBitrateOverrideKbps(int kbps) {
    const int clamped = kbps <= 0 ? 0 : std::clamp(kbps, 2000, 150000);
    bitrate_override_kbps_.store(clamped, std::memory_order_release);
    bitrate_update_pending_.store(true, std::memory_order_release);
    std::lock_guard lock(state_mu_);
    if (clamped > 0) {
        stats_.bitrate_kbps = clamped;
    } else if (const int init = initial_bitrate_kbps_.load(std::memory_order_acquire); init > 0) {
        stats_.bitrate_kbps = init;
    }
}

void StreamSession::SetFramePacingMode(FramePacingMode mode) {
    frame_pacing_mode_.store(mode, std::memory_order_release);
    std::lock_guard lock(state_mu_);
    stats_.frame_pacing = mode;
}

void StreamSession::SetRemoteCursorVisible(bool visible) {
    remote_cursor_visible_.store(visible, std::memory_order_release);
    cursor_vis_update_pending_.store(true, std::memory_order_release);
}

void StreamSession::SetSuspended(bool suspended) {
    const bool prev = suspended_.exchange(suspended, std::memory_order_acq_rel);
    if (prev == suspended) {
        return;
    }
    if (suspended) {
        {
            std::lock_guard q_lock(video_queue_mu_);
            video_frame_queue_.clear();
        }
        video_queue_cv_.notify_all();
    } else {
        last_peer_rx_s_.store(pal::NowSeconds(), std::memory_order_release);
        {
            std::lock_guard q_lock(video_queue_mu_);
            video_frame_queue_.clear();
        }
        {
            std::lock_guard f_lock(frame_mu_);
            last_frame_take_s_ = -1.0;
        }
        decoder_recovery_requested_.store(true, std::memory_order_release);
        resume_idr_pending_.store(true, std::memory_order_release);
        idr_requested_.store(true, std::memory_order_release);
        video_queue_cv_.notify_all();
    }
}

void StreamSession::RequestIdrFrame() {
    idr_requested_.store(true, std::memory_order_release);
}

void ParseRtspPunchEndpoint(const RtspResponse& resp,
                            std::string_view fallback_ip,
                            std::uint16_t fallback_port,
                            std::string& out_ip,
                            std::uint16_t& out_port) {
    out_ip = std::string(fallback_ip);
    out_port = fallback_port;
    if (const auto it = resp.headers.find("x-emuden-host-ip"); it != resp.headers.end()) {
        const std::string ip = Trim(it->second);
        if (!ip.empty() && pal::net::Address::Parse(ip)) {
            out_ip = ip;
        }
    }
    if (const auto it = resp.headers.find("x-emuden-host-port"); it != resp.headers.end()) {
        const int p = std::atoi(it->second.c_str());
        if (p > 0 && p <= 65535) {
            out_port = static_cast<std::uint16_t>(p);
        }
    }
}

void StreamSession::SetStatus(StreamState state, std::string status_text, std::string error) {
    std::lock_guard lock(state_mu_);
    stats_.state = state;
    stats_.status_text = std::move(status_text);
    if (!error.empty()) {
        stats_.error = std::move(error);
    } else if (state != StreamState::Failed) {
        stats_.error.clear();
    }
}

void StreamSession::RunSession(StreamSessionConfig config) {
    auto fail = [&](const std::string& msg) {
        log::Warn("artemis", "stream failed: {}", msg);
        SetStatus(StreamState::Failed, msg, msg);
    };

    auto id = LoadOrCreateClientIdentity(config.streaming_dir);
    if (!id) {
        return fail("Client identity setup failed: " + id.error());
    }
    {
        std::lock_guard state_lock(state_mu_);
        active_identity_ = *id;
    }
    if (stop_requested_.load()) {
        return;
    }

    // 1. Query /serverinfo for current game, HTTPS port, and Apollo virtual display support.
    SetStatus(StreamState::Connecting, "Querying " + config.host.name + "...");
    HostProfile host = config.host;
    BridgedHostEndpoint bridge_ep = ResolveHostForBridge(host);
    ServerInfo info{};
    const double t_serverinfo = pal::NowSeconds();
    auto si = FetchServerInfo(host, id->unique_id);
    if (!si && !bridge_ep.active && !stop_requested_.load() && ReverseHostBridge::Global().IsGoogleDriveReady()) {
        SetStatus(StreamState::Connecting, "Connecting to " + config.host.name + " via Google Drive...");
        bridge_ep = ReverseHostBridge::Global().ConnectHostViaWan(host, 9000);
        if (bridge_ep.active && !stop_requested_.load()) {
            si = FetchServerInfo(host, id->unique_id);
        }
    }
    if (si) {
        info = *si;
        if (!info.unique_id.empty()) {
            host.unique_id = info.unique_id;
            if (!bridge_ep.active) {
                bridge_ep = ResolveHostForBridge(host);
            }
        }
        if (info.https_port != 0) {
            host.https_port = info.https_port;
        }
        host.supports_apollo_virtual_display =
            host.supports_apollo_virtual_display || info.supports_apollo_virtual_display;
        host.is_emuden_host = host.is_emuden_host || info.is_emuden_host;
        log::Info("artemis", "/serverinfo completed in {:.1f} ms (https_port={}, vd={}, currentgame={}, bridged={}, wan={})",
                  (pal::NowSeconds() - t_serverinfo) * 1000.0, host.https_port,
                  host.supports_apollo_virtual_display, info.current_game_id, bridge_ep.active, bridge_ep.is_wan);
    } else {
        log::Warn("artemis", "/serverinfo failed in {:.1f} ms (continuing with saved host): {}",
                  (pal::NowSeconds() - t_serverinfo) * 1000.0, si.error());
    }
    {
        std::lock_guard state_lock(state_mu_);
        active_host_ = host;
    }
    if (stop_requested_.load()) {
        return;
    }

    // 2. Probe local decoder availability (cached when Auto) + network quality -> optimal profile (defaulting virtual_display=true for Apollo).
    ClientCapabilities caps = config.client_caps;
    if (config.settings.codec == Codec::Auto) {
        static std::once_flag probe_once;
        static bool cached_av1 = false;
        static bool cached_hevc = false;
        std::call_once(probe_once, [] {
            cached_av1 = static_cast<bool>(pal::media::VideoDecoder::Create(pal::media::VideoCodec::Av1, 1280, 720, 60));
            cached_hevc = static_cast<bool>(pal::media::VideoDecoder::Create(pal::media::VideoCodec::Hevc, 1280, 720, 60));
        });
        if (!cached_av1) {
            caps.supports_av1 = false;
        }
        if (!cached_hevc) {
            caps.supports_hevc = false;
        }
    }

    ProbeConfig pcfg;
    pcfg.host_address = bridge_ep.active ? bridge_ep.address : host.address;
    pcfg.port = bridge_ep.active ? bridge_ep.http_port : host.http_port;
    pcfg.probe_count = 6;
    pcfg.timeout_ms = 2400;
    NetworkMetrics metrics = ProbeHostNetwork(pcfg);
    if (bridge_ep.active && bridge_ep.rtt_ms > 0.0) {
        metrics.min_rtt_ms = std::max(metrics.min_rtt_ms, bridge_ep.rtt_ms);
        metrics.avg_rtt_ms = std::max(metrics.avg_rtt_ms, bridge_ep.rtt_ms);
    }
    if (bridge_ep.active && bridge_ep.is_wan) {
        metrics.is_lan = false;
        const double rtt_s = std::max(0.010, metrics.avg_rtt_ms / 1000.0);
        const double wan_est = std::clamp(0.8 / rtt_s, 6.0, 50.0);
        metrics.estimated_mbps = std::min(metrics.estimated_mbps, wan_est);
        if (keepalive_timeout_s_.load(std::memory_order_acquire) < 10.0) {
            keepalive_timeout_s_.store(10.0, std::memory_order_release);
        }
    }
    StreamSettings settings = config.settings;
    if (settings.codec == Codec::DenWave && !host.is_emuden_host) {
        log::Warn("artemis", "DenWave requires EmuDEN Host; falling back to Auto codec.");
        settings.codec = Codec::Auto;
    }
    if (!host.virtual_display) {
        settings.virtual_display = false;
    } else if (host.supports_apollo_virtual_display) {
        settings.virtual_display = true;
    }
    ResolvedStreamProfile profile = SelectOptimalProfile(metrics, caps, settings);
    if (host.supports_apollo_virtual_display && settings.virtual_display) {
        profile.virtual_display = true;
    }
    log::Info("artemis",
              "Resolved profile: tier={}, codec={}, {}x{}@{}, {} kbps, FEC {}%, probe rtt={:.1f}ms jitter={:.1f}ms loss={:.1f}%",
              ToString(profile.tier), ToString(profile.codec), profile.width, profile.height,
              profile.fps, profile.bitrate_kbps, profile.fec_percentage,
              metrics.min_rtt_ms, metrics.jitter_ms, metrics.packet_loss_pct);

    initial_bitrate_kbps_.store(profile.bitrate_kbps, std::memory_order_release);
    target_fps_.store(profile.fps, std::memory_order_release);
    is_emuden_host_.store(host.is_emuden_host, std::memory_order_release);
    frame_pacing_mode_.store(profile.frame_pacing, std::memory_order_release);
    {
        const int override_br = bitrate_override_kbps_.load(std::memory_order_acquire);
        std::lock_guard lock(state_mu_);
        stats_.codec = profile.codec;
        stats_.width = profile.width;
        stats_.height = profile.height;
        stats_.target_fps = profile.fps;
        stats_.bitrate_kbps = override_br > 0 ? override_br : profile.bitrate_kbps;
        stats_.fec_percentage = profile.fec_percentage;
        stats_.rtt_ms = metrics.min_rtt_ms;
        stats_.virtual_display_active = profile.virtual_display;
        stats_.is_emuden_host = host.is_emuden_host;
        stats_.frame_pacing = profile.frame_pacing;
    }
    if (stop_requested_.load()) {
        return;
    }

    // 3. Generate random 16B RI key + launch/resume over mutual-TLS HTTPS (resolving app_id if needed).
    std::array<std::uint8_t, 16> ri_key{};
    std::uint32_t ri_key_id = 0;
    if (auto rb = pal::artemis::RandomBytes(16); rb && rb->size() == 16) {
        std::memcpy(ri_key.data(), rb->data(), 16);
    } else {
        std::random_device rd;
        for (auto& b : ri_key) {
            b = static_cast<std::uint8_t>(rd() & 0xFFu);
        }
    }
    ri_key_id = ReadBe32(ri_key, 0);

    const bool desktop_vd = profile.virtual_display && ToLower(Trim(config.app_title)) == "desktop";

    LaunchParams lparams;
    lparams.app_id = config.app_id;
    lparams.profile = profile;
    lparams.ri_key_hex = BytesToHex(ri_key);
    lparams.ri_key_id = ri_key_id;
    lparams.local_audio_play_mode = config.local_audio_play_mode;
    // Apollo dd_resolution_option = auto requires sops=1 to apply client mode & monitor isolation.
    lparams.sops = true;
    lparams.resume = !desktop_vd && (info.current_game_id != 0 && info.current_game_id == config.app_id);

    SetStatus(StreamState::Connecting, "Launching " + config.app_title + " on " + host.name + "...");
    const double t_launch = pal::NowSeconds();
    log::Info("artemis", "Sending /{} (app_id={}, title='{}', {}x{}@{}, vd={}, sops={}, resume={})",
              lparams.resume ? "resume" : "launch",
              static_cast<std::uint32_t>(lparams.app_id), config.app_title, profile.width,
              profile.height, profile.fps, profile.virtual_display, lparams.sops, lparams.resume);
    {
        std::lock_guard state_lock(state_mu_);
        active_host_ = host;
        active_identity_ = *id;
    }
    launch_attempted_.store(true, std::memory_order_release);
    auto launch = LaunchOrResolveStreamSession(host, *id, lparams, config.app_title,
                                               info.current_game_id, config.custom_transport);
    if (!launch || !launch->game_session || launch->rtsp_session_url.empty()) {
        return fail("[/launch] " +
                    (launch ? std::string("Host did not return an RTSP session URL.") : launch.error()));
    }
    log::Info("artemis", "/launch completed in {:.1f} ms (resolved app_id={}, rtsp='{}')",
              (pal::NowSeconds() - t_launch) * 1000.0, static_cast<std::uint32_t>(lparams.app_id),
              launch->rtsp_session_url);
    session_launched_.store(true, std::memory_order_release);
    if (stop_requested_.load()) {
        return;
    }

    // 4. Stateless per-request RTSP negotiation (Apollo closes the TCP socket after each command).
    SetStatus(StreamState::Connecting, "Negotiating RTSP session...");
    RtspEndpoint rtsp_ep = ParseRtspEndpoint(launch->rtsp_session_url, host.address);
    if (bridge_ep.active && bridge_ep.rtsp_port != 0) {
        rtsp_ep.host = bridge_ep.address;
        rtsp_ep.port = bridge_ep.rtsp_port;
    } else if (rtsp_ep.host.empty() || rtsp_ep.host == "0.0.0.0" || rtsp_ep.host == "::") {
        rtsp_ep.host = host.address;
    }

    const bool bridged_punch = bridge_ep.active && (!bridge_ep.client_lan_ip.empty() || bridge_ep.is_wan);
    std::unique_ptr<pal::net::UdpSocket> pre_audio_sock;
    std::unique_ptr<pal::net::UdpSocket> pre_video_sock;
    std::unique_ptr<pal::net::UdpSocket> pre_control_sock;
    StunMappedAddress audio_ext{};
    StunMappedAddress video_ext{};
    StunMappedAddress ctrl_ext{};
    if (bridged_punch) {
        auto a_res = pal::net::OpenUdp(0, false);
        auto v_res = pal::net::OpenUdp(0, false);
        auto c_res = pal::net::OpenUdp(0, false);
        if (!a_res || !v_res || !c_res) {
            return fail("[UDP] Could not pre-bind client UDP sockets for NAT punch.");
        }
        pre_audio_sock = a_res.take();
        pre_video_sock = v_res.take();
        pre_control_sock = c_res.take();
        pre_video_sock->SetReceiveBufferSize(4 * 1024 * 1024);
        pre_audio_sock->SetReceiveBufferSize(512 * 1024);
        pre_control_sock->SetReceiveBufferSize(512 * 1024);

        // Over the internet, routers rewrite ephemeral UDP source ports: discover each media
        // socket's actual STUN-mapped external IP:port in parallel before RTSP SETUP.
        if (bridge_ep.is_wan) {
            const auto stun_servers = ResolveStunServerAddresses();
            if (!stun_servers.empty()) {
                std::thread t_a([&] {
                    if (const auto r = ProbeStunOnUdpSocket(*pre_audio_sock, 450, stun_servers); r.ok) {
                        audio_ext = r.mapped;
                    }
                });
                std::thread t_v([&] {
                    if (const auto r = ProbeStunOnUdpSocket(*pre_video_sock, 450, stun_servers); r.ok) {
                        video_ext = r.mapped;
                    }
                });
                std::thread t_c([&] {
                    if (const auto r = ProbeStunOnUdpSocket(*pre_control_sock, 450, stun_servers); r.ok) {
                        ctrl_ext = r.mapped;
                    }
                });
                t_a.join();
                t_v.join();
                t_c.join();
                log::Info("artemis", "[WanMedia] Client STUN media ports: audio={}:{}, video={}:{}, ctrl={}:{}",
                          audio_ext.ip_string, audio_ext.port, video_ext.ip_string, video_ext.port,
                          ctrl_ext.ip_string, ctrl_ext.port);
            }
        }
    }

    const std::string base_rtsp = std::format("rtsp://{}:{}", rtsp_ep.host, rtsp_ep.port);
    int cseq = 1;

    auto rtsp_step = [&](std::string_view stage, std::string_view method, std::string_view target_url,
                         const std::vector<std::pair<std::string, std::string>>& headers = {},
                         std::string_view body = {}) -> Result<RtspResponse> {
        const double t0 = pal::NowSeconds();
        const std::string req = BuildRtspRequest(method, target_url, cseq++, headers, body);
        auto res = SendRtspTransaction(rtsp_ep.host, rtsp_ep.port, req, 10000);
        const double ms = (pal::NowSeconds() - t0) * 1000.0;
        if (!res) {
            return Status::Fail(std::format("[{}] {}", stage, res.error()));
        }
        if (res->status_code != 200) {
            return Status::Fail(std::format("[{}] Host returned status {} ({}).",
                                            stage, res->status_code, res->reason));
        }
        log::Info("artemis", "{} completed in {:.1f} ms", stage, ms);
        return res;
    };

    if (auto r = rtsp_step("RTSP OPTIONS", "OPTIONS", base_rtsp); !r) {
        return fail(r.error());
    }
    if (auto r = rtsp_step("RTSP DESCRIBE", "DESCRIBE", base_rtsp,
                           {{"Accept", "application/sdp"},
                            {"If-Modified-Since", "Thu, 01 Jan 1970 00:00:00 GMT"}});
        !r) {
        return fail(r.error());
    }

    auto make_setup_headers = [&](std::string_view session_id, std::uint16_t fallback_port,
                                  const std::unique_ptr<pal::net::UdpSocket>& pre_sock,
                                  const StunMappedAddress& ext) {
        const std::uint16_t local_p = pre_sock ? pre_sock->Port() : fallback_port;
        std::vector<std::pair<std::string, std::string>> h;
        if (!session_id.empty()) {
            h.emplace_back("Session", std::string(session_id));
        }
        h.emplace_back("Transport", std::format("unicast;X-GS-ClientPort={}-{}", local_p, local_p + 1));
        if (bridged_punch && pre_sock) {
            const std::string adv_ip = !ext.ip_string.empty() ? ext.ip_string : bridge_ep.client_lan_ip;
            const std::uint16_t adv_port = ext.port != 0 ? ext.port : local_p;
            if (!adv_ip.empty()) {
                h.emplace_back("X-EmuDEN-Client-IP", adv_ip);
            }
            h.emplace_back("X-EmuDEN-Client-Port", std::to_string(adv_port));
        }
        return h;
    };

    auto setup_audio = rtsp_step("RTSP SETUP audio", "SETUP", base_rtsp + "/streamid=audio/0/0",
                                 make_setup_headers({}, 50000, pre_audio_sock, audio_ext));
    if (!setup_audio) {
        return fail(setup_audio.error());
    }
    const std::string rtsp_session =
        setup_audio->headers.contains("session") ? CleanRtspSessionId(setup_audio->headers.at("session")) : "DEADBEEF";
    const std::uint16_t audio_port = ParseServerPortFromTransport(
        setup_audio->headers.contains("transport") ? setup_audio->headers.at("transport") : "", 48000);
    const std::string audio_ping = setup_audio->headers.contains("x-ss-ping-payload")
                                       ? Trim(setup_audio->headers.at("x-ss-ping-payload"))
                                       : "";

    auto setup_video = rtsp_step("RTSP SETUP video", "SETUP", base_rtsp + "/streamid=video/0/0",
                                 make_setup_headers(rtsp_session, 50002, pre_video_sock, video_ext));
    if (!setup_video) {
        return fail(setup_video.error());
    }
    const std::uint16_t video_port = ParseServerPortFromTransport(
        setup_video->headers.contains("transport") ? setup_video->headers.at("transport") : "", 47998);
    const std::string video_ping = setup_video->headers.contains("x-ss-ping-payload")
                                       ? Trim(setup_video->headers.at("x-ss-ping-payload"))
                                       : "";

    auto setup_ctrl = rtsp_step("RTSP SETUP control", "SETUP", base_rtsp + "/streamid=control/13/0",
                                make_setup_headers(rtsp_session, 50004, pre_control_sock, ctrl_ext));
    if (!setup_ctrl) {
        return fail(setup_ctrl.error());
    }
    const std::uint16_t control_port = ParseServerPortFromTransport(
        setup_ctrl->headers.contains("transport") ? setup_ctrl->headers.at("transport") : "", 47999);
    std::uint32_t connect_data = 0;
    if (setup_ctrl->headers.contains("x-ss-connect-data")) {
        connect_data = static_cast<std::uint32_t>(
            std::strtoul(setup_ctrl->headers.at("x-ss-connect-data").c_str(), nullptr, 10));
    }

    const std::string sdp = BuildArtemisSdp(profile, rtsp_ep.host);
    if (auto announce = rtsp_step("RTSP ANNOUNCE", "ANNOUNCE", base_rtsp + "/streamid=control/13/0",
                                  {{"Session", rtsp_session}, {"Host", rtsp_ep.host}}, sdp);
        !announce) {
        return fail(announce.error());
    }

    if (auto play = rtsp_step("RTSP PLAY", "PLAY", base_rtsp + "/", {{"Session", rtsp_session}}); !play) {
        return fail(play.error());
    }

    if (stop_requested_.load()) {
        return;
    }

    // 5. Spawn Control, Video, and Audio threads.
    const std::string base_punch_ip =
        (bridge_ep.sibling_nat || bridge_ep.is_wan) ? bridge_ep.host_punch_ip : std::string();
    std::string ctrl_punch_ip, video_punch_ip, audio_punch_ip;
    std::uint16_t ctrl_punch_port = control_port;
    std::uint16_t video_punch_port = video_port;
    std::uint16_t audio_punch_port = audio_port;
    ParseRtspPunchEndpoint(*setup_ctrl, base_punch_ip, control_port, ctrl_punch_ip, ctrl_punch_port);
    ParseRtspPunchEndpoint(*setup_video, base_punch_ip, video_port, video_punch_ip, video_punch_port);
    ParseRtspPunchEndpoint(*setup_audio, base_punch_ip, audio_port, audio_punch_ip, audio_punch_port);

    SetStatus(StreamState::Connecting, "Connecting A/V & control channels...");
    log::Info("artemis",
              "Starting A/V & control channels (ctrl={}->{}:{}, video={}->{}:{}, audio={}->{}:{}, punch={}, wan={})",
              control_port, ctrl_punch_ip, ctrl_punch_port, video_port, video_punch_ip, video_punch_port,
              audio_port, audio_punch_ip, audio_punch_port, bridged_punch, bridge_ep.is_wan);
    control_thread_ = std::thread(&StreamSession::ControlLoop, this, rtsp_ep.host, control_port,
                                  connect_data, ri_key, std::move(pre_control_sock), bridged_punch,
                                  ctrl_punch_ip, ctrl_punch_port);
    video_decode_thread_ = std::thread(&StreamSession::VideoDecodeLoop, this, profile);
    video_thread_ = std::thread(&StreamSession::VideoLoop, this, rtsp_ep.host, video_port,
                                video_ping, profile, std::move(pre_video_sock), bridged_punch,
                                video_punch_ip, video_punch_port);
    audio_thread_ = std::thread(&StreamSession::AudioLoop, this, rtsp_ep.host, audio_port,
                                audio_ping, profile.audio_channels, std::move(pre_audio_sock), bridged_punch,
                                audio_punch_ip, audio_punch_port);
}

void StreamSession::ControlLoop(std::string host_address,
                                std::uint16_t control_port,
                                std::uint32_t connect_data,
                                std::array<std::uint8_t, 16> ri_key,
                                std::unique_ptr<pal::net::UdpSocket> prebound_sock,
                                bool bridged_udp_punch,
                                std::string punch_target_ip,
                                std::uint16_t punch_target_port) {
    const auto dst = pal::net::Address::Parse(host_address);
    if (!dst) {
        const std::string err = "[ENet control] Invalid control host IP: " + host_address;
        SetStatus(StreamState::Failed, err, err);
        stop_requested_.store(true, std::memory_order_release);
        return;
    }
    pal::net::Address peer{dst->ip, control_port};
    bool peer_ready = !bridged_udp_punch;
    std::optional<pal::net::Address> sibling_punch_dst;
    if (bridged_udp_punch && !punch_target_ip.empty()) {
        if (auto p = pal::net::Address::Parse(punch_target_ip)) {
            sibling_punch_dst = pal::net::Address{p->ip, punch_target_port != 0 ? punch_target_port : control_port};
        }
    }
    std::unique_ptr<pal::net::UdpSocket> sock = std::move(prebound_sock);
    if (!sock) {
        auto sock_res = pal::net::OpenUdp(0, false);
        if (!sock_res) {
            const std::string err = "[ENet control] Could not open control UDP socket: " + sock_res.error();
            SetStatus(StreamState::Failed, err, err);
            stop_requested_.store(true, std::memory_order_release);
            return;
        }
        sock = sock_res.take();
        sock->SetReceiveBufferSize(512 * 1024);
    }

    std::random_device rd;
    const std::uint32_t connect_id = (static_cast<std::uint32_t>(rd()) | 1u);

    bool connected = false;
    bool alt_f4_held = false;
    double alt_f4_release_at = 0.0;
    std::uint16_t server_peer_id = 0x0FFFu;
    std::uint8_t outgoing_session_id = 0;
    std::uint16_t next_reliable_seq_ch0 = 1; // CTRL_CHANNEL_GENERIC
    std::uint16_t next_reliable_seq_ch1 = 1; // CTRL_CHANNEL_URGENT (IDR recovery)
    std::uint16_t next_sys_reliable_seq = 2; // Channel 0xFF (CONNECT used seq 1)
    std::uint32_t enc_seq = 0;

    auto send_connect = [&] {
        if (!peer_ready) {
            return;
        }
        const auto pkt = BuildEnetConnectPacket(connect_id, connect_data, MonotonicMs16(), 0);
        sock->SendTo(peer, pkt);
    };

    const std::span<const std::uint8_t> punch_bytes(
        reinterpret_cast<const std::uint8_t*>(kEmudenUdpPunchMagic.data()), kEmudenUdpPunchMagic.size());
    const double connect_start = pal::NowSeconds();
    double last_punch_sent = connect_start - 1.0;
    if (peer_ready) {
        send_connect();
        log::Info("artemis", "[ENet control] CONNECT sent to {}:{} (connect_data={})",
                  host_address, control_port, connect_data);
    } else {
        if (sibling_punch_dst) {
            sock->SendTo(*sibling_punch_dst, punch_bytes);
            last_punch_sent = connect_start;
        }
        log::Info("artemis", "[ENet control] Waiting for host UDP NAT punch on port {}...", sock->Port());
    }
    double last_connect_sent = connect_start;
    double last_periodic_ping = connect_start;
    double last_enet_ping = connect_start;

    struct PendingReliable {
        std::uint8_t channel = 0;
        std::uint16_t seq = 0;
        double last_sent = 0.0;
        std::vector<std::uint8_t> packet;
    };
    std::vector<PendingReliable> pending;

    auto send_control = [&](std::uint16_t ptype, std::span<const std::uint8_t> payload,
                            std::uint8_t channel = 0) {
        const std::vector<std::uint8_t> enc =
            BuildEncryptedControlMessage(ri_key, enc_seq++, ptype, payload, true);
        if (enc.empty()) {
            return;
        }
        const std::uint16_t seq = (channel == 1) ? next_reliable_seq_ch1++ : next_reliable_seq_ch0++;
        const auto enet_pkt = BuildEnetSendReliablePacket(
            server_peer_id, outgoing_session_id, channel, seq, MonotonicMs16(), enc);
        sock->SendTo(peer, enet_pkt);
        pending.push_back({channel, seq, pal::NowSeconds(), enet_pkt});
    };

    while (!stop_requested_.load(std::memory_order_acquire)) {
        const double now = pal::NowSeconds();
        if (!connected) {
            if (now - connect_start >= 12.0) {
                const std::string err = std::format(
                    "[ENet control] Timed out waiting for host control handshake (port {}).", control_port);
                log::Warn("artemis", "{}", err);
                SetStatus(StreamState::Failed, err, err);
                stop_requested_.store(true, std::memory_order_release);
                break;
            }
            if (!peer_ready && sibling_punch_dst && now - last_punch_sent >= 0.10) {
                sock->SendTo(*sibling_punch_dst, punch_bytes);
                last_punch_sent = now;
            }
            if (peer_ready && now - last_connect_sent >= 0.25) {
                send_connect();
                last_connect_sent = now;
            }
        }

        bool had_activity = false;
        while (auto dg = sock->Receive()) {
            had_activity = true;
            if (bridged_udp_punch && dg->from.ip != 0 && dg->from.port != 0 &&
                (!peer_ready || (IsUdpPunchPacket(dg->data) && dg->from != peer))) {
                peer = dg->from;
                peer_ready = true;
                log::Info("artemis", "[ENet control] [NAT punch] Learned direct peer {}", peer.ToString());
                if (!connected) {
                    send_connect();
                    last_connect_sent = pal::NowSeconds();
                }
            }
            if (IsUdpPunchPacket(dg->data)) {
                continue;
            }
            if (!connected) {
                EnetVerifyConnectInfo vc{};
                if (ParseEnetVerifyConnect(dg->data, vc)) {
                    server_peer_id = vc.server_peer_id;
                    outgoing_session_id = vc.outgoing_session_id;
                    connected = true;
                    last_peer_rx_s_.store(now, std::memory_order_release);
                    log::Info("artemis", "[ENet control] VERIFY_CONNECT received in {:.1f} ms (peer={}, session={})",
                              (pal::NowSeconds() - connect_start) * 1000.0, server_peer_id, outgoing_session_id);
                    // Acknowledge VERIFY_CONNECT so Apollo fires ENET_EVENT_TYPE_CONNECT.
                    const auto ack = BuildEnetAckPacket(
                        server_peer_id, outgoing_session_id, 0xFFu, vc.reliable_seq, vc.header_sent_time,
                        MonotonicMs16());
                    sock->SendTo(peer, ack);
                    // Send START_B (0x0307) immediately using SS_ENC_CONTROL_V2 encryption.
                    const std::array<std::uint8_t, 1> start_b_payload = {0x00};
                    send_control(0x0307u, start_b_payload);
                    SetStatus(StreamState::Streaming, "Streaming");
                }
                continue;
            }

            if (dg->data.size() < 2) {
                continue;
            }
            last_peer_rx_s_.store(now, std::memory_order_release);
            const std::uint16_t hdr = ReadBe16(dg->data, 0);
            const bool has_time = (hdr & 0x8000u) != 0;
            const std::uint16_t recv_sent_time = (has_time && dg->data.size() >= 4) ? ReadBe16(dg->data, 2) : 0;
            std::size_t off = has_time ? 4u : 2u;

            while (off + 4 <= dg->data.size()) {
                const std::uint8_t cmd_byte = dg->data[off];
                const std::uint8_t cmd_num = cmd_byte & 0x0Fu;
                const bool need_ack = (cmd_byte & 0x80u) != 0;
                const std::uint8_t ch = dg->data[off + 1];
                const std::uint16_t rseq = ReadBe16(dg->data, off + 2);

                std::size_t cmd_len = 4;
                if (cmd_num == 1) { // ACKNOWLEDGE
                    cmd_len = 8;
                    if (off + cmd_len <= dg->data.size()) {
                        const std::uint16_t acked_seq = ReadBe16(dg->data, off + 4);
                        const std::uint16_t ack_sent_time = ReadBe16(dg->data, off + 6);
                        const std::uint16_t now_ms16 = MonotonicMs16();
                        const std::uint16_t sample_ms = static_cast<std::uint16_t>(now_ms16 - ack_sent_time);
                        if (sample_ms > 0 && sample_ms < 2000) {
                            std::lock_guard lock(state_mu_);
                            stats_.rtt_ms = stats_.rtt_ms <= 0.0
                                                ? static_cast<double>(sample_ms)
                                                : (stats_.rtt_ms * 0.8 + static_cast<double>(sample_ms) * 0.2);
                        }
                        std::erase_if(pending, [&](const PendingReliable& p) {
                            return p.channel == ch && p.seq == acked_seq;
                        });
                    }
                } else if (cmd_num == 4) { // DISCONNECT
                    cmd_len = 8;
                    if (need_ack) {
                        sock->SendTo(peer, BuildEnetAckPacket(server_peer_id, outgoing_session_id, ch,
                                                              rseq, recv_sent_time, MonotonicMs16()));
                    }
                    connection_lost_.store(true, std::memory_order_release);
                    SetStatus(StreamState::Disconnected, "Host ended stream");
                    stop_requested_.store(true, std::memory_order_release);
                    video_queue_cv_.notify_all();
                    break;
                } else if (cmd_num == 5) { // PING
                    cmd_len = 4;
                } else if (cmd_num == 6) { // SEND_RELIABLE
                    if (off + 6 > dg->data.size()) {
                        break;
                    }
                    const std::uint16_t dlen = ReadBe16(dg->data, off + 4);
                    cmd_len = 6u + dlen;
                    if (off + cmd_len <= dg->data.size()) {
                        const auto enc = std::span<const std::uint8_t>(dg->data).subspan(off + 6, dlen);
                        if (enc.size() >= 24 && ReadLe16(enc, 0) == 0x0001u) {
                            const std::uint32_t seq = ReadLe32(enc, 4);
                            const auto tag = enc.subspan(8, 16);
                            const auto ct = enc.subspan(24);
                            std::array<std::uint8_t, 12> iv{};
                            iv[0] = static_cast<std::uint8_t>(seq & 0xFFu);
                            iv[1] = static_cast<std::uint8_t>((seq >> 8) & 0xFFu);
                            iv[2] = static_cast<std::uint8_t>((seq >> 16) & 0xFFu);
                            iv[3] = static_cast<std::uint8_t>((seq >> 24) & 0xFFu);
                            iv[10] = 'H';
                            iv[11] = 'C';
                            std::vector<std::uint8_t> pt;
                            if (Aes128GcmDecrypt(ri_key, iv, ct, tag, pt)) {
                                if (const auto rumble = ParseRumblePacket(pt); rumble && on_rumble_) {
                                    on_rumble_(rumble->controller_number, rumble->low_freq_motor,
                                               rumble->high_freq_motor);
                                } else if (const auto ti = ParseTextInputStatePacket(pt)) {
                                    std::lock_guard lock(state_mu_);
                                    latest_text_input_state_ = *ti;
                                }
                            }
                        } else if (const auto rumble = ParseRumblePacket(enc); rumble && on_rumble_) {
                            on_rumble_(rumble->controller_number, rumble->low_freq_motor,
                                       rumble->high_freq_motor);
                        } else if (const auto ti = ParseTextInputStatePacket(enc)) {
                            std::lock_guard lock(state_mu_);
                            latest_text_input_state_ = *ti;
                        }
                    }
                } else if (cmd_num == 7 || cmd_num == 9) { // SEND_UNRELIABLE / UNSEQUENCED
                    if (off + 8 > dg->data.size()) {
                        break;
                    }
                    const std::uint16_t dlen = ReadBe16(dg->data, off + 6);
                    cmd_len = 8u + dlen;
                } else if (cmd_num == 8 || cmd_num == 12) { // SEND_FRAGMENT
                    if (off + 24 > dg->data.size()) {
                        break;
                    }
                    const std::uint16_t dlen = ReadBe16(dg->data, off + 6);
                    cmd_len = 24u + dlen;
                } else if (cmd_num == 10) { // BANDWIDTH_LIMIT
                    cmd_len = 12;
                } else if (cmd_num == 11) { // THROTTLE_CONFIGURE
                    cmd_len = 16;
                } else {
                    break;
                }

                if (off + cmd_len > dg->data.size()) {
                    break;
                }
                if (need_ack) {
                    sock->SendTo(peer, BuildEnetAckPacket(server_peer_id, outgoing_session_id, ch,
                                                          rseq, recv_sent_time, MonotonicMs16()));
                }
                off += cmd_len;
            }
        }

        if (connected && !stop_requested_.load(std::memory_order_acquire)) {
            const double timeout_s = keepalive_timeout_s_.load(std::memory_order_acquire);
            const double last_rx = last_peer_rx_s_.load(std::memory_order_acquire);
            if (!suspended_.load(std::memory_order_acquire) &&
                timeout_s > 0.0 && last_rx > 0.0 && (now - last_rx) >= timeout_s) {
                const std::string err = "Connection to host PC lost.";
                log::Warn("artemis", "[ENet control] {} (no packets from host for {:.1f} s)", err, now - last_rx);
                connection_lost_.store(true, std::memory_order_release);
                SetStatus(StreamState::Failed, "Connection lost", err);
                stop_requested_.store(true, std::memory_order_release);
                video_queue_cv_.notify_all();
                break;
            }
            // Retransmit unacked reliable commands after 100ms; never drop queued reliable seqs.
            std::size_t ch0_pending = 0;
            for (PendingReliable& p : pending) {
                if (p.channel == 0) {
                    ++ch0_pending;
                }
                if (now - p.last_sent >= 0.10) {
                    sock->SendTo(peer, p.packet);
                    p.last_sent = now;
                }
            }

            if (now - last_periodic_ping >= 0.10) {
                send_control(0x0200u, {}, 0); // IDX_PERIODIC_PING
                last_periodic_ping = now;
            }
            if (now - last_enet_ping >= 0.50) {
                const std::uint16_t seq = next_sys_reliable_seq++;
                const auto ep = BuildEnetPingPacket(server_peer_id, outgoing_session_id, seq, MonotonicMs16());
                sock->SendTo(peer, ep);
                last_enet_ping = now;
            }
            if (idr_requested_.exchange(false, std::memory_order_acq_rel)) {
                const std::array<std::uint8_t, 2> idr_payload = {0x00, 0x00};
                send_control(0x0302u, idr_payload, 1); // CTRL_CHANNEL_URGENT
            }
            if (bitrate_update_pending_.exchange(false, std::memory_order_acq_rel) &&
                is_emuden_host_.load(std::memory_order_acquire)) {
                const std::uint32_t kbps =
                    static_cast<std::uint32_t>(std::max(0, bitrate_override_kbps_.load(std::memory_order_acquire)));
                std::array<std::uint8_t, 4> br_payload = {
                    static_cast<std::uint8_t>(kbps & 0xFFu),
                    static_cast<std::uint8_t>((kbps >> 8) & 0xFFu),
                    static_cast<std::uint8_t>((kbps >> 16) & 0xFFu),
                    static_cast<std::uint8_t>((kbps >> 24) & 0xFFu),
                };
                send_control(0x0E01u, br_payload, 1); // EMUDEN_SET_BITRATE
            }
            if (cursor_vis_update_pending_.exchange(false, std::memory_order_acq_rel) &&
                is_emuden_host_.load(std::memory_order_acquire)) {
                const std::array<std::uint8_t, 1> vis_payload = {
                    remote_cursor_visible_.load(std::memory_order_acquire) ? std::uint8_t{1}
                                                                           : std::uint8_t{0}};
                send_control(0x0E03u, vis_payload, 1); // EMUDEN_SET_CURSOR_VISIBLE
            }
            if (!alt_f4_held && alt_f4_requested_.exchange(false, std::memory_order_acq_rel)) {
                constexpr std::uint16_t kVkLMenu = 0xA4u;
                constexpr std::uint16_t kVkF4 = 0x73u;
                constexpr std::uint8_t kModAlt = 0x04u;
                send_control(0x0206u, EncodeKeyboardPacket(kVkLMenu, true, kModAlt), 0);
                send_control(0x0206u, EncodeKeyboardPacket(kVkF4, true, kModAlt), 0);
                alt_f4_held = true;
                alt_f4_release_at = now + 0.05;
            } else if (alt_f4_held && now >= alt_f4_release_at) {
                constexpr std::uint16_t kVkLMenu = 0xA4u;
                constexpr std::uint16_t kVkF4 = 0x73u;
                constexpr std::uint8_t kModAlt = 0x04u;
                send_control(0x0206u, EncodeKeyboardPacket(kVkF4, false, kModAlt), 0);
                send_control(0x0206u, EncodeKeyboardPacket(kVkLMenu, false, 0), 0);
                alt_f4_held = false;
            }

            std::deque<std::vector<std::uint8_t>> to_send;
            {
                std::lock_guard lock(input_mu_);
                if (ch0_pending < 48) {
                    to_send.swap(input_queue_);
                } else {
                    while (input_queue_.size() > 16) {
                        input_queue_.pop_front();
                    }
                }
            }
            for (const auto& payload : to_send) {
                send_control(0x0206u, payload, 0);
            }
        }

        if (!had_activity) {
            pal::SleepMs(2);
        }
    }

    if (connected) {
        if (alt_f4_held) {
            constexpr std::uint16_t kVkLMenu = 0xA4u;
            constexpr std::uint16_t kVkF4 = 0x73u;
            constexpr std::uint8_t kModAlt = 0x04u;
            send_control(0x0206u, EncodeKeyboardPacket(kVkF4, false, kModAlt), 0);
            send_control(0x0206u, EncodeKeyboardPacket(kVkLMenu, false, 0), 0);
        }
        const auto disc = BuildEnetDisconnectPacket(
            server_peer_id, outgoing_session_id, next_sys_reliable_seq++, MonotonicMs16());
        sock->SendTo(peer, disc);
    }
}

void StreamSession::VideoLoop(std::string host_address,
                              std::uint16_t video_port,
                              std::string ping_payload,
                              ResolvedStreamProfile profile,
                              std::unique_ptr<pal::net::UdpSocket> prebound_sock,
                              bool bridged_udp_punch,
                              std::string punch_target_ip,
                              std::uint16_t punch_target_port) {
    const auto dst = pal::net::Address::Parse(host_address);
    if (!dst) {
        const std::string err = "[Video] Invalid video host IP: " + host_address;
        SetStatus(StreamState::Failed, err, err);
        stop_requested_.store(true, std::memory_order_release);
        video_queue_cv_.notify_all();
        return;
    }
    pal::net::Address peer{dst->ip, video_port};
    bool peer_ready = !bridged_udp_punch;
    std::optional<pal::net::Address> sibling_punch_dst;
    if (bridged_udp_punch && !punch_target_ip.empty()) {
        if (auto p = pal::net::Address::Parse(punch_target_ip)) {
            sibling_punch_dst = pal::net::Address{p->ip, punch_target_port != 0 ? punch_target_port : video_port};
        }
    }
    std::unique_ptr<pal::net::UdpSocket> sock = std::move(prebound_sock);
    if (!sock) {
        auto sock_res = pal::net::OpenUdp(0, false);
        if (!sock_res) {
            const std::string err = "[Video] Could not open video UDP socket: " + sock_res.error();
            SetStatus(StreamState::Failed, err, err);
            stop_requested_.store(true, std::memory_order_release);
            video_queue_cv_.notify_all();
            return;
        }
        sock = sock_res.take();
        sock->SetReceiveBufferSize(4 * 1024 * 1024);
    }

    ApolloVideoDepacketizer depacketizer(profile.codec, 2);
    AdaptiveBitrateController abr(profile, true);
    std::uint32_t ping_seq = 1;
    const std::span<const std::uint8_t> punch_bytes(
        reinterpret_cast<const std::uint8_t*>(kEmudenUdpPunchMagic.data()), kEmudenUdpPunchMagic.size());
    const double video_start = pal::NowSeconds();
    double last_punch_sent = video_start - 1.0;
    if (peer_ready) {
        sock->SendTo(peer, BuildSsPingPacket(ping_payload, ping_seq++));
    } else if (sibling_punch_dst) {
        sock->SendTo(*sibling_punch_dst, punch_bytes);
        last_punch_sent = video_start;
    }
    double last_ping = video_start;
    double last_abr = video_start;
    double last_idr_req = 0.0;
    double last_warn_log = 0.0;
    bool saw_video_packet = false;
    bool video_was_suspended = false;

    while (!stop_requested_.load(std::memory_order_acquire)) {
        const double now = pal::NowSeconds();
        if (!peer_ready && sibling_punch_dst && now - last_punch_sent >= 0.10) {
            sock->SendTo(*sibling_punch_dst, punch_bytes);
            last_punch_sent = now;
        }
        if (peer_ready && now - last_ping >= 0.50) {
            sock->SendTo(peer, BuildSsPingPacket(ping_payload, ping_seq++));
            last_ping = now;
        }

        if (decoder_recovery_requested_.exchange(false, std::memory_order_acq_rel)) {
            depacketizer.RequestRecovery();
        }
        const bool video_suspended = suspended_.load(std::memory_order_acquire);
        if (video_suspended && !video_was_suspended) {
            video_was_suspended = true;
            depacketizer.RequestRecovery();
            std::lock_guard q_lock(video_queue_mu_);
            video_frame_queue_.clear();
        } else if (!video_suspended && video_was_suspended) {
            video_was_suspended = false;
            depacketizer.RequestRecovery();
            RequestIdrFrame();
            last_idr_req = now;
        }

        bool got_packet = false;
        while (auto dg = sock->Receive()) {
            got_packet = true;
            if (bridged_udp_punch && dg->from.ip != 0 && dg->from.port != 0 &&
                (!peer_ready || (IsUdpPunchPacket(dg->data) && dg->from != peer))) {
                peer = dg->from;
                peer_ready = true;
                log::Info("artemis", "[Video] [NAT punch] Learned direct peer {}", peer.ToString());
                sock->SendTo(peer, BuildSsPingPacket(ping_payload, ping_seq++));
                last_ping = now;
            }
            if (IsUdpPunchPacket(dg->data)) {
                continue;
            }
            saw_video_packet = true;
            last_peer_rx_s_.store(now, std::memory_order_release);
            if (video_suspended) {
                continue;
            }
            const bool was_waiting = depacketizer.WaitingForIdr();
            bool needs_idr = false;
            auto frames = depacketizer.PushDatagram(dg->data, needs_idr);
            if (!was_waiting && depacketizer.WaitingForIdr() && now - last_warn_log >= 2.0) {
                log::Warn("artemis", "[Video] Packet/frame loss detected; waiting for IDR recovery");
                last_warn_log = now;
            }
            if ((needs_idr || depacketizer.WaitingForIdr()) && now - last_idr_req >= 0.25) {
                RequestIdrFrame();
                last_idr_req = now;
            }
            for (DepacketizedFrame& df : frames) {
                bool overflow_recovery = false;
                {
                    std::lock_guard q_lock(video_queue_mu_);
                    if (video_frame_queue_.size() >= 16) {
                        video_frame_queue_.clear();
                        if (!df.is_idr) {
                            overflow_recovery = true;
                        }
                    }
                    if (!overflow_recovery) {
                        video_frame_queue_.push_back(std::move(df));
                    }
                }
                if (overflow_recovery) {
                    depacketizer.RequestRecovery();
                    if (now - last_idr_req >= 0.25) {
                        RequestIdrFrame();
                        last_idr_req = now;
                    }
                } else {
                    video_queue_cv_.notify_one();
                }
            }
        }

        if (!video_suspended && saw_video_packet && depacketizer.WaitingForIdr() && now - last_idr_req >= 0.25) {
            RequestIdrFrame();
            last_idr_req = now;
        }

        if (now - last_abr >= 0.50) {
            const auto dstats = depacketizer.Stats();
            StreamTelemetry tel;
            tel.timestamp_s = now;
            {
                std::lock_guard lock(state_mu_);
                tel.rtt_ms = stats_.rtt_ms;
                tel.decode_ms = stats_.decode_ms;
                stats_.frames_dropped = dstats.frames_dropped;
                stats_.packets_recovered_fec = dstats.packets_recovered_fec;
                const std::uint64_t total_f = dstats.frames_completed + dstats.frames_dropped;
                stats_.packet_loss_pct =
                    total_f > 0 ? (100.0 * static_cast<double>(dstats.frames_dropped) / static_cast<double>(total_f))
                                : 0.0;
            }
            const auto dec = abr.Update(tel);
            if (dec.request_idr && now - last_idr_req >= 0.25) {
                RequestIdrFrame();
                last_idr_req = now;
            }
            last_abr = now;
        }

        if (!got_packet) {
            sock->WaitReadable(2);
        }
    }
    video_queue_cv_.notify_all();
}

void DecoderStallWatchdog::Reset(double now_s) {
    submitted_since_output_ = 0;
    consecutive_recoveries_ = 0;
    last_output_s_ = now_s;
    last_recovery_s_ = -1.0;
}

void DecoderStallWatchdog::OnFrameSubmitted(double now_s) {
    if (last_output_s_ < 0.0) {
        last_output_s_ = now_s;
    }
    ++submitted_since_output_;
}

void DecoderStallWatchdog::OnFrameDecoded(double now_s) {
    submitted_since_output_ = 0;
    consecutive_recoveries_ = 0;
    last_output_s_ = now_s;
    last_recovery_s_ = -1.0;
}

DecoderRecoveryAction DecoderStallWatchdog::CheckStall(double now_s) {
    if (submitted_since_output_ < 20 || last_output_s_ < 0.0) {
        return DecoderRecoveryAction::None;
    }
    if ((now_s - last_output_s_) < 1.0) {
        return DecoderRecoveryAction::None;
    }
    if (last_recovery_s_ >= 0.0 && (now_s - last_recovery_s_) < 1.5) {
        return DecoderRecoveryAction::None;
    }
    last_recovery_s_ = now_s;
    submitted_since_output_ = 0;
    ++consecutive_recoveries_;
    if (consecutive_recoveries_ >= 3) {
        consecutive_recoveries_ = 0;
        return DecoderRecoveryAction::RecreateDecoderAndRequestIdr;
    }
    return DecoderRecoveryAction::FlushAndRequestIdr;
}

void StreamSession::VideoDecodeLoop(ResolvedStreamProfile profile) {
    std::unique_ptr<pal::media::VideoDecoder> hw_decoder;
    std::unique_ptr<DenWaveDecoder> denwave_decoder;
    std::string backend_name;
    pal::media::VideoCodec media_codec = pal::media::VideoCodec::H264;

    if (profile.codec == Codec::DenWave) {
        denwave_decoder = std::make_unique<DenWaveDecoder>();
        if (!denwave_decoder->Init(profile.width, profile.height)) {
            const std::string err = "[Video] DenWave decoder init failed.";
            SetStatus(StreamState::Failed, err, err);
            stop_requested_.store(true, std::memory_order_release);
            video_queue_cv_.notify_all();
            return;
        }
        backend_name = "DenWave 4:4:4";
    } else {
        media_codec =
            profile.codec == Codec::Av1   ? pal::media::VideoCodec::Av1
            : profile.codec == Codec::Hevc ? pal::media::VideoCodec::Hevc
                                           : pal::media::VideoCodec::H264;
        std::string dec_err;
        hw_decoder =
            pal::media::VideoDecoder::Create(media_codec, profile.width, profile.height, profile.fps, &dec_err);
        if (!hw_decoder) {
            const std::string err = "[Video] Video decoder init failed: " + dec_err;
            SetStatus(StreamState::Failed, err, err);
            stop_requested_.store(true, std::memory_order_release);
            video_queue_cv_.notify_all();
            return;
        }
        backend_name = hw_decoder->BackendName();
    }
    {
        std::lock_guard lock(state_mu_);
        stats_.decoder_backend = backend_name;
    }

    const double decode_start = pal::NowSeconds();
    double fps_window_start = decode_start;
    std::uint64_t fps_window_frames = 0;
    bool logged_first_frame = false;
    bool decoded_any_frame = false;
    bool need_flush_before_idr = false;
    bool decoder_awaiting_idr = false;
    int in_flight = 0;
    int empty_pops = 0;
    double last_decoded_s = -1.0;
    double last_awaiting_idr_req_s = -1.0;
    std::uint16_t last_host_latency_tenth_ms = 0;
    std::deque<std::pair<std::uint64_t, double>> submit_times;
    pal::media::DecodedVideoFrame decoded;
    DecoderStallWatchdog stall_watchdog;
    stall_watchdog.Reset(decode_start);

    auto run_stall_check = [&](double now) -> bool {
        if (!hw_decoder) {
            return true;
        }
        const DecoderRecoveryAction act = stall_watchdog.CheckStall(now);
        if (act == DecoderRecoveryAction::FlushAndRequestIdr) {
            log::Warn("artemis",
                      "[Video] Hardware decoder stalled with 0 output frames; flushing and requesting IDR.");
            hw_decoder->Flush();
            in_flight = 0;
            empty_pops = 0;
            last_decoded_s = -1.0;
            submit_times.clear();
            decoder_awaiting_idr = true;
            need_flush_before_idr = false;
            last_awaiting_idr_req_s = now;
            RequestIdrFrame();
        } else if (act == DecoderRecoveryAction::RecreateDecoderAndRequestIdr) {
            log::Warn("artemis",
                      "[Video] Hardware decoder remained stalled after flush; recreating decoder and requesting IDR.");
            hw_decoder.reset();
            std::string rec_err;
            hw_decoder =
                pal::media::VideoDecoder::Create(media_codec, profile.width, profile.height, profile.fps, &rec_err);
            if (!hw_decoder) {
                log::Error("artemis", "[Video] Decoder recreation failed: {}", rec_err);
                const std::string err = "[Video] Video decoder recreate failed: " + rec_err;
                SetStatus(StreamState::Failed, err, err);
                stop_requested_.store(true, std::memory_order_release);
                video_queue_cv_.notify_all();
                return false;
            }
            backend_name = hw_decoder->BackendName();
            {
                std::lock_guard lock(state_mu_);
                stats_.decoder_backend = backend_name;
            }
            in_flight = 0;
            empty_pops = 0;
            last_decoded_s = -1.0;
            submit_times.clear();
            decoder_awaiting_idr = true;
            need_flush_before_idr = false;
            last_awaiting_idr_req_s = now;
            RequestIdrFrame();
        }
        return true;
    };

    auto consume_submit_time = [&](std::uint64_t pts_us, double now) -> double {
        while (!submit_times.empty()) {
            const auto [p, ts] = submit_times.front();
            submit_times.pop_front();
            if (p == pts_us) {
                return std::clamp((now - ts) * 1000.0, 0.0, 200.0);
            }
            if (p > pts_us) {
                submit_times.push_front({p, ts});
                break;
            }
        }
        return -1.0;
    };

    auto publish_decoded = [&](double now, double decode_ms, std::uint16_t host_latency_tenth_ms) {
        decoded_any_frame = true;
        stall_watchdog.OnFrameDecoded(now);
        if (!logged_first_frame) {
            logged_first_frame = true;
            log::Info("artemis", "[Video] First frame decoded in {:.1f} ms ({}x{}, backend={})",
                      (now - decode_start) * 1000.0, decoded.width, decoded.height, backend_name);
        }
        {
            std::lock_guard f_lock(frame_mu_);
            std::swap(latest_frame_, decoded);
            latest_frame_ready_ = true;
            ++latest_frame_seq_;
        }
        double measured_ft_ms = 0.0;
        if (last_decoded_s >= 0.0) {
            const double dt_ms = (now - last_decoded_s) * 1000.0;
            if (dt_ms > 0.0 && dt_ms < 500.0) {
                measured_ft_ms = dt_ms;
            }
        }
        last_decoded_s = now;
        ++fps_window_frames;
        const double elapsed = now - fps_window_start;
        std::lock_guard lock(state_mu_);
        ++stats_.frames_decoded;
        if (decode_ms >= 0.0) {
            stats_.decode_ms = stats_.decode_ms <= 0.0
                                   ? decode_ms
                                   : (stats_.decode_ms * 0.85 + decode_ms * 0.15);
        }
        if (measured_ft_ms > 0.0) {
            if (stats_.frame_time_ms <= 0.0) {
                stats_.frame_time_ms = measured_ft_ms;
            } else if (measured_ft_ms < stats_.frame_time_ms) {
                stats_.frame_time_ms = stats_.frame_time_ms * 0.70 + measured_ft_ms * 0.30;
            } else {
                stats_.frame_time_ms = stats_.frame_time_ms * 0.75 + measured_ft_ms * 0.25;
            }
        }
        if (stats_.decoder_backend.empty()) {
            stats_.decoder_backend = backend_name;
        }
        stats_.net_to_glass_ms = stats_.rtt_ms * 0.5 + (host_latency_tenth_ms * 0.1) + stats_.decode_ms;
        if (elapsed >= 0.5) {
            stats_.presented_fps = static_cast<double>(fps_window_frames) / elapsed;
            fps_window_start = now;
            fps_window_frames = 0;
        }
    };

    while (!stop_requested_.load(std::memory_order_acquire)) {
        DepacketizedFrame df;
        bool have_input = false;
        {
            std::unique_lock q_lock(video_queue_mu_);
            if (video_frame_queue_.empty() && hw_decoder && in_flight > 0 &&
                !suspended_.load(std::memory_order_acquire)) {
                // Keep popping async hardware outputs while waiting for the next network frame.
            } else {
                video_queue_cv_.wait(q_lock, [&] {
                    return stop_requested_.load(std::memory_order_acquire) || !video_frame_queue_.empty();
                });
            }
            if (stop_requested_.load(std::memory_order_acquire)) {
                break;
            }
            if (!video_frame_queue_.empty()) {
                df = std::move(video_frame_queue_.front());
                video_frame_queue_.pop_front();
                have_input = true;
            }
        }

        if (!have_input) {
            if (suspended_.load(std::memory_order_acquire)) {
                in_flight = 0;
                empty_pops = 0;
                last_decoded_s = -1.0;
                submit_times.clear();
                stall_watchdog.Reset(pal::NowSeconds());
                continue;
            }
            if (hw_decoder && hw_decoder->TryPopDecodedFrame(decoded, 2000)) {
                in_flight = std::max(0, in_flight - 1);
                empty_pops = 0;
                const double now = pal::NowSeconds();
                publish_decoded(now, consume_submit_time(decoded.pts_us, now), last_host_latency_tenth_ms);
            } else {
                if (!run_stall_check(pal::NowSeconds())) {
                    break;
                }
                if (++empty_pops >= 25) {
                    in_flight = 0;
                    empty_pops = 0;
                }
            }
            continue;
        }

        if (suspended_.load(std::memory_order_acquire)) {
            in_flight = 0;
            empty_pops = 0;
            last_decoded_s = -1.0;
            submit_times.clear();
            stall_watchdog.Reset(pal::NowSeconds());
            continue;
        }
        if (resume_idr_pending_.exchange(false, std::memory_order_acq_rel)) {
            decoder_awaiting_idr = true;
            need_flush_before_idr = true;
            last_awaiting_idr_req_s = pal::NowSeconds();
            stall_watchdog.Reset(last_awaiting_idr_req_s);
            RequestIdrFrame();
        }
        if (decoder_awaiting_idr && !df.is_idr) {
            const double wait_now = pal::NowSeconds();
            if (last_awaiting_idr_req_s < 0.0 || (wait_now - last_awaiting_idr_req_s) >= 1.5) {
                last_awaiting_idr_req_s = wait_now;
                RequestIdrFrame();
            }
            continue;
        }
        if (df.is_idr && need_flush_before_idr && decoded_any_frame) {
            if (denwave_decoder) {
                denwave_decoder->Reset();
            } else if (hw_decoder) {
                hw_decoder->Flush();
            }
            in_flight = 0;
            empty_pops = 0;
            last_decoded_s = -1.0;
            submit_times.clear();
            need_flush_before_idr = false;
        }

        const double t0 = pal::NowSeconds();
        bool input_accepted = false;
        bool got = false;
        if (denwave_decoder) {
            int dw = 0, dh = 0;
            bool kf = false;
            got = denwave_decoder->DecodeFrame(df.bitstream, dw, dh, decoded.rgba_plane, &kf);
            input_accepted = got;
            if (got) {
                decoded.width = dw;
                decoded.height = dh;
                decoded.format = pal::media::VideoPixelFormat::Rgba8;
                decoded.pts_us = df.timestamp_us;
                decoded.y_plane.clear();
                decoded.uv_plane.clear();
                decoded.u_plane.clear();
                decoded.v_plane.clear();
                decoded.hw = {};
            }
        } else {
            got = hw_decoder->DecodeFrame(df.bitstream, df.timestamp_us, df.is_idr, decoded, &input_accepted);
            if (input_accepted) {
                ++in_flight;
                stall_watchdog.OnFrameSubmitted(t0);
                last_host_latency_tenth_ms = df.host_latency_tenth_ms;
                if (submit_times.size() >= 16) {
                    submit_times.pop_front();
                }
                submit_times.emplace_back(df.timestamp_us, t0);
            }
        }
        if (!input_accepted) {
            log::Warn("artemis", "[Video] Decoder did not accept frame {} ({} bytes); requesting IDR recovery",
                      df.frame_index, df.bitstream.size());
            decoder_awaiting_idr = true;
            need_flush_before_idr = true;
            last_awaiting_idr_req_s = pal::NowSeconds();
            decoder_recovery_requested_.store(true, std::memory_order_release);
            RequestIdrFrame();
            continue;
        }
        if (df.is_idr) {
            decoder_awaiting_idr = false;
            last_awaiting_idr_req_s = -1.0;
        }
        if (got) {
            const double now = pal::NowSeconds();
            double dec_ms = (now - t0) * 1000.0;
            if (hw_decoder) {
                in_flight = std::max(0, in_flight - 1);
                empty_pops = 0;
                const double tracked = consume_submit_time(decoded.pts_us, now);
                if (tracked >= 0.0) {
                    dec_ms = tracked;
                }
            }
            publish_decoded(now, dec_ms, df.host_latency_tenth_ms);
        } else if (!run_stall_check(pal::NowSeconds())) {
            break;
        }
    }
}

void StreamSession::AudioLoop(std::string host_address,
                              std::uint16_t audio_port,
                              std::string ping_payload,
                              int channels,
                              std::unique_ptr<pal::net::UdpSocket> prebound_sock,
                              bool bridged_udp_punch,
                              std::string punch_target_ip,
                              std::uint16_t punch_target_port) {
    const auto dst = pal::net::Address::Parse(host_address);
    if (!dst) {
        return;
    }
    pal::net::Address peer{dst->ip, audio_port};
    bool peer_ready = !bridged_udp_punch;
    std::optional<pal::net::Address> sibling_punch_dst;
    if (bridged_udp_punch && !punch_target_ip.empty()) {
        if (auto p = pal::net::Address::Parse(punch_target_ip)) {
            sibling_punch_dst = pal::net::Address{p->ip, punch_target_port != 0 ? punch_target_port : audio_port};
        }
    }
    std::unique_ptr<pal::net::UdpSocket> sock = std::move(prebound_sock);
    if (!sock) {
        auto sock_res = pal::net::OpenUdp(0, false);
        if (!sock_res) {
            return;
        }
        sock = sock_res.take();
        sock->SetReceiveBufferSize(512 * 1024);
    }

    const int eff_ch = std::clamp(channels, 1, 2);
    auto decoder = pal::media::OpusAudioDecoder::Create(48000, eff_ch);

    SDL_AudioStream* audio_stream = nullptr;
    bool sdl_audio_started = false;
    if (decoder && SDL_InitSubSystem(SDL_INIT_AUDIO)) {
        sdl_audio_started = true;
        SDL_AudioSpec spec{};
        spec.format = SDL_AUDIO_S16;
        spec.channels = eff_ch;
        spec.freq = 48000;
        audio_stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, nullptr, nullptr);
        if (audio_stream) {
            SDL_ResumeAudioStreamDevice(audio_stream);
        }
    }

    std::uint32_t ping_seq = 1;
    const std::span<const std::uint8_t> punch_bytes(
        reinterpret_cast<const std::uint8_t*>(kEmudenUdpPunchMagic.data()), kEmudenUdpPunchMagic.size());
    double last_ping = pal::NowSeconds();
    double last_punch_sent = last_ping - 1.0;
    if (peer_ready) {
        sock->SendTo(peer, BuildSsPingPacket(ping_payload, ping_seq++));
    } else if (sibling_punch_dst) {
        sock->SendTo(*sibling_punch_dst, punch_bytes);
        last_punch_sent = last_ping;
    }

    std::vector<std::int16_t> pcm;
    bool audio_paused = false;
    while (!stop_requested_.load(std::memory_order_acquire)) {
        const double now = pal::NowSeconds();
        const bool audio_suspended = suspended_.load(std::memory_order_acquire);
        if (audio_stream && audio_suspended != audio_paused) {
            audio_paused = audio_suspended;
            if (audio_suspended) {
                SDL_ClearAudioStream(audio_stream);
                SDL_PauseAudioStreamDevice(audio_stream);
            } else {
                SDL_ClearAudioStream(audio_stream);
                SDL_ResumeAudioStreamDevice(audio_stream);
            }
        }
        if (!peer_ready && sibling_punch_dst && now - last_punch_sent >= 0.10) {
            sock->SendTo(*sibling_punch_dst, punch_bytes);
            last_punch_sent = now;
        }
        if (peer_ready && now - last_ping >= 0.50) {
            sock->SendTo(peer, BuildSsPingPacket(ping_payload, ping_seq++));
            last_ping = now;
        }

        bool got = false;
        while (auto dg = sock->Receive()) {
            got = true;
            if (bridged_udp_punch && dg->from.ip != 0 && dg->from.port != 0 &&
                (!peer_ready || (IsUdpPunchPacket(dg->data) && dg->from != peer))) {
                peer = dg->from;
                peer_ready = true;
                log::Info("artemis", "[Audio] [NAT punch] Learned direct peer {}", peer.ToString());
                sock->SendTo(peer, BuildSsPingPacket(ping_payload, ping_seq++));
                last_ping = now;
            }
            if (IsUdpPunchPacket(dg->data)) {
                continue;
            }
            if (dg->data.size() <= 12) {
                continue;
            }
            const std::uint8_t pt = dg->data[1] & 0x7Fu;
            if (pt != 97u) { // Skip audio FEC (127)
                continue;
            }
            last_peer_rx_s_.store(now, std::memory_order_release);
            if (!audio_suspended && decoder && audio_stream) {
                const std::span<const std::uint8_t> opus(dg->data.data() + 12, dg->data.size() - 12);
                if (decoder->Decode(opus, pcm) && !pcm.empty()) {
                    const int queued = SDL_GetAudioStreamQueued(audio_stream);
                    const int max_bytes = 48000 * eff_ch * static_cast<int>(sizeof(std::int16_t)) / 12; // ~83ms
                    if (queued > max_bytes) {
                        SDL_ClearAudioStream(audio_stream);
                    }
                    SDL_PutAudioStreamData(audio_stream, pcm.data(),
                                           static_cast<int>(pcm.size() * sizeof(std::int16_t)));
                }
            }
        }
        if (!got) {
            pal::SleepMs(2);
        }
    }

    if (audio_stream) {
        SDL_DestroyAudioStream(audio_stream);
    }
    if (sdl_audio_started) {
        SDL_QuitSubSystem(SDL_INIT_AUDIO);
    }
}

} // namespace den::streaming
