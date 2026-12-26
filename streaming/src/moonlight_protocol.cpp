// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "den/streaming/moonlight_protocol.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <format>
#include <random>

#include "den/base/files.h"
#include "den/base/hash.h"
#include "den/base/json.h"
#include "den/platform/artemis_crypto.h"
#include "den/platform/net.h"
#include "den/platform/pal.h"
#include "den/streaming/reverse_bridge.h"

namespace den::streaming {

namespace {

constexpr std::uint16_t MDNS_PORT = 5353;
constexpr std::uint32_t MDNS_MULTICAST_IPV4 = 0xE00000FBu; // 224.0.0.251

void AppendBe16(std::vector<std::uint8_t>& out, std::uint16_t v) {
    out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xff));
    out.push_back(static_cast<std::uint8_t>(v & 0xff));
}

void AppendBe32(std::vector<std::uint8_t>& out, std::uint32_t v) {
    out.push_back(static_cast<std::uint8_t>((v >> 24) & 0xff));
    out.push_back(static_cast<std::uint8_t>((v >> 16) & 0xff));
    out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xff));
    out.push_back(static_cast<std::uint8_t>(v & 0xff));
}

void AppendLe16(std::vector<std::uint8_t>& out, std::uint16_t v) {
    out.push_back(static_cast<std::uint8_t>(v & 0xff));
    out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xff));
}

void AppendLe32(std::vector<std::uint8_t>& out, std::uint32_t v) {
    out.push_back(static_cast<std::uint8_t>(v & 0xff));
    out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xff));
    out.push_back(static_cast<std::uint8_t>((v >> 16) & 0xff));
    out.push_back(static_cast<std::uint8_t>((v >> 24) & 0xff));
}

std::uint16_t ReadBe16(std::span<const std::uint8_t> data, std::size_t offset) {
    return static_cast<std::uint16_t>((static_cast<std::uint16_t>(data[offset]) << 8) | data[offset + 1]);
}

std::uint16_t ReadLe16(std::span<const std::uint8_t> data, std::size_t offset) {
    return static_cast<std::uint16_t>(data[offset] | (static_cast<std::uint16_t>(data[offset + 1]) << 8));
}

void AppendDnsName(std::vector<std::uint8_t>& out, std::string_view name) {
    std::size_t pos = 0;
    while (pos < name.size()) {
        std::size_t dot = name.find('.', pos);
        if (dot == std::string_view::npos) {
            dot = name.size();
        }
        const std::size_t len = dot - pos;
        if (len > 0 && len < 64) {
            out.push_back(static_cast<std::uint8_t>(len));
            for (std::size_t i = pos; i < dot; ++i) {
                out.push_back(static_cast<std::uint8_t>(name[i]));
            }
        }
        pos = dot + 1;
    }
    out.push_back(0);
}

bool ReadDnsName(std::span<const std::uint8_t> pkt, std::size_t& offset, std::string& out) {
    out.clear();
    std::size_t cur = offset;
    bool jumped = false;
    int jumps = 0;
    while (cur < pkt.size()) {
        const std::uint8_t len = pkt[cur];
        if (len == 0) {
            if (!jumped) {
                offset = cur + 1;
            }
            return true;
        }
        if ((len & 0xC0) == 0xC0) {
            if (cur + 1 >= pkt.size() || ++jumps > 16) {
                return false;
            }
            const std::size_t ptr = (static_cast<std::size_t>(len & 0x3F) << 8) | pkt[cur + 1];
            if (!jumped) {
                offset = cur + 2;
                jumped = true;
            }
            cur = ptr;
            continue;
        }
        ++cur;
        if (cur + len > pkt.size()) {
            return false;
        }
        if (!out.empty()) {
            out += '.';
        }
        out.append(reinterpret_cast<const char*>(pkt.data() + cur), len);
        cur += len;
    }
    return false;
}

// Lightweight XML helpers for Moonlight / Sunshine / Apollo responses.
std::string XmlAttr(std::string_view xml, std::string_view tag, std::string_view attr) {
    const std::string open = "<" + std::string(tag);
    const std::size_t start = xml.find(open);
    if (start == std::string_view::npos) {
        return {};
    }
    const std::size_t end = xml.find('>', start);
    if (end == std::string_view::npos) {
        return {};
    }
    const std::string_view header = xml.substr(start, end - start);
    const std::string needle = std::string(attr) + "=\"";
    const std::size_t pos = header.find(needle);
    if (pos == std::string_view::npos) {
        return {};
    }
    const std::size_t val_start = pos + needle.size();
    const std::size_t val_end = header.find('"', val_start);
    if (val_end == std::string_view::npos) {
        return {};
    }
    return std::string(header.substr(val_start, val_end - val_start));
}

std::string XmlUnescape(std::string_view text) {
    if (text.find('&') == std::string_view::npos) {
        return std::string(text);
    }
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size();) {
        const std::string_view rest = text.substr(i);
        if (rest.starts_with("&amp;")) {
            out.push_back('&');
            i += 5;
        } else if (rest.starts_with("&apos;")) {
            out.push_back('\'');
            i += 6;
        } else if (rest.starts_with("&quot;")) {
            out.push_back('"');
            i += 6;
        } else if (rest.starts_with("&lt;")) {
            out.push_back('<');
            i += 4;
        } else if (rest.starts_with("&gt;")) {
            out.push_back('>');
            i += 4;
        } else {
            out.push_back(text[i]);
            ++i;
        }
    }
    return out;
}

std::string XmlTagText(std::string_view xml, std::string_view tag) {
    const std::string open = "<" + std::string(tag) + ">";
    const std::string close = "</" + std::string(tag) + ">";
    const std::size_t a = xml.find(open);
    if (a == std::string_view::npos) {
        return {};
    }
    const std::size_t content_start = a + open.size();
    const std::size_t b = xml.find(close, content_start);
    if (b == std::string_view::npos) {
        return {};
    }
    return XmlUnescape(Trim(xml.substr(content_start, b - content_start)));
}

int ParseInt(std::string_view text, int fallback = 0) {
    if (text.empty()) {
        return fallback;
    }
    const std::string copy(text);
    char* end = nullptr;
    const long long v = std::strtoll(copy.c_str(), &end, 10);
    return (end != copy.c_str()) ? static_cast<int>(static_cast<std::uint32_t>(v)) : fallback;
}

std::uint32_t ParseUint32(std::string_view text, std::uint32_t fallback = 0) {
    if (text.empty()) {
        return fallback;
    }
    const std::string copy(text);
    char* end = nullptr;
    const unsigned long v = std::strtoul(copy.c_str(), &end, 10);
    return (end != copy.c_str()) ? static_cast<std::uint32_t>(v) : fallback;
}

std::string HexLower(std::uint64_t value, int width) {
    return std::format("{:0{}x}", value, width);
}

std::string RandomUuidHex() {
    auto bytes = pal::artemis::RandomBytes(16);
    if (bytes && bytes->size() == 16) {
        return BytesToHex(*bytes);
    }
    std::random_device rd;
    std::uint64_t a = (static_cast<std::uint64_t>(rd()) << 32) | rd();
    std::uint64_t b = (static_cast<std::uint64_t>(rd()) << 32) | rd();
    return HexLower(a, 16) + HexLower(b, 16);
}

std::vector<std::uint8_t> Sha256Bytes(std::span<const std::uint8_t> data) {
    const std::string hex = Sha256Hex(data.data(), data.size());
    auto decoded = HexToBytes(hex);
    return decoded ? decoded.take() : std::vector<std::uint8_t>{};
}

// Compact FIPS 180-4 SHA-1 for legacy GeForce Experience hosts (appversion major < 7).
std::vector<std::uint8_t> Sha1Bytes(std::span<const std::uint8_t> data) {
    auto rol = [](std::uint32_t v, unsigned bits) { return (v << bits) | (v >> (32u - bits)); };
    std::uint32_t h0 = 0x67452301u;
    std::uint32_t h1 = 0xEFCDAB89u;
    std::uint32_t h2 = 0x98BADCFEu;
    std::uint32_t h3 = 0x10325476u;
    std::uint32_t h4 = 0xC3D2E1F0u;

    const std::uint64_t bit_len = static_cast<std::uint64_t>(data.size()) * 8u;
    std::vector<std::uint8_t> msg(data.begin(), data.end());
    msg.push_back(0x80u);
    while ((msg.size() % 64u) != 56u) {
        msg.push_back(0x00u);
    }
    for (int i = 7; i >= 0; --i) {
        msg.push_back(static_cast<std::uint8_t>((bit_len >> (i * 8)) & 0xffu));
    }

    for (std::size_t off = 0; off < msg.size(); off += 64) {
        std::uint32_t w[80];
        for (int i = 0; i < 16; ++i) {
            const std::size_t p = off + static_cast<std::size_t>(i) * 4;
            w[i] = (static_cast<std::uint32_t>(msg[p]) << 24) | (static_cast<std::uint32_t>(msg[p + 1]) << 16) |
                   (static_cast<std::uint32_t>(msg[p + 2]) << 8) | static_cast<std::uint32_t>(msg[p + 3]);
        }
        for (int i = 16; i < 80; ++i) {
            w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        }
        std::uint32_t a = h0, b = h1, c = h2, d = h3, e = h4;
        for (int i = 0; i < 80; ++i) {
            std::uint32_t f = 0, k = 0;
            if (i < 20) {
                f = (b & c) | ((~b) & d);
                k = 0x5A827999u;
            } else if (i < 40) {
                f = b ^ c ^ d;
                k = 0x6ED9EBA1u;
            } else if (i < 60) {
                f = (b & c) | (b & d) | (c & d);
                k = 0x8F1BBCDCu;
            } else {
                f = b ^ c ^ d;
                k = 0xCA62C1D6u;
            }
            const std::uint32_t temp = rol(a, 5) + f + e + k + w[i];
            e = d;
            d = c;
            c = rol(b, 30);
            b = a;
            a = temp;
        }
        h0 += a;
        h1 += b;
        h2 += c;
        h3 += d;
        h4 += e;
    }

    std::vector<std::uint8_t> out;
    out.reserve(20);
    for (const std::uint32_t h : {h0, h1, h2, h3, h4}) {
        AppendBe32(out, h);
    }
    return out;
}

std::vector<std::uint8_t> PairingHash(bool use_sha256, std::span<const std::uint8_t> data) {
    return use_sha256 ? Sha256Bytes(data) : Sha1Bytes(data);
}

int ParseMajorVersion(std::string_view app_version) {
    if (app_version.empty()) {
        return 7;
    }
    const std::size_t dot = app_version.find('.');
    const int major = ParseInt(dot == std::string_view::npos ? app_version : app_version.substr(0, dot), 7);
    return major > 0 ? major : 7;
}

PairingTransport ResolveTransport(const PairingTransport* custom) {
    PairingTransport t;
    if (custom && custom->http_get) {
        t.http_get = custom->http_get;
    } else {
        t.http_get = [](const std::string& url, int timeout_seconds) {
            return pal::artemis::PlainHttpGet(url, timeout_seconds);
        };
    }
    if (custom && custom->mtls_get) {
        t.mtls_get = custom->mtls_get;
    } else {
        t.mtls_get = [](const pal::artemis::MutualTlsRequest& req) {
            return pal::artemis::MutualTlsHttpGet(req);
        };
    }
    return t;
}

bool LooksLikeTimeout(std::string_view err) {
    const std::string lower = ToLower(err);
    return lower.find("timed out") != std::string::npos || lower.find("timeout") != std::string::npos ||
           lower.find("12002") != std::string::npos;
}

bool IsDesktopAppTitle(std::string_view title) {
    return ToLower(Trim(title)) == "desktop";
}

} // namespace

std::vector<std::uint8_t> BuildMdnsServiceQuery(std::string_view service_name, std::uint16_t transaction_id) {
    std::vector<std::uint8_t> pkt;
    pkt.reserve(64);
    AppendBe16(pkt, transaction_id);
    AppendBe16(pkt, 0x0000); // standard query
    AppendBe16(pkt, 1);      // QDCOUNT = 1
    AppendBe16(pkt, 0);      // ANCOUNT
    AppendBe16(pkt, 0);      // NSCOUNT
    AppendBe16(pkt, 0);      // ARCOUNT
    AppendDnsName(pkt, service_name);
    AppendBe16(pkt, 12);     // QTYPE = PTR
    AppendBe16(pkt, 0x8001); // QCLASS = IN with unicast-response bit
    return pkt;
}

std::vector<std::uint8_t> BuildMdnsNvStreamQuery(std::uint16_t transaction_id) {
    return BuildMdnsServiceQuery("_nvstream._tcp.local", transaction_id);
}

std::vector<DiscoveredHost> ParseMdnsNvStreamResponse(std::span<const std::uint8_t> packet) {
    if (packet.size() < 12) {
        return {};
    }
    const std::uint16_t qdcount = ReadBe16(packet, 4);
    const std::uint16_t ancount = ReadBe16(packet, 6);
    const std::uint16_t nscount = ReadBe16(packet, 8);
    const std::uint16_t arcount = ReadBe16(packet, 10);

    std::size_t off = 12;
    std::string name;
    for (std::uint16_t i = 0; i < qdcount; ++i) {
        if (!ReadDnsName(packet, off, name) || off + 4 > packet.size()) {
            return {};
        }
        off += 4;
    }

    struct SrvRecord {
        std::string instance;
        std::string target;
        std::uint16_t port = 47989;
    };
    struct TxtMeta {
        bool is_apollo = false;
        bool is_emuden_host = false;
        bool auto_pair_lan = false;
        std::uint16_t http_port = 0;
        std::uint16_t https_port = 0;
        std::uint16_t rom_port = 0;
    };
    std::vector<std::string> ptr_instances;
    std::vector<SrvRecord> srvs;
    std::map<std::string, std::string> a_records;
    std::map<std::string, TxtMeta> txt_meta;

    auto parse_txt_kv = [](TxtMeta& meta, std::string_view kv) {
        const std::string low = ToLower(Trim(kv));
        if (low.find("apollo") != std::string::npos || low.find("virtual_display") != std::string::npos) {
            meta.is_apollo = true;
        }
        if (low == "emuden_host=1" || low == "emuden_host=true") {
            meta.is_emuden_host = true;
            meta.is_apollo = true;
        } else if (low == "auto_pair_lan=1" || low == "auto_pair_lan=true") {
            meta.auto_pair_lan = true;
        } else if (low.starts_with("http_port=")) {
            const int p = ParseInt(low.substr(10), 0);
            if (p > 0 && p <= 65535) {
                meta.http_port = static_cast<std::uint16_t>(p);
            }
        } else if (low.starts_with("https_port=")) {
            const int p = ParseInt(low.substr(11), 0);
            if (p > 0 && p <= 65535) {
                meta.https_port = static_cast<std::uint16_t>(p);
            }
        } else if (low.starts_with("rom_port=")) {
            const int p = ParseInt(low.substr(9), 0);
            if (p > 0 && p <= 65535) {
                meta.rom_port = static_cast<std::uint16_t>(p);
            }
        }
    };

    const std::uint32_t total_rr = static_cast<std::uint32_t>(ancount) + nscount + arcount;
    for (std::uint32_t i = 0; i < total_rr && off < packet.size(); ++i) {
        if (!ReadDnsName(packet, off, name) || off + 10 > packet.size()) {
            break;
        }
        const std::uint16_t type = ReadBe16(packet, off);
        const std::uint16_t rdlen = ReadBe16(packet, off + 8);
        off += 10;
        if (off + rdlen > packet.size()) {
            break;
        }
        const std::size_t rdata_start = off;
        const std::string lower_name = ToLower(name);

        if (type == 12 &&
            (lower_name.find("_nvstream._tcp") != std::string::npos ||
             lower_name.find("_emuden-host._tcp") != std::string::npos)) {
            std::string ptr_target;
            std::size_t r = rdata_start;
            if (ReadDnsName(packet, r, ptr_target)) {
                ptr_instances.push_back(ptr_target);
            }
        } else if (type == 33 && rdlen >= 6) {
            SrvRecord srv;
            srv.instance = name;
            srv.port = ReadBe16(packet, rdata_start + 4);
            std::size_t r = rdata_start + 6;
            if (ReadDnsName(packet, r, srv.target)) {
                srvs.push_back(std::move(srv));
            }
        } else if (type == 1 && rdlen == 4) {
            const std::string ip = std::format("{}.{}.{}.{}", packet[rdata_start], packet[rdata_start + 1],
                                               packet[rdata_start + 2], packet[rdata_start + 3]);
            a_records[ToLower(name)] = ip;
        } else if (type == 16) {
            TxtMeta& meta = txt_meta[lower_name];
            if (lower_name.find("_emuden-host._tcp") != std::string::npos) {
                meta.is_emuden_host = true;
                meta.is_apollo = true;
            }
            std::size_t p = 0;
            bool parsed_len_prefixed = false;
            while (p < rdlen) {
                const std::uint8_t slen = packet[rdata_start + p];
                if (slen > 0 && p + 1 + slen <= rdlen) {
                    parsed_len_prefixed = true;
                    parse_txt_kv(meta, std::string_view(reinterpret_cast<const char*>(packet.data() + rdata_start + p + 1),
                                                        slen));
                    p += 1 + slen;
                } else {
                    break;
                }
            }
            if (!parsed_len_prefixed || p != rdlen) {
                parse_txt_kv(meta, std::string_view(reinterpret_cast<const char*>(packet.data() + rdata_start), rdlen));
            }
        }
        off = rdata_start + rdlen;
    }

    std::vector<DiscoveredHost> hosts;
    for (const SrvRecord& srv : srvs) {
        const auto a_it = a_records.find(ToLower(srv.target));
        if (a_it == a_records.end()) {
            continue;
        }
        DiscoveredHost host;
        host.address = a_it->second;
        const std::string low_inst = ToLower(srv.instance);
        const auto txt_it = txt_meta.find(low_inst);
        const TxtMeta meta = txt_it != txt_meta.end() ? txt_it->second : TxtMeta{};
        const bool is_emuden_svc = low_inst.find("._emuden-host._tcp") != std::string::npos;

        if (is_emuden_svc && meta.http_port != 0) {
            host.http_port = meta.http_port;
            host.rom_port = srv.port != 0 ? srv.port : meta.rom_port;
        } else {
            host.http_port = meta.http_port != 0 ? meta.http_port : (srv.port != 0 ? srv.port : 47989);
            host.rom_port = meta.rom_port;
        }
        host.https_port = meta.https_port != 0
                              ? meta.https_port
                              : static_cast<std::uint16_t>(host.http_port > 5 ? host.http_port - 5 : 47984);

        std::size_t suffix = low_inst.find("._nvstream._tcp");
        if (suffix == std::string::npos) {
            suffix = low_inst.find("._emuden-host._tcp");
        }
        host.name = suffix != std::string::npos ? srv.instance.substr(0, suffix) : srv.instance;
        host.is_apollo = meta.is_apollo || is_emuden_svc;
        host.is_emuden_host = meta.is_emuden_host || is_emuden_svc;
        host.auto_pair_lan = meta.auto_pair_lan;
        hosts.push_back(std::move(host));
    }

    // If only PTR + A arrived without SRV, still match by first A record if unique.
    if (hosts.empty() && !ptr_instances.empty() && a_records.size() == 1) {
        DiscoveredHost host;
        const std::string& inst = ptr_instances.front();
        const std::string low_inst = ToLower(inst);
        std::size_t suffix = low_inst.find("._nvstream._tcp");
        if (suffix == std::string::npos) {
            suffix = low_inst.find("._emuden-host._tcp");
            if (suffix != std::string::npos) {
                host.is_emuden_host = true;
                host.is_apollo = true;
            }
        }
        host.name = suffix != std::string::npos ? inst.substr(0, suffix) : inst;
        host.address = a_records.begin()->second;
        hosts.push_back(std::move(host));
    }
    return hosts;
}

std::optional<DiscoveredHost> ParseEmudenDiscoveryResponse(std::span<const std::uint8_t> packet,
                                                           std::uint32_t sender_ip) {
    constexpr std::string_view kPrefix = "EMUDEN_HOST_V1\n";
    if (packet.size() <= kPrefix.size()) {
        return std::nullopt;
    }
    const std::string_view text(reinterpret_cast<const char*>(packet.data()), packet.size());
    if (!text.starts_with(kPrefix)) {
        return std::nullopt;
    }
    const auto parsed = ParseJson(text.substr(kPrefix.size()));
    if (!parsed || parsed->kind != JsonValue::Kind::Object) {
        return std::nullopt;
    }

    auto bval = [&](std::string_view key, bool fb) {
        const JsonValue* v = parsed->Find(key);
        return (v && v->kind == JsonValue::Kind::Bool) ? v->boolean : fb;
    };
    auto u16val = [&](std::string_view key, std::uint16_t fb) -> std::uint16_t {
        const JsonValue* v = parsed->Find(key);
        if (!v || v->kind != JsonValue::Kind::Number) {
            return fb;
        }
        const int n = static_cast<int>(v->number);
        return (n > 0 && n <= 65535) ? static_cast<std::uint16_t>(n) : fb;
    };

    DiscoveredHost host;
    host.name = Trim(parsed->String("host_name"));
    host.unique_id = Trim(parsed->String("unique_id"));
    host.address = Trim(parsed->String("address"));
    if ((host.address.empty() || host.address == "127.0.0.1") && sender_ip != 0) {
        host.address = pal::net::Address{sender_ip, 0}.ToString();
    }
    if (host.address.empty()) {
        return std::nullopt;
    }
    if (host.name.empty()) {
        host.name = host.address;
    }
    host.http_port = u16val("http_port", 47989);
    host.https_port = u16val("https_port", static_cast<std::uint16_t>(host.http_port > 5 ? host.http_port - 5 : 47984));
    host.rom_port = u16val("rom_port", 0);
    host.is_emuden_host = bval("is_emuden_host", true);
    host.is_apollo = bval("is_apollo", true) || bval("virtual_display_ready", false);
    host.auto_pair_lan = bval("auto_pair_lan", false);
    return host;
}

std::vector<DiscoveredHost> DiscoverLanHosts(int timeout_ms) {
    auto sock = pal::net::OpenUdp(0, false);
    if (!sock) {
        return {};
    }
    const std::vector<std::uint8_t> nv_query = BuildMdnsNvStreamQuery(0x4152);
    const std::vector<std::uint8_t> den_query = BuildMdnsServiceQuery("_emuden-host._tcp.local", 0x4544);
    const std::string disc_magic = "EMUDEN_DISCOVER_V1";
    const std::vector<std::uint8_t> disc_probe(disc_magic.begin(), disc_magic.end());
    const std::vector<pal::net::Interface> ifaces = pal::net::LocalInterfaces();

    auto send_probe_burst = [&] {
        (*sock)->SendTo({MDNS_MULTICAST_IPV4, MDNS_PORT}, nv_query);
        (*sock)->SendTo({MDNS_MULTICAST_IPV4, MDNS_PORT}, den_query);
        (*sock)->SendTo({0xFFFFFFFFu, kEmudenDiscoveryPort}, disc_probe);
        for (const pal::net::Interface& iface : ifaces) {
            if (iface.broadcast != 0) {
                (*sock)->SendTo({iface.broadcast, MDNS_PORT}, nv_query);
                (*sock)->SendTo({iface.broadcast, MDNS_PORT}, den_query);
                (*sock)->SendTo({iface.broadcast, kEmudenDiscoveryPort}, disc_probe);
            }
        }
    };
    send_probe_burst();
    bool second_burst_sent = false;

    std::vector<DiscoveredHost> found;
    const double start = pal::NowSeconds();
    const double limit = std::clamp(timeout_ms, 100, 5000) / 1000.0;
    while (pal::NowSeconds() - start < limit) {
        if (!second_burst_sent && limit >= 0.5 && (pal::NowSeconds() - start) >= 0.30) {
            send_probe_burst();
            second_burst_sent = true;
        }
        while (auto dgram = (*sock)->Receive()) {
            std::vector<DiscoveredHost> parsed;
            if (auto direct = ParseEmudenDiscoveryResponse(dgram->data, dgram->from.ip)) {
                parsed.push_back(std::move(*direct));
            } else {
                parsed = ParseMdnsNvStreamResponse(dgram->data);
            }
            for (DiscoveredHost& host : parsed) {
                if (host.address.empty() && dgram->from.ip != 0) {
                    host.address = pal::net::Address{dgram->from.ip, 0}.ToString();
                }
                if (host.address.empty()) {
                    continue;
                }
                auto existing = std::find_if(found.begin(), found.end(), [&](const DiscoveredHost& h) {
                    return h.address == host.address && h.http_port == host.http_port;
                });
                if (existing != found.end()) {
                    if (host.is_emuden_host) {
                        existing->is_emuden_host = true;
                        existing->is_apollo = true;
                        if (host.rom_port != 0) {
                            existing->rom_port = host.rom_port;
                        }
                    }
                    if (host.is_apollo) {
                        existing->is_apollo = true;
                    }
                    if (host.auto_pair_lan) {
                        existing->auto_pair_lan = true;
                    }
                    if (!host.unique_id.empty() && existing->unique_id.empty()) {
                        existing->unique_id = host.unique_id;
                    }
                } else {
                    found.push_back(std::move(host));
                }
            }
        }
        pal::SleepMs(10);
    }

    for (DiscoveredHost& bh : ReverseHostBridge::Global().ListDiscoveredHosts()) {
        auto existing = std::find_if(found.begin(), found.end(), [&](const DiscoveredHost& h) {
            if (!bh.unique_id.empty() && !h.unique_id.empty() && h.unique_id == bh.unique_id) {
                return true;
            }
            return h.address == bh.address && h.http_port == bh.http_port;
        });
        if (existing != found.end()) {
            if (bh.is_emuden_host) {
                existing->is_emuden_host = true;
                existing->is_apollo = true;
                if (bh.rom_port != 0) {
                    existing->rom_port = bh.rom_port;
                }
            }
            if (bh.auto_pair_lan) {
                existing->auto_pair_lan = true;
            }
            if (!bh.unique_id.empty() && existing->unique_id.empty()) {
                existing->unique_id = bh.unique_id;
            }
        } else {
            found.push_back(std::move(bh));
        }
    }
    return found;
}

Result<ServerInfo> ParseServerInfoXml(std::string_view xml) {
    if (xml.find("<root") == std::string_view::npos) {
        return Status::Fail("Not a valid Moonlight/Apollo serverinfo XML response.");
    }
    ServerInfo info;
    info.status_code = ParseInt(XmlAttr(xml, "root", "status_code"), 0);
    if (info.status_code != 200) {
        const std::string msg = XmlAttr(xml, "root", "status_message");
        return Status::Fail(msg.empty() ? "Host rejected serverinfo request." : msg);
    }
    info.hostname = XmlTagText(xml, "hostname");
    info.unique_id = XmlTagText(xml, "uniqueid");
    info.mac = XmlTagText(xml, "mac");
    info.app_version = XmlTagText(xml, "appversion");
    info.gfe_version = XmlTagText(xml, "GfeVersion");
    info.https_port = static_cast<std::uint16_t>(std::clamp(ParseInt(XmlTagText(xml, "HttpsPort"), 47984), 1, 65535));
    info.codec_mode_support = ParseUint32(XmlTagText(xml, "ServerCodecModeSupport"), 0);
    info.current_game_id = ParseInt(XmlTagText(xml, "currentgame"), 0);
    info.paired = ParseInt(XmlTagText(xml, "PairStatus"), 0) == 1;

    // Moonlight ServerCodecModeSupport bits:
    // 0x0100 = HEVC, 0x0200 = HEVC 10-bit HDR, 0x10000 = AV1, 0x20000 = AV1 10-bit HDR.
    info.supports_hevc = (info.codec_mode_support & 0x0100u) != 0;
    info.supports_av1 = (info.codec_mode_support & 0x10000u) != 0;
    info.supports_hdr = (info.codec_mode_support & (0x0200u | 0x20000u)) != 0;

    // Apollo advertises virtual display support via <VirtualDisplayCapable>, <VirtualDisplayDriverReady>,
    // <VirtualDisplay>, <Permission>, or Apollo tag.
    auto xml_bool = [](std::string_view text) {
        const std::string low = ToLower(text);
        return low == "1" || low == "true";
    };
    const bool vd = xml_bool(XmlTagText(xml, "VirtualDisplay"));
    info.virtual_display_capable = xml_bool(XmlTagText(xml, "VirtualDisplayCapable"));
    info.virtual_display_driver_ready = xml_bool(XmlTagText(xml, "VirtualDisplayDriverReady"));
    const std::string perm = XmlTagText(xml, "Permission");
    const std::string lower_xml = ToLower(xml);
    info.supports_apollo_virtual_display =
        vd || info.virtual_display_capable || info.virtual_display_driver_ready || !perm.empty() ||
        lower_xml.find("apollo") != std::string::npos;
    info.is_emuden_host = xml_bool(XmlTagText(xml, "EmuDENHost"));
    const int rom_p = ParseInt(XmlTagText(xml, "EmuDENRomPort"), 0);
    info.rom_port = (rom_p > 0 && rom_p <= 65535) ? static_cast<std::uint16_t>(rom_p) : 0;
    info.gpu_name = XmlTagText(xml, "EmuDENGpu");
    info.optimal_summary = XmlTagText(xml, "EmuDENOptimalSummary");
    info.max_fps = std::clamp(ParseInt(XmlTagText(xml, "EmuDENMaxFps"), 120), 30, 240);
    info.auto_pair_lan = xml_bool(XmlTagText(xml, "EmuDENAutoPairLan"));
    info.host_version = XmlTagText(xml, "EmuDENVersion");
    info.protocol_version = ParseInt(XmlTagText(xml, "EmuDENProtocolVersion"), 0);
    if (info.is_emuden_host) {
        info.supports_apollo_virtual_display = info.supports_apollo_virtual_display || info.virtual_display_capable;
    }
    return info;
}

Result<std::vector<RemoteApp>> ParseAppListXml(std::string_view xml) {
    if (xml.find("<root") == std::string_view::npos) {
        return Status::Fail("Not a valid Moonlight/Apollo applist XML response.");
    }
    const int status = ParseInt(XmlAttr(xml, "root", "status_code"), 0);
    if (status != 200) {
        return Status::Fail("Host rejected applist request.");
    }
    std::vector<RemoteApp> apps;
    std::size_t pos = 0;
    while (true) {
        const std::size_t a = xml.find("<App>", pos);
        if (a == std::string_view::npos) {
            break;
        }
        const std::size_t b = xml.find("</App>", a);
        if (b == std::string_view::npos) {
            break;
        }
        const std::string_view block = xml.substr(a, b - a + 6);
        RemoteApp app;
        app.id = ParseInt(XmlTagText(block, "ID"), 0);
        app.title = XmlTagText(block, "AppTitle");
        app.hdr_supported = ParseInt(XmlTagText(block, "IsHdrSupported"), 0) == 1;
        app.is_steam = ParseInt(XmlTagText(block, "IsSteam"), 0) == 1;
        app.steam_appid = XmlTagText(block, "SteamAppId");
        app.has_cover = ParseInt(XmlTagText(block, "HasCover"), 0) == 1;
        if (app.id != 0 && !app.title.empty()) {
            apps.push_back(std::move(app));
        }
        pos = b + 6;
    }
    return apps;
}

Result<PairResponse> ParsePairResponseXml(std::string_view xml) {
    if (xml.find("<root") == std::string_view::npos) {
        return Status::Fail("Not a valid Moonlight/Apollo pair XML response.");
    }
    PairResponse resp;
    resp.status_code = ParseInt(XmlAttr(xml, "root", "status_code"), 0);
    resp.status_message = XmlAttr(xml, "root", "status_message");
    resp.paired = ParseInt(XmlTagText(xml, "paired"), 0) == 1;
    resp.plain_cert_hex = XmlTagText(xml, "plaincert");
    resp.challenge_response_hex = XmlTagText(xml, "challengeresponse");
    resp.server_secret_hex = XmlTagText(xml, "pairingsecret");
    return resp;
}

Result<LaunchResponse> ParseLaunchResponseXml(std::string_view xml) {
    if (xml.find("<root") == std::string_view::npos) {
        return Status::Fail("Not a valid Moonlight/Apollo launch XML response.");
    }
    LaunchResponse resp;
    resp.status_code = ParseInt(XmlAttr(xml, "root", "status_code"), 0);
    resp.status_message = XmlAttr(xml, "root", "status_message");
    resp.game_session = ParseInt(XmlTagText(xml, "gamesession"), 0) == 1 ||
                        ParseInt(XmlTagText(xml, "resume"), 0) == 1;
    resp.rtsp_session_url = XmlTagText(xml, "sessionUrl0");
    if (resp.status_code != 200) {
        return Status::Fail(resp.status_message.empty()
                                ? std::format("Host failed to launch session (status {}).", resp.status_code)
                                : std::format("{} (status {})", resp.status_message, resp.status_code));
    }
    return resp;
}

std::string GeneratePairingPin() {
    std::random_device rd;
    std::uniform_int_distribution<int> dist(0, 9999);
    return std::format("{:04d}", dist(rd));
}

std::string BytesToHex(std::span<const std::uint8_t> bytes) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (const std::uint8_t b : bytes) {
        out.push_back(kHex[(b >> 4) & 0x0fu]);
        out.push_back(kHex[b & 0x0fu]);
    }
    return out;
}

Result<std::vector<std::uint8_t>> HexToBytes(std::string_view hex) {
    std::string cleaned;
    cleaned.reserve(hex.size());
    for (const char c : hex) {
        if (c != ' ' && c != '\t' && c != '\r' && c != '\n') {
            cleaned.push_back(c);
        }
    }
    if ((cleaned.size() % 2) != 0) {
        return Status::Fail("Hex string has odd length.");
    }
    auto nibble = [](char c) -> int {
        if (c >= '0' && c <= '9') {
            return c - '0';
        }
        if (c >= 'a' && c <= 'f') {
            return c - 'a' + 10;
        }
        if (c >= 'A' && c <= 'F') {
            return c - 'A' + 10;
        }
        return -1;
    };
    std::vector<std::uint8_t> out;
    out.reserve(cleaned.size() / 2);
    for (std::size_t i = 0; i < cleaned.size(); i += 2) {
        const int hi = nibble(cleaned[i]);
        const int lo = nibble(cleaned[i + 1]);
        if (hi < 0 || lo < 0) {
            return Status::Fail("Hex string contains non-hexadecimal character.");
        }
        out.push_back(static_cast<std::uint8_t>((hi << 4) | lo));
    }
    return out;
}

ClientIdentity GenerateClientIdentity(std::string_view device_seed) {
    ClientIdentity id;
    if (auto generated = pal::artemis::GenerateClientCertAndKey("NVIDIA GameStream Client")) {
        id.cert_pem = std::move(generated->cert_pem);
        id.key_pem = std::move(generated->key_pem);
        id.fingerprint_sha256 = std::move(generated->cert_der_sha256);
        id.unique_id = id.fingerprint_sha256.size() >= 16 ? id.fingerprint_sha256.substr(0, 16)
                                                          : Sha256Hex(device_seed.data(), device_seed.size()).substr(0, 16);
        return id;
    }
    const std::string digest = Sha256Hex(device_seed.data(), device_seed.size());
    id.unique_id = digest.substr(0, 16);
    id.fingerprint_sha256 = digest;
    return id;
}

Result<ClientIdentity> LoadOrCreateClientIdentity(const std::filesystem::path& streaming_dir) {
    std::error_code ec;
    std::filesystem::create_directories(streaming_dir, ec);
    const std::filesystem::path cert_path = streaming_dir / "client.pem";
    const std::filesystem::path key_path = streaming_dir / "client.key";
    const std::filesystem::path uid_path = streaming_dir / "unique_id.txt";

    const auto existing_cert = ReadTextFile(cert_path);
    const auto existing_key = ReadTextFile(key_path);
    if (existing_cert && existing_key && !existing_cert->empty() && !existing_key->empty()) {
        // Validate that the stored certificate is a real X.509 cert (automatically replaces old fake PEMs).
        if (auto sig = pal::artemis::ExtractX509CertSignature(*existing_cert)) {
            if (auto der = pal::artemis::PemToDer(*existing_cert)) {
                ClientIdentity id;
                id.cert_pem = *existing_cert;
                id.key_pem = *existing_key;
                id.fingerprint_sha256 = Sha256Hex(der->data(), der->size());
                const auto saved_uid = ReadTextFile(uid_path);
                id.unique_id = (saved_uid && !Trim(*saved_uid).empty())
                                   ? Trim(*saved_uid)
                                   : id.fingerprint_sha256.substr(0, 16);
                return id;
            }
        }
    }

    auto generated = pal::artemis::GenerateClientCertAndKey("NVIDIA GameStream Client");
    if (!generated) {
        return generated.status();
    }
    ClientIdentity id;
    id.cert_pem = std::move(generated->cert_pem);
    id.key_pem = std::move(generated->key_pem);
    id.fingerprint_sha256 = std::move(generated->cert_der_sha256);
    id.unique_id = id.fingerprint_sha256.substr(0, 16);

    if (!WriteFileAtomic(cert_path, id.cert_pem) || !WriteFileAtomic(key_path, id.key_pem)) {
        return Status::Fail("Could not persist Artemis client certificate and private key.");
    }
    (void)WriteFileAtomic(uid_path, id.unique_id + "\n");
    return id;
}

std::string ComputePairingChallengeHash(std::string_view pin,
                                        std::string_view salt_hex,
                                        std::string_view client_secret_hex) {
    std::string combined;
    combined.reserve(salt_hex.size() + pin.size() + client_secret_hex.size());
    combined.append(salt_hex);
    combined.append(pin);
    combined.append(client_secret_hex);
    return Sha256Hex(combined.data(), combined.size());
}

namespace {

HostProfile EffectiveHostForTransport(const HostProfile& host) {
    const BridgedHostEndpoint ep = ResolveHostForBridge(host);
    if (!ep.active) {
        return host;
    }
    HostProfile eff = host;
    eff.address = ep.address;
    if (ep.http_port != 0) {
        eff.http_port = ep.http_port;
    }
    if (ep.https_port != 0) {
        eff.https_port = ep.https_port;
    }
    if (ep.rom_port != 0) {
        eff.rom_port = ep.rom_port;
    }
    return eff;
}

} // namespace

std::string BuildServerInfoUrl(const HostProfile& host, std::string_view client_unique_id) {
    const HostProfile eff = EffectiveHostForTransport(host);
    return std::format("http://{}:{}/serverinfo?uniqueid={}&uuid={}", eff.address, eff.http_port,
                       client_unique_id, RandomUuidHex());
}

std::string BuildAppListUrl(const HostProfile& host, std::string_view client_unique_id) {
    const HostProfile eff = EffectiveHostForTransport(host);
    return std::format("https://{}:{}/applist?uniqueid={}&uuid={}", eff.address, eff.https_port,
                       client_unique_id, RandomUuidHex());
}

std::string BuildPairStageUrl(const HostProfile& host,
                              std::string_view client_unique_id,
                              std::string_view stage_params) {
    const HostProfile eff = EffectiveHostForTransport(host);
    return std::format("http://{}:{}/pair?uniqueid={}&uuid={}&devicename=roth&updateState=1&{}",
                       eff.address, eff.http_port, client_unique_id, RandomUuidHex(), stage_params);
}

std::string BuildUnpairUrl(const HostProfile& host, std::string_view client_unique_id) {
    const HostProfile eff = EffectiveHostForTransport(host);
    return std::format("http://{}:{}/unpair?uniqueid={}&uuid={}", eff.address, eff.http_port,
                       client_unique_id, RandomUuidHex());
}

std::string BuildLaunchUrl(const HostProfile& host,
                           std::string_view client_unique_id,
                           const LaunchParams& params) {
    const HostProfile eff = EffectiveHostForTransport(host);
    const char* verb = params.resume ? "resume" : "launch";
    const int surround_info = params.profile.audio_channels == 8 ? 0x00FF0008
                              : params.profile.audio_channels == 6 ? 0x003F0006
                                                                   : 0x00030002;
    return std::format(
        "https://{}:{}/{}?uniqueid={}&uuid={}&appid={}&mode={}x{}x{}&additionalStates=1&sops={}"
        "&rikey={}&rikeyid={}&localAudioPlayMode={}&surroundAudioInfo={}&remoteControllersBitmap={}"
        "&gcmap={}&gcpersist=1&hdrMode={}&virtualDisplay={}&scaleFactor=100&corever=0",
        eff.address, eff.https_port, verb, client_unique_id, RandomUuidHex(),
        static_cast<std::uint32_t>(params.app_id),
        params.profile.width, params.profile.height, params.profile.fps, params.sops ? 1 : 0,
        params.ri_key_hex, params.ri_key_id, params.local_audio_play_mode ? 1 : 0, surround_info,
        params.gamepad_mask, params.gamepad_mask, params.profile.hdr ? 1 : 0,
        params.profile.virtual_display ? 1 : 0);
}

std::string BuildCancelUrl(const HostProfile& host, std::string_view client_unique_id) {
    const HostProfile eff = EffectiveHostForTransport(host);
    return std::format("https://{}:{}/cancel?uniqueid={}&uuid={}", eff.address, eff.https_port,
                       client_unique_id, RandomUuidHex());
}

Result<LaunchResponse> LaunchStreamSession(const HostProfile& host,
                                           const ClientIdentity& identity,
                                           const LaunchParams& params,
                                           const PairingTransport* custom_transport) {
    if (host.address.empty()) {
        return Status::Fail("Host PC address is empty.");
    }
    if (identity.cert_pem.empty() || identity.key_pem.empty()) {
        return Status::Fail("Client certificate or private key is missing.");
    }
    const PairingTransport transport = ResolveTransport(custom_transport);
    pal::artemis::MutualTlsRequest req;
    req.url = BuildLaunchUrl(host, identity.unique_id, params);
    req.client_cert_pem = identity.cert_pem;
    req.client_key_pem = identity.key_pem;
    req.pinned_server_cert_pem = host.server_cert_pem;
    req.timeout_seconds = 30;
    const pal::artemis::MutualTlsResponse resp = transport.mtls_get(req);
    if (!resp.ok()) {
        return Status::Fail(resp.error.empty()
                                ? std::format("Host rejected /{} (HTTP {}).",
                                              params.resume ? "resume" : "launch", resp.status)
                                : resp.error);
    }
    return ParseLaunchResponseXml(resp.body);
}

int ResolveAppIdFromList(std::span<const RemoteApp> apps, std::string_view preferred_title) {
    if (apps.empty()) {
        return 0;
    }
    const std::string want = ToLower(Trim(preferred_title));
    if (!want.empty()) {
        for (const RemoteApp& app : apps) {
            if (app.id != 0 && ToLower(Trim(app.title)) == want) {
                return app.id;
            }
        }
    }
    for (const RemoteApp& app : apps) {
        if (app.id != 0 && ToLower(Trim(app.title)) == "desktop") {
            return app.id;
        }
    }
    for (const RemoteApp& app : apps) {
        if (app.id != 0) {
            return app.id;
        }
    }
    return 0;
}

Result<LaunchResponse> LaunchOrResolveStreamSession(const HostProfile& host,
                                                    const ClientIdentity& identity,
                                                    LaunchParams& params,
                                                    std::string_view app_title,
                                                    int current_game_id,
                                                    const PairingTransport* custom_transport) {
    auto resolve_app_id = [&]() -> Result<int> {
        auto apps_res = FetchAppList(host, identity, custom_transport);
        if (apps_res) {
            const int resolved = ResolveAppIdFromList(*apps_res, app_title);
            if (resolved != 0) {
                return resolved;
            }
            return Status::Fail("Host /applist returned no launchable apps.");
        }
        const int fallback = ResolveAppIdFromList(host.apps, app_title);
        if (fallback != 0) {
            return fallback;
        }
        return apps_res.status();
    };

    const bool desktop_vd = params.profile.virtual_display && IsDesktopAppTitle(app_title);

    if (params.app_id == 0) {
        auto resolved = resolve_app_id();
        if (!resolved) {
            return resolved.status();
        }
        params.app_id = *resolved;
        params.resume = (current_game_id != 0 && current_game_id == params.app_id);
    }

    // Apollo skips virtual-display creation and ensure_only_display isolation when resuming a
    // stale paused Desktop session. Cancel any paused Desktop session first so /launch runs fresh.
    if (desktop_vd && current_game_id != 0 && current_game_id == params.app_id) {
        (void)CancelStreamSession(host, identity, custom_transport);
        pal::SleepMs(250);
        params.resume = false;
    }

    auto launch = LaunchStreamSession(host, identity, params, custom_transport);
    if (!launch) {
        const std::string low_err = ToLower(launch.error());
        if (low_err.find("already") != std::string::npos || low_err.find("running") != std::string::npos) {
            (void)CancelStreamSession(host, identity, custom_transport);
            pal::SleepMs(250);
            params.resume = false;
            launch = LaunchStreamSession(host, identity, params, custom_transport);
        } else if (low_err.find("403") != std::string::npos || low_err.find("404") != std::string::npos ||
                   low_err.find("cannot find") != std::string::npos || low_err.find("not found") != std::string::npos) {
            if (auto resolved = resolve_app_id(); resolved && *resolved != params.app_id) {
                params.app_id = *resolved;
                params.resume = !desktop_vd && (current_game_id != 0 && current_game_id == params.app_id);
                if (desktop_vd && current_game_id != 0 && current_game_id == params.app_id) {
                    (void)CancelStreamSession(host, identity, custom_transport);
                    pal::SleepMs(250);
                }
                launch = LaunchStreamSession(host, identity, params, custom_transport);
            }
        }
    }
    return launch;
}

Status CancelStreamSession(const HostProfile& host,
                           const ClientIdentity& identity,
                           const PairingTransport* custom_transport) {
    if (host.address.empty()) {
        return Status::Fail("Host PC address is empty.");
    }
    if (identity.cert_pem.empty() || identity.key_pem.empty()) {
        return Status::Fail("Client certificate or private key is missing.");
    }
    const PairingTransport transport = ResolveTransport(custom_transport);
    pal::artemis::MutualTlsRequest req;
    req.url = BuildCancelUrl(host, identity.unique_id);
    req.client_cert_pem = identity.cert_pem;
    req.client_key_pem = identity.key_pem;
    req.pinned_server_cert_pem = host.server_cert_pem;
    req.timeout_seconds = 12;
    const pal::artemis::MutualTlsResponse resp = transport.mtls_get(req);
    if (!resp.ok()) {
        return Status::Fail(resp.error.empty() ? std::format("Host rejected /cancel (HTTP {}).", resp.status)
                                               : resp.error);
    }
    if (resp.body.find("<root") != std::string::npos) {
        const int status = ParseInt(XmlAttr(resp.body, "root", "status_code"), 200);
        if (status != 200) {
            const std::string msg = XmlAttr(resp.body, "root", "status_message");
            return Status::Fail(msg.empty() ? "Host rejected /cancel request." : msg);
        }
    }
    return {};
}

Result<ServerInfo> FetchServerInfo(const HostProfile& host, std::string_view client_unique_id) {
    const pal::HttpResponse resp = pal::artemis::PlainHttpGet(BuildServerInfoUrl(host, client_unique_id), 5);
    if (!resp.ok()) {
        return Status::Fail(resp.error.empty() ? "Host did not answer /serverinfo." : resp.error);
    }
    return ParseServerInfoXml(resp.body);
}

void UnpairHost(const HostProfile& host,
                std::string_view client_unique_id,
                const PairingTransport* custom_transport) {
    const PairingTransport transport = ResolveTransport(custom_transport);
    (void)transport.http_get(BuildUnpairUrl(host, client_unique_id), 4);
}

Result<std::vector<RemoteApp>> FetchAppList(const HostProfile& host,
                                            const ClientIdentity& identity,
                                            const PairingTransport* custom_transport) {
    if (identity.cert_pem.empty() || identity.key_pem.empty()) {
        return Status::Fail("Client certificate or private key is missing.");
    }
    const PairingTransport transport = ResolveTransport(custom_transport);
    pal::artemis::MutualTlsRequest req;
    req.url = BuildAppListUrl(host, identity.unique_id);
    req.client_cert_pem = identity.cert_pem;
    req.client_key_pem = identity.key_pem;
    req.pinned_server_cert_pem = host.server_cert_pem;
    req.timeout_seconds = 10;
    const pal::artemis::MutualTlsResponse resp = transport.mtls_get(req);
    if (!resp.ok()) {
        return Status::Fail(resp.error.empty() ? "Host did not return /applist over HTTPS." : resp.error);
    }
    return ParseAppListXml(resp.body);
}

Result<std::vector<std::uint8_t>> FetchAppAsset(const HostProfile& host,
                                               const ClientIdentity& identity,
                                               int app_id,
                                               const PairingTransport* custom_transport) {
    if (identity.cert_pem.empty() || identity.key_pem.empty()) {
        return Status::Fail("Client certificate or private key is missing.");
    }
    const HostProfile eff = EffectiveHostForTransport(host);
    const PairingTransport transport = ResolveTransport(custom_transport);
    pal::artemis::MutualTlsRequest req;
    req.url = std::format("https://{}:{}/appasset?uniqueid={}&uuid={}&appid={}&AssetType=2&AssetIdx=0",
                          eff.address, eff.https_port, identity.unique_id, RandomUuidHex(),
                          static_cast<std::uint32_t>(app_id));
    req.client_cert_pem = identity.cert_pem;
    req.client_key_pem = identity.key_pem;
    req.pinned_server_cert_pem = host.server_cert_pem;
    req.timeout_seconds = 10;
    const pal::artemis::MutualTlsResponse resp = transport.mtls_get(req);
    if (!resp.ok()) {
        return Status::Fail(resp.error.empty() ? std::format("HTTP {} fetching /appasset.", resp.status)
                                               : resp.error);
    }
    std::vector<std::uint8_t> out(resp.body.begin(), resp.body.end());
    return out;
}

Result<PairResult> PairWithHost(const HostProfile& host,
                                const ClientIdentity& identity,
                                std::string_view pin,
                                PairProgressCallback progress,
                                const PairingTransport* custom_transport) {
    if (host.address.empty()) {
        return Status::Fail("Host PC address is empty.");
    }
    if (identity.cert_pem.empty() || identity.key_pem.empty() || identity.unique_id.empty()) {
        return Status::Fail("Missing client RSA certificate or private key for pairing.");
    }

    auto client_cert_sig = pal::artemis::ExtractX509CertSignature(identity.cert_pem);
    if (!client_cert_sig) {
        return Status::Fail("Invalid client X.509 certificate: " + client_cert_sig.error());
    }

    const PairingTransport transport = ResolveTransport(custom_transport);
    auto report = [&](int stage, std::string_view msg) {
        if (progress) {
            progress(stage, msg);
        }
    };

    // Pre-check: /serverinfo to learn appversion, hostname, https_port, PairStatus, and Apollo VD support.
    report(0, "Connecting to host PC...");
    const pal::HttpResponse info_http =
        transport.http_get(BuildServerInfoUrl(host, identity.unique_id), 6);
    if (!info_http.ok()) {
        const std::string detail = info_http.error.empty()
                                       ? std::format("HTTP {}", info_http.status)
                                       : info_http.error;
        return Status::Fail("Host refused connection (" + detail + ").");
    }
    auto info = ParseServerInfoXml(info_http.body);
    if (!info) {
        return info.status();
    }

    PairResult result;
    result.host = host;
    if (!info->hostname.empty()) {
        result.host.name = info->hostname;
    }
    if (!info->unique_id.empty()) {
        result.host.unique_id = info->unique_id;
    }
    if (!info->mac.empty()) {
        result.host.mac = info->mac;
    }
    result.host.https_port = info->https_port;
    result.host.supports_apollo_virtual_display = info->supports_apollo_virtual_display;
    result.host.is_emuden_host = info->is_emuden_host || host.is_emuden_host;
    if (info->rom_port != 0) {
        result.host.rom_port = info->rom_port;
    }
    if (!info->gpu_name.empty()) {
        result.host.gpu_name = info->gpu_name;
    }
    if (!info->optimal_summary.empty()) {
        result.host.optimal_summary = info->optimal_summary;
    }
    result.host.client_cert_fingerprint = identity.fingerprint_sha256;

    // If the host already recognizes this client certificate, verify via mutual-TLS /applist.
    if (info->paired) {
        if (auto existing_apps = FetchAppList(result.host, identity, custom_transport)) {
            result.host.paired = true;
            result.apps = existing_apps.take();
            result.host.apps = result.apps;
            if (!result.apps.empty()) {
                result.host.default_app_id = result.apps.front().id;
                result.host.default_app_name = result.apps.front().title;
            }
            result.server_cert_pem = result.host.server_cert_pem;
            result.already_paired = true;
            return result;
        }
    }

    const int major_ver = ParseMajorVersion(info->app_version);
    const bool use_sha256 = (major_ver >= 7);
    const std::size_t hash_len = use_sha256 ? 32u : 20u;

    std::string effective_pin(pin);
    if (info->auto_pair_lan) {
        effective_pin = "0000";
    } else if (effective_pin.size() != 4 ||
               !std::all_of(effective_pin.begin(), effective_pin.end(), [](char c) { return c >= '0' && c <= '9'; })) {
        return Status::Fail("Pairing PIN must be a 4-digit number.");
    }

    auto fail_and_unpair = [&](std::string msg) -> Result<PairResult> {
        UnpairHost(result.host, identity.unique_id, custom_transport);
        return Status::Fail(std::move(msg));
    };

    // Stage 1: getservercert (auto-approved on local network for EmuDEN Host, or 60-second PIN prompt
    // on Apollo/Sunshine Web UI).
    report(1, info->auto_pair_lan ? "Pairing on local network (no PIN required)..."
                                  : "Waiting for PIN in Apollo or Sunshine...");
    auto salt = pal::artemis::RandomBytes(16);
    if (!salt || salt->size() != 16) {
        return Status::Fail("Could not generate pairing salt.");
    }
    const std::span<const std::uint8_t> client_pem_bytes(
        reinterpret_cast<const std::uint8_t*>(identity.cert_pem.data()), identity.cert_pem.size());
    const std::string stage1_url = BuildPairStageUrl(
        result.host, identity.unique_id,
        "phrase=getservercert&clientcert=" + BytesToHex(client_pem_bytes) + "&salt=" + BytesToHex(*salt));

    const pal::HttpResponse s1_http = transport.http_get(stage1_url, 60);
    if (!s1_http.ok()) {
        if (LooksLikeTimeout(s1_http.error)) {
            return fail_and_unpair("Pairing timed out. Enter the PIN in Apollo or Sunshine within 60 seconds.");
        }
        return fail_and_unpair("Host refused connection during Stage 1 (" +
                               (s1_http.error.empty() ? std::format("HTTP {}", s1_http.status) : s1_http.error) +
                               ").");
    }
    auto s1 = ParsePairResponseXml(s1_http.body);
    if (!s1) {
        return fail_and_unpair("Invalid Stage 1 response from host: " + s1.error());
    }
    if (s1->status_code != 200 || !s1->paired || s1->plain_cert_hex.empty()) {
        return fail_and_unpair(!s1->status_message.empty()
                                   ? s1->status_message
                                   : "Host rejected pairing (cancelled or another device is currently pairing).");
    }
    auto server_cert_bytes = HexToBytes(s1->plain_cert_hex);
    if (!server_cert_bytes || server_cert_bytes->empty()) {
        return fail_and_unpair("Host returned malformed server certificate hex.");
    }
    const std::string server_cert_pem(reinterpret_cast<const char*>(server_cert_bytes->data()),
                                      server_cert_bytes->size());
    auto server_cert_sig = pal::artemis::ExtractX509CertSignature(server_cert_pem);
    if (!server_cert_sig) {
        return fail_and_unpair("Host returned an invalid X.509 certificate: " + server_cert_sig.error());
    }

    // Derive AES-128 key = Hash(salt_16B || effective_pin_ascii)[0..16].
    std::vector<std::uint8_t> salted_pin;
    salted_pin.reserve(salt->size() + effective_pin.size());
    salted_pin.insert(salted_pin.end(), salt->begin(), salt->end());
    for (const char c : effective_pin) {
        salted_pin.push_back(static_cast<std::uint8_t>(c));
    }
    const std::vector<std::uint8_t> pin_hash = PairingHash(use_sha256, salted_pin);
    if (pin_hash.size() < 16) {
        return fail_and_unpair("Failed to derive AES pairing key.");
    }
    const std::array<std::uint8_t, 16> aes_key = [&] {
        std::array<std::uint8_t, 16> k{};
        std::memcpy(k.data(), pin_hash.data(), 16);
        return k;
    }();

    // Stage 2: clientchallenge (encrypt 16B random challenge with AES-128-ECB, decrypt server response).
    report(2, "Verifying PIN challenge...");
    auto client_challenge = pal::artemis::RandomBytes(16);
    if (!client_challenge || client_challenge->size() != 16) {
        return fail_and_unpair("Could not generate client challenge.");
    }
    auto enc_challenge = pal::artemis::Aes128EcbEncrypt(aes_key, *client_challenge);
    if (!enc_challenge) {
        return fail_and_unpair("AES encryption failed in Stage 2: " + enc_challenge.error());
    }
    const std::string stage2_url =
        BuildPairStageUrl(result.host, identity.unique_id, "clientchallenge=" + BytesToHex(*enc_challenge));
    const pal::HttpResponse s2_http = transport.http_get(stage2_url, 10);
    if (!s2_http.ok()) {
        return fail_and_unpair("Pairing failed during Stage 2 (" +
                               (s2_http.error.empty() ? std::format("HTTP {}", s2_http.status) : s2_http.error) +
                               ").");
    }
    auto s2 = ParsePairResponseXml(s2_http.body);
    if (!s2 || s2->status_code != 200 || !s2->paired || s2->challenge_response_hex.empty()) {
        return fail_and_unpair("Wrong PIN or host rejected Stage 2 challenge.");
    }
    auto enc_challenge_resp = HexToBytes(s2->challenge_response_hex);
    if (!enc_challenge_resp || enc_challenge_resp->empty() || (enc_challenge_resp->size() % 16) != 0) {
        return fail_and_unpair("Host returned malformed Stage 2 challenge response.");
    }
    auto dec_challenge_resp = pal::artemis::Aes128EcbDecrypt(aes_key, *enc_challenge_resp);
    if (!dec_challenge_resp || dec_challenge_resp->size() < hash_len + 16) {
        return fail_and_unpair("Wrong PIN: couldn't decrypt the host challenge.");
    }
    const std::vector<std::uint8_t> server_response_hash(dec_challenge_resp->begin(),
                                                         dec_challenge_resp->begin() + static_cast<std::ptrdiff_t>(hash_len));
    const std::vector<std::uint8_t> server_challenge(
        dec_challenge_resp->begin() + static_cast<std::ptrdiff_t>(hash_len),
        dec_challenge_resp->begin() + static_cast<std::ptrdiff_t>(hash_len + 16));

    // Stage 3: serverchallengeresp — send encrypted Hash(server_challenge || client_cert_sig || client_secret),
    // then verify host RSA signature over server_secret AND verify server_response_hash!
    report(3, "Authenticating host certificate...");
    auto client_secret = pal::artemis::RandomBytes(16);
    if (!client_secret || client_secret->size() != 16) {
        return fail_and_unpair("Could not generate client secret.");
    }
    std::vector<std::uint8_t> client_resp_input;
    client_resp_input.reserve(server_challenge.size() + client_cert_sig->size() + client_secret->size());
    client_resp_input.insert(client_resp_input.end(), server_challenge.begin(), server_challenge.end());
    client_resp_input.insert(client_resp_input.end(), client_cert_sig->begin(), client_cert_sig->end());
    client_resp_input.insert(client_resp_input.end(), client_secret->begin(), client_secret->end());
    std::vector<std::uint8_t> client_resp_hash = PairingHash(use_sha256, client_resp_input);
    while ((client_resp_hash.size() % 16) != 0) {
        client_resp_hash.push_back(0x00u);
    }
    auto enc_client_resp = pal::artemis::Aes128EcbEncrypt(aes_key, client_resp_hash);
    if (!enc_client_resp) {
        return fail_and_unpair("AES encryption failed in Stage 3: " + enc_client_resp.error());
    }
    const std::string stage3_url =
        BuildPairStageUrl(result.host, identity.unique_id, "serverchallengeresp=" + BytesToHex(*enc_client_resp));
    const pal::HttpResponse s3_http = transport.http_get(stage3_url, 10);
    if (!s3_http.ok()) {
        return fail_and_unpair("Pairing failed during Stage 3 (" +
                               (s3_http.error.empty() ? std::format("HTTP {}", s3_http.status) : s3_http.error) +
                               ").");
    }
    auto s3 = ParsePairResponseXml(s3_http.body);
    if (!s3 || s3->status_code != 200 || !s3->paired || s3->server_secret_hex.empty()) {
        return fail_and_unpair("Wrong PIN: the host rejected the pairing challenge.");
    }
    auto server_pairing_secret = HexToBytes(s3->server_secret_hex);
    if (!server_pairing_secret || server_pairing_secret->size() <= 16) {
        return fail_and_unpair("Host returned truncated pairing secret.");
    }
    const std::span<const std::uint8_t> server_secret(server_pairing_secret->data(), 16);
    const std::span<const std::uint8_t> server_sig(server_pairing_secret->data() + 16,
                                                   server_pairing_secret->size() - 16);

    // Verify server RSA signature over server_secret.
    auto sig_valid = pal::artemis::RsaSha256VerifyCert(server_cert_pem, server_secret, server_sig);
    bool verified = sig_valid && *sig_valid;
    if (!verified && !use_sha256) {
        auto sig_valid_sha1 = pal::artemis::RsaSha1VerifyCert(server_cert_pem, server_secret, server_sig);
        verified = sig_valid_sha1 && *sig_valid_sha1;
    }
    if (!verified) {
        return fail_and_unpair("Host certificate signature check failed (untrusted host or wrong PIN).");
    }

    // Verify Hash(client_challenge || server_cert_sig || server_secret) == server_response_hash.
    std::vector<std::uint8_t> expected_input;
    expected_input.reserve(client_challenge->size() + server_cert_sig->size() + server_secret.size());
    expected_input.insert(expected_input.end(), client_challenge->begin(), client_challenge->end());
    expected_input.insert(expected_input.end(), server_cert_sig->begin(), server_cert_sig->end());
    expected_input.insert(expected_input.end(), server_secret.begin(), server_secret.end());
    const std::vector<std::uint8_t> expected_server_hash = PairingHash(use_sha256, expected_input);
    if (expected_server_hash != server_response_hash) {
        return fail_and_unpair("Wrong PIN: the PIN on the host didn't match.");
    }

    // Stage 4: clientpairingsecret — sign client_secret with client RSA private key.
    report(4, "Sending client cryptographic proof...");
    auto client_sig = pal::artemis::RsaSha256Sign(identity.key_pem, *client_secret);
    if (!client_sig || client_sig->empty()) {
        return fail_and_unpair("Could not sign client secret: " + client_sig.error());
    }
    std::vector<std::uint8_t> client_pairing_secret;
    client_pairing_secret.reserve(client_secret->size() + client_sig->size());
    client_pairing_secret.insert(client_pairing_secret.end(), client_secret->begin(), client_secret->end());
    client_pairing_secret.insert(client_pairing_secret.end(), client_sig->begin(), client_sig->end());
    const std::string stage4_url = BuildPairStageUrl(
        result.host, identity.unique_id, "clientpairingsecret=" + BytesToHex(client_pairing_secret));
    const pal::HttpResponse s4_http = transport.http_get(stage4_url, 10);
    if (!s4_http.ok()) {
        return fail_and_unpair("Pairing failed during Stage 4 (" +
                               (s4_http.error.empty() ? std::format("HTTP {}", s4_http.status) : s4_http.error) +
                               ").");
    }
    auto s4 = ParsePairResponseXml(s4_http.body);
    if (!s4 || s4->status_code != 200 || !s4->paired) {
        return fail_and_unpair("Host rejected client pairing secret (Stage 4).");
    }

    // Stage 5: pairchallenge over HTTPS mutual-TLS using client.pem + client.key.
    report(5, "Completing mutual-TLS handshake...");
    pal::artemis::MutualTlsRequest s5_req;
    s5_req.url = std::format("https://{}:{}/pair?uniqueid={}&uuid={}&devicename=roth&updateState=1&phrase=pairchallenge",
                             result.host.address, result.host.https_port, identity.unique_id, RandomUuidHex());
    s5_req.client_cert_pem = identity.cert_pem;
    s5_req.client_key_pem = identity.key_pem;
    s5_req.pinned_server_cert_pem = server_cert_pem;
    s5_req.timeout_seconds = 10;
    const pal::artemis::MutualTlsResponse s5_resp = transport.mtls_get(s5_req);
    if (!s5_resp.ok()) {
        return fail_and_unpair("Mutual-TLS verification failed: " +
                               (s5_resp.error.empty() ? std::format("HTTP {}", s5_resp.status) : s5_resp.error));
    }
    auto s5 = ParsePairResponseXml(s5_resp.body);
    if (!s5 || s5->status_code != 200 || !s5->paired) {
        return fail_and_unpair("Host rejected Stage 5 mutual-TLS pair challenge.");
    }

    result.host.paired = true;
    result.host.server_cert_pem = server_cert_pem;
    result.server_cert_pem = server_cert_pem;

    // Immediately fetch /applist over mutual-TLS to populate the paired PC's games/apps tab!
    report(6, "Fetching games and apps from host PC...");
    if (auto apps = FetchAppList(result.host, identity, custom_transport)) {
        result.apps = apps.take();
        result.host.apps = result.apps;
        if (!result.apps.empty()) {
            result.host.default_app_id = result.apps.front().id;
            result.host.default_app_name = result.apps.front().title;
        }
    }
    return result;
}

std::string BuildRtspRequest(std::string_view method,
                             std::string_view target_url,
                             int cseq,
                             const std::vector<std::pair<std::string, std::string>>& extra_headers,
                             std::string_view body) {
    std::string out = std::format("{} {} RTSP/1.0\r\nCSeq: {}\r\nX-GS-ClientVersion: 14\r\n",
                                  method, target_url, cseq);
    for (const auto& [k, v] : extra_headers) {
        out += k + ": " + v + "\r\n";
    }
    if (!body.empty()) {
        out += std::format("Content-Type: application/sdp\r\nContent-length: {}\r\n", body.size());
    }
    out += "\r\n";
    out.append(body);
    return out;
}

Result<RtspResponse> ParseRtspResponse(std::string_view raw) {
    const std::size_t line_end = raw.find("\r\n");
    if (line_end == std::string_view::npos) {
        return Status::Fail("Incomplete RTSP response.");
    }
    const std::string_view status_line = raw.substr(0, line_end);
    if (!status_line.starts_with("RTSP/")) {
        return Status::Fail("Not an RTSP response.");
    }
    const std::size_t sp1 = status_line.find(' ');
    if (sp1 == std::string_view::npos) {
        return Status::Fail("Malformed RTSP status line.");
    }
    const std::size_t sp2 = status_line.find(' ', sp1 + 1);
    RtspResponse resp;
    resp.status_code = ParseInt(
        sp2 == std::string_view::npos ? status_line.substr(sp1 + 1) : status_line.substr(sp1 + 1, sp2 - sp1 - 1), 0);
    if (sp2 != std::string_view::npos) {
        resp.reason = Trim(status_line.substr(sp2 + 1));
    }

    const std::size_t header_end = raw.find("\r\n\r\n");
    const std::size_t headers_limit = header_end == std::string_view::npos ? raw.size() : header_end;
    std::size_t pos = line_end + 2;
    while (pos < headers_limit) {
        std::size_t next = raw.find("\r\n", pos);
        if (next == std::string_view::npos || next > headers_limit) {
            next = headers_limit;
        }
        const std::string_view line = raw.substr(pos, next - pos);
        if (const std::size_t colon = line.find(':'); colon != std::string_view::npos) {
            resp.headers[ToLower(Trim(line.substr(0, colon)))] = Trim(line.substr(colon + 1));
        }
        pos = next + 2;
    }
    if (header_end != std::string_view::npos) {
        resp.body = std::string(raw.substr(header_end + 4));
    }
    return resp;
}

std::string BuildArtemisSdp(const ResolvedStreamProfile& profile, std::string_view client_address) {
    const int bitstream_format = profile.codec == Codec::DenWave ? 3
                               : profile.codec == Codec::Av1     ? 2
                               : profile.codec == Codec::Hevc    ? 1
                                                                 : 0;
    const int chroma_sampling = profile.codec == Codec::DenWave ? 1 : 0; // 1 = 4:4:4
    const int color_space = profile.hdr ? 2 : 1; // 2 = Rec.2020 (HDR10), 1 = Rec.709
    const int color_range = 1;                   // full range
    const int channel_mask = profile.audio_channels == 8 ? 0xFF
                           : profile.audio_channels == 6 ? 0x3F
                                                         : 0x03;
    return std::format(
        "v=0\r\n"
        "o=android 0 14 IN IPv4 {}\r\n"
        "s=EmuDEN Artemis Streaming Client\r\n"
        "a=x-nv-audio.surround.numChannels:{}\r\n"
        "a=x-nv-audio.surround.channelMask:{}\r\n"
        "a=x-nv-audio.surround.AudioQuality:1\r\n"
        "a=x-nv-aqos.packetDuration:5\r\n"
        "a=x-nv-general.featureFlags:135\r\n"
        "a=x-ml-general.featureFlags:0\r\n"
        "a=x-ss-general.encryptionEnabled:1\r\n"
        "a=x-nv-general.useReliableUdp:13\r\n"
        "a=x-nv-video[0].clientViewportWd:{}\r\n"
        "a=x-nv-video[0].clientViewportHt:{}\r\n"
        "a=x-nv-video[0].maxFPS:{}\r\n"
        "a=x-nv-video[0].packetSize:1392\r\n"
        "a=x-nv-video[0].rateControlMode:4\r\n"
        "a=x-nv-video[0].timeoutLengthMs:7000\r\n"
        "a=x-nv-video[0].framesWithInvalidRefThreshold:0\r\n"
        "a=x-nv-video[0].videoEncoderSlicesPerFrame:1\r\n"
        "a=x-nv-video[0].maxNumReferenceFrames:1\r\n"
        "a=x-nv-video[0].dynamicRangeMode:{}\r\n"
        "a=x-nv-video[0].encoderCscMode:{}\r\n"
        "a=x-nv-vqos[0].bitStreamFormat:{}\r\n"
        "a=x-nv-vqos[0].bw.maximumBitrateKbps:{}\r\n"
        "a=x-ml-video.configuredBitrateKbps:{}\r\n"
        "a=x-nv-vqos[0].fec.enable:1\r\n"
        "a=x-nv-vqos[0].fec.minRequiredFecPackets:2\r\n"
        "a=x-nv-vqos[0].fec.repairPercent:{}\r\n"
        "a=x-nv-vqos[0].videoQualityScoreUpdateTime:5000\r\n"
        "a=x-nv-vqos[0].qosTrafficType:5\r\n"
        "a=x-nv-aqos.qosTrafficType:4\r\n"
        "a=x-ss-video[0].chromaSamplingType:{}\r\n"
        "a=x-ss-video[0].intraRefresh:0\r\n",
        client_address,
        profile.audio_channels, channel_mask,
        profile.width, profile.height, profile.fps,
        profile.hdr ? 1 : 0, (color_space << 1) | color_range,
        bitstream_format,
        profile.bitrate_kbps, profile.bitrate_kbps,
        profile.fec_percentage, chroma_sampling);
}

MouseDelta ApplyArtemisTrackpad(TrackpadMode mode,
                                double raw_dx,
                                double raw_dy,
                                double dt_seconds,
                                TrackpadAccumulator& accum,
                                double sensitivity) {
    if (mode == TrackpadMode::Off) {
        return {0, 0};
    }
    const double sens = std::clamp(sensitivity, 0.25, 4.0);
    double gain = sens;
    if (mode == TrackpadMode::Natural) {
        // Artemis Natural acceleration: smooth velocity curve so slow drags stay pixel-accurate
        // while fast swipes cross the screen effortlessly.
        const double dist = std::hypot(raw_dx, raw_dy);
        const double dt = std::clamp(dt_seconds, 0.002, 0.1);
        const double speed = dist / dt; // logical units / second
        const double accel = 1.0 + 1.65 * std::tanh(speed / 900.0);
        gain = sens * accel;
    }

    const double total_x = raw_dx * gain + accum.rem_x;
    const double total_y = raw_dy * gain + accum.rem_y;
    const auto out_x = static_cast<int>(std::trunc(total_x));
    const auto out_y = static_cast<int>(std::trunc(total_y));
    accum.rem_x = total_x - static_cast<double>(out_x);
    accum.rem_y = total_y - static_cast<double>(out_y);

    return {static_cast<std::int16_t>(std::clamp(out_x, -32767, 32767)),
            static_cast<std::int16_t>(std::clamp(out_y, -32767, 32767))};
}

std::vector<std::uint8_t> EncodeGamepadPacket(const GamepadInputState& state) {
    // Moonlight Gen5 / Sunshine / Apollo multi-controller packet (34 bytes total):
    // [0..3]   BE32 size = 30
    // [4..7]   LE32 magic = 0x0000000C (MULTI_CONTROLLER_MAGIC_GEN5)
    // [8..9]   LE16 headerB = 0x001A
    // [10..11] LE16 controller_number
    // [12..13] LE16 active_gamepad_mask
    // [14..15] LE16 midB = 0x0014
    // [16..17] LE16 buttonFlags (low 16 bits)
    // [18]     U8   leftTrigger
    // [19]     U8   rightTrigger
    // [20..21] LE16 leftStickX
    // [22..23] LE16 leftStickY
    // [24..25] LE16 rightStickX
    // [26..27] LE16 rightStickY
    // [28..29] LE16 tailA = 0x009C
    // [30..31] LE16 buttonFlags2 (high 16 bits, extended buttons)
    // [32..33] LE16 tailB = 0x0055
    std::vector<std::uint8_t> pkt;
    pkt.reserve(34);
    AppendBe32(pkt, 30);          // payload length excluding the 4-byte length prefix
    AppendLe32(pkt, 0x0000000Cu); // MULTI_CONTROLLER_MAGIC_GEN5
    AppendLe16(pkt, 0x001Au);     // headerB
    AppendLe16(pkt, state.controller_number);
    AppendLe16(pkt, state.active_gamepad_mask);
    AppendLe16(pkt, 0x0014u); // midB
    AppendLe16(pkt, static_cast<std::uint16_t>(state.button_flags & 0xFFFFu));
    pkt.push_back(state.left_trigger);
    pkt.push_back(state.right_trigger);
    AppendLe16(pkt, static_cast<std::uint16_t>(state.left_stick_x));
    AppendLe16(pkt, static_cast<std::uint16_t>(state.left_stick_y));
    AppendLe16(pkt, static_cast<std::uint16_t>(state.right_stick_x));
    AppendLe16(pkt, static_cast<std::uint16_t>(state.right_stick_y));
    AppendLe16(pkt, 0x009Cu); // tailA
    AppendLe16(pkt, static_cast<std::uint16_t>((state.button_flags >> 16) & 0xFFFFu));
    AppendLe16(pkt, 0x0055u); // tailB
    return pkt;
}

std::vector<std::uint8_t> EncodeMouseMovePacket(std::int16_t dx, std::int16_t dy) {
    std::vector<std::uint8_t> pkt;
    pkt.reserve(12);
    AppendBe32(pkt, 8);
    AppendLe32(pkt, 0x00000007u); // MOUSE_MOVE_REL_MAGIC_GEN5
    AppendBe16(pkt, static_cast<std::uint16_t>(dx));
    AppendBe16(pkt, static_cast<std::uint16_t>(dy));
    return pkt;
}

std::vector<std::uint8_t> EncodeMouseAbsolutePacket(std::int16_t x,
                                                    std::int16_t y,
                                                    std::int16_t ref_width,
                                                    std::int16_t ref_height) {
    std::vector<std::uint8_t> pkt;
    pkt.reserve(18);
    AppendBe32(pkt, 14);
    AppendLe32(pkt, 0x00000005u); // MOUSE_MOVE_ABS_MAGIC_GEN5
    AppendBe16(pkt, static_cast<std::uint16_t>(x));
    AppendBe16(pkt, static_cast<std::uint16_t>(y));
    AppendBe16(pkt, 0);
    AppendBe16(pkt, static_cast<std::uint16_t>(std::max<std::int16_t>(1, ref_width)));
    AppendBe16(pkt, static_cast<std::uint16_t>(std::max<std::int16_t>(1, ref_height)));
    return pkt;
}

std::vector<std::uint8_t> EncodeMouseButtonPacket(std::uint8_t button, bool pressed) {
    std::vector<std::uint8_t> pkt;
    pkt.reserve(9);
    AppendBe32(pkt, 5);
    AppendLe32(pkt, pressed ? 0x00000008u : 0x00000009u);
    pkt.push_back(button);
    return pkt;
}

std::vector<std::uint8_t> EncodeMouseScrollPacket(std::int16_t scroll_clicks) {
    std::vector<std::uint8_t> pkt;
    pkt.reserve(14);
    AppendBe32(pkt, 10);
    AppendLe32(pkt, 0x0000000Au); // SCROLL_MAGIC_GEN5
    AppendBe16(pkt, static_cast<std::uint16_t>(scroll_clicks));
    AppendBe16(pkt, static_cast<std::uint16_t>(scroll_clicks));
    AppendBe16(pkt, 0);
    return pkt;
}

std::vector<std::uint8_t> EncodeKeyboardPacket(std::uint16_t virtual_key, bool key_down, std::uint8_t modifiers) {
    std::vector<std::uint8_t> pkt;
    pkt.reserve(14);
    AppendBe32(pkt, 10);
    AppendLe32(pkt, key_down ? 0x00000003u : 0x00000004u);
    pkt.push_back(0); // flags
    AppendLe16(pkt, virtual_key);
    pkt.push_back(modifiers);
    AppendLe16(pkt, 0); // zero padding
    return pkt;
}

namespace {

void AppendLeFloat(std::vector<std::uint8_t>& out, float value) {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    AppendLe32(out, bits);
}

std::uint16_t NormToU16(float v) {
    return static_cast<std::uint16_t>(std::lround(std::clamp(v, 0.0f, 1.0f) * 65535.0f));
}

float U16ToNorm(std::uint16_t v) {
    return static_cast<float>(v) / 65535.0f;
}

} // namespace

std::vector<std::uint8_t> EncodeTouchPacket(TouchEventType event_type,
                                            std::uint32_t pointer_id,
                                            float norm_x,
                                            float norm_y,
                                            float pressure,
                                            float area_major,
                                            float area_minor,
                                            std::uint16_t rotation) {
    std::vector<std::uint8_t> pkt;
    pkt.reserve(36);
    AppendBe32(pkt, 32);
    AppendLe32(pkt, 0x55000001u);
    pkt.push_back(static_cast<std::uint8_t>(event_type));
    pkt.push_back(0);
    AppendLe16(pkt, rotation);
    AppendLe32(pkt, pointer_id);
    AppendLeFloat(pkt, std::clamp(norm_x, 0.0f, 1.0f));
    AppendLeFloat(pkt, std::clamp(norm_y, 0.0f, 1.0f));
    AppendLeFloat(pkt, std::clamp(pressure, 0.0f, 1.0f));
    AppendLeFloat(pkt, std::max(0.0f, area_major));
    AppendLeFloat(pkt, std::max(0.0f, area_minor));
    return pkt;
}

std::vector<std::uint8_t> EncodeUtf8TextPacket(std::string_view utf8_text) {
    if (utf8_text.empty()) {
        return {};
    }
    std::vector<std::uint8_t> pkt;
    pkt.reserve(8 + utf8_text.size());
    AppendBe32(pkt, static_cast<std::uint32_t>(4u + utf8_text.size()));
    AppendLe32(pkt, 0x00000017u);
    pkt.insert(pkt.end(), reinterpret_cast<const std::uint8_t*>(utf8_text.data()),
               reinterpret_cast<const std::uint8_t*>(utf8_text.data()) + utf8_text.size());
    return pkt;
}

std::vector<std::uint8_t> EncodeTextInputStatePacket(const TextInputFocusEvent& ev) {
    std::vector<std::uint8_t> pkt;
    pkt.reserve(20);
    AppendLe16(pkt, 0x0E02u);
    AppendLe16(pkt, 16u);
    std::uint8_t flags = 0;
    if (ev.active) flags |= 0x01u;
    if (ev.has_rect) flags |= 0x02u;
    if (ev.is_password) flags |= 0x04u;
    if (ev.user_triggered) flags |= 0x08u;
    pkt.push_back(flags);
    pkt.push_back(0);
    AppendLe16(pkt, ev.focus_seq);
    AppendLe16(pkt, NormToU16(ev.norm_left));
    AppendLe16(pkt, NormToU16(ev.norm_top));
    AppendLe16(pkt, NormToU16(ev.norm_right));
    AppendLe16(pkt, NormToU16(ev.norm_bottom));
    AppendLe32(pkt, 0);
    return pkt;
}

std::optional<TextInputFocusEvent> ParseTextInputStatePacket(std::span<const std::uint8_t> packet) {
    if (packet.size() < 20) {
        return std::nullopt;
    }
    if (ReadLe16(packet, 0) != 0x0E02u || ReadLe16(packet, 2) < 12u) {
        return std::nullopt;
    }
    TextInputFocusEvent ev;
    const std::uint8_t flags = packet[4];
    ev.active = (flags & 0x01u) != 0;
    ev.has_rect = (flags & 0x02u) != 0;
    ev.is_password = (flags & 0x04u) != 0;
    ev.user_triggered = (flags & 0x08u) != 0;
    ev.focus_seq = ReadLe16(packet, 6);
    ev.norm_left = U16ToNorm(ReadLe16(packet, 8));
    ev.norm_top = U16ToNorm(ReadLe16(packet, 10));
    ev.norm_right = U16ToNorm(ReadLe16(packet, 12));
    ev.norm_bottom = U16ToNorm(ReadLe16(packet, 14));
    return ev;
}

std::optional<RumbleEvent> ParseRumblePacket(std::span<const std::uint8_t> packet) {
    // Control packet: [2B type=0x0100][2B payload_len>=10][4B unused][2B controller][2B low][2B high]
    if (packet.size() < 14) {
        return std::nullopt;
    }
    const std::uint16_t type = ReadLe16(packet, 0);
    if (type != 0x0100u) {
        return std::nullopt;
    }
    RumbleEvent ev;
    ev.controller_number = ReadLe16(packet, 8);
    ev.low_freq_motor = ReadLe16(packet, 10);
    ev.high_freq_motor = ReadLe16(packet, 12);
    return ev;
}

TouchInputRouter::TouchInputRouter(TrackpadMode mode,
                                   double sensitivity,
                                   int reference_width,
                                   int reference_height)
    : mode_(mode),
      sensitivity_(std::clamp(sensitivity, 0.25, 4.0)),
      ref_width_(std::max(1, reference_width)),
      ref_height_(std::max(1, reference_height)) {}

void TouchInputRouter::SetMode(TrackpadMode mode) {
    if (mode_ != mode) {
        mode_ = mode;
        Reset();
    }
}

void TouchInputRouter::SetSensitivity(double sensitivity) {
    sensitivity_ = std::clamp(sensitivity, 0.25, 4.0);
}

void TouchInputRouter::SetReferenceSize(int width, int height) {
    ref_width_ = std::max(1, width);
    ref_height_ = std::max(1, height);
}

void TouchInputRouter::Reset() {
    fingers_.clear();
    accum_ = {};
    max_fingers_in_gesture_ = 0;
    max_travel_in_gesture_ = 0.0;
    gesture_start_time_ = 0.0;
    scroll_accum_ = 0.0;
    click_drag_active_ = false;
    has_last_tap_ = false;
}

std::vector<RoutedInputAction> TouchInputRouter::OnTouchDown(int pointer_id,
                                                             double x,
                                                             double y,
                                                             double timestamp_s) {
    std::vector<RoutedInputAction> actions;
    if (mode_ == TrackpadMode::Off) {
        // Direct Touch mode: native multi-touch down event with normalized coordinates.
        const auto ax = static_cast<std::int16_t>(std::clamp(static_cast<int>(std::lround(x)), 0, ref_width_));
        const auto ay = static_cast<std::int16_t>(std::clamp(static_cast<int>(std::lround(y)), 0, ref_height_));
        const float nx = static_cast<float>(std::clamp(x / static_cast<double>(std::max(1, ref_width_)), 0.0, 1.0));
        const float ny = static_cast<float>(std::clamp(y / static_cast<double>(std::max(1, ref_height_)), 0.0, 1.0));
        const auto pid = static_cast<std::uint32_t>(pointer_id);
        RoutedInputAction touch;
        touch.kind = RoutedInputAction::Kind::TouchDown;
        touch.abs_x = ax;
        touch.abs_y = ay;
        touch.pointer_id = pid;
        touch.norm_x = nx;
        touch.norm_y = ny;
        touch.packet = EncodeTouchPacket(TouchEventType::Down, pid, nx, ny, 0.5f);
        actions.push_back(std::move(touch));
        fingers_[pointer_id] = {x, y, x, y, timestamp_s, timestamp_s, 0.0};
        return actions;
    }

    // Trackpad mode (Natural or Direct): relative pointer with tap / click-drag / 2-finger gestures.
    if (fingers_.empty()) {
        max_fingers_in_gesture_ = 1;
        max_travel_in_gesture_ = 0.0;
        gesture_start_time_ = timestamp_s;
        scroll_accum_ = 0.0;
        accum_ = {};

        // Quick second touch after a single-finger tap engages click-and-drag.
        if (has_last_tap_ && (timestamp_s - last_tap_time_) <= 0.28 &&
            std::hypot(x - last_tap_x_, y - last_tap_y_) <= 28.0) {
            click_drag_active_ = true;
            has_last_tap_ = false;
            RoutedInputAction down;
            down.kind = RoutedInputAction::Kind::ButtonDown;
            down.button = 1;
            down.packet = EncodeMouseButtonPacket(1, true);
            actions.push_back(std::move(down));
        }
    }
    fingers_[pointer_id] = {x, y, x, y, timestamp_s, timestamp_s, 0.0};
    max_fingers_in_gesture_ = std::max(max_fingers_in_gesture_, static_cast<int>(fingers_.size()));
    return actions;
}

std::vector<RoutedInputAction> TouchInputRouter::OnTouchMove(int pointer_id,
                                                             double x,
                                                             double y,
                                                             double timestamp_s) {
    std::vector<RoutedInputAction> actions;
    auto it = fingers_.find(pointer_id);
    if (it == fingers_.end()) {
        return actions;
    }
    FingerState& f = it->second;
    const double raw_dx = x - f.last_x;
    const double raw_dy = y - f.last_y;
    const double dt = std::max(0.002, timestamp_s - f.last_time);
    f.travel += std::hypot(raw_dx, raw_dy);
    f.last_x = x;
    f.last_y = y;
    f.last_time = timestamp_s;

    if (mode_ == TrackpadMode::Off) {
        const auto ax = static_cast<std::int16_t>(std::clamp(static_cast<int>(std::lround(x)), 0, ref_width_));
        const auto ay = static_cast<std::int16_t>(std::clamp(static_cast<int>(std::lround(y)), 0, ref_height_));
        const float nx = static_cast<float>(std::clamp(x / static_cast<double>(std::max(1, ref_width_)), 0.0, 1.0));
        const float ny = static_cast<float>(std::clamp(y / static_cast<double>(std::max(1, ref_height_)), 0.0, 1.0));
        const auto pid = static_cast<std::uint32_t>(pointer_id);
        RoutedInputAction touch;
        touch.kind = RoutedInputAction::Kind::TouchMove;
        touch.abs_x = ax;
        touch.abs_y = ay;
        touch.pointer_id = pid;
        touch.norm_x = nx;
        touch.norm_y = ny;
        touch.packet = EncodeTouchPacket(TouchEventType::Move, pid, nx, ny, 0.5f);
        actions.push_back(std::move(touch));
        return actions;
    }

    if (fingers_.size() >= 2) {
        // Two-finger vertical drag -> scroll wheel.
        scroll_accum_ += (raw_dy * 0.5) * sensitivity_;
        constexpr double kScrollStep = 14.0;
        const int ticks = static_cast<int>(std::trunc(scroll_accum_ / kScrollStep));
        if (ticks != 0) {
            scroll_accum_ -= static_cast<double>(ticks) * kScrollStep;
            const auto scroll_val = static_cast<std::int16_t>(std::clamp(-ticks * 120, -32760, 32760));
            RoutedInputAction scroll;
            scroll.kind = RoutedInputAction::Kind::Scroll;
            scroll.scroll = scroll_val;
            scroll.packet = EncodeMouseScrollPacket(scroll_val);
            actions.push_back(std::move(scroll));
        }
        return actions;
    }

    const MouseDelta delta = ApplyArtemisTrackpad(mode_, raw_dx, raw_dy, dt, accum_, sensitivity_);
    if (delta.dx != 0 || delta.dy != 0) {
        RoutedInputAction move;
        move.kind = RoutedInputAction::Kind::RelativeMove;
        move.dx = delta.dx;
        move.dy = delta.dy;
        move.packet = EncodeMouseMovePacket(delta.dx, delta.dy);
        actions.push_back(std::move(move));
    }
    return actions;
}

std::vector<RoutedInputAction> TouchInputRouter::OnTouchUp(int pointer_id,
                                                           double x,
                                                           double y,
                                                           double timestamp_s) {
    std::vector<RoutedInputAction> actions;
    auto it = fingers_.find(pointer_id);
    if (it == fingers_.end()) {
        return actions;
    }
    const FingerState released = it->second;
    const double total_travel = released.travel + std::hypot(x - released.last_x, y - released.last_y);
    max_travel_in_gesture_ = std::max(max_travel_in_gesture_, total_travel);
    fingers_.erase(it);

    if (mode_ == TrackpadMode::Off) {
        const auto ax = static_cast<std::int16_t>(std::clamp(static_cast<int>(std::lround(x)), 0, ref_width_));
        const auto ay = static_cast<std::int16_t>(std::clamp(static_cast<int>(std::lround(y)), 0, ref_height_));
        const float nx = static_cast<float>(std::clamp(x / static_cast<double>(std::max(1, ref_width_)), 0.0, 1.0));
        const float ny = static_cast<float>(std::clamp(y / static_cast<double>(std::max(1, ref_height_)), 0.0, 1.0));
        const auto pid = static_cast<std::uint32_t>(pointer_id);
        RoutedInputAction touch;
        touch.kind = RoutedInputAction::Kind::TouchUp;
        touch.abs_x = ax;
        touch.abs_y = ay;
        touch.pointer_id = pid;
        touch.norm_x = nx;
        touch.norm_y = ny;
        touch.packet = EncodeTouchPacket(TouchEventType::Up, pid, nx, ny, 0.0f);
        actions.push_back(std::move(touch));
        return actions;
    }

    if (!fingers_.empty()) {
        return actions;
    }

    if (click_drag_active_) {
        click_drag_active_ = false;
        RoutedInputAction up;
        up.kind = RoutedInputAction::Kind::ButtonUp;
        up.button = 1;
        up.packet = EncodeMouseButtonPacket(1, false);
        actions.push_back(std::move(up));
        return actions;
    }

    const double duration = timestamp_s - gesture_start_time_;
    if (max_fingers_in_gesture_ == 1 && duration <= 0.25 && max_travel_in_gesture_ <= 12.0) {
        // Single-finger tap -> left click.
        RoutedInputAction down;
        down.kind = RoutedInputAction::Kind::ButtonDown;
        down.button = 1;
        down.packet = EncodeMouseButtonPacket(1, true);
        RoutedInputAction up;
        up.kind = RoutedInputAction::Kind::ButtonUp;
        up.button = 1;
        up.packet = EncodeMouseButtonPacket(1, false);
        actions.push_back(std::move(down));
        actions.push_back(std::move(up));

        has_last_tap_ = true;
        last_tap_time_ = timestamp_s;
        last_tap_x_ = x;
        last_tap_y_ = y;
    } else if (max_fingers_in_gesture_ == 2 && duration <= 0.30 && max_travel_in_gesture_ <= 16.0) {
        // Two-finger tap -> right click.
        RoutedInputAction down;
        down.kind = RoutedInputAction::Kind::ButtonDown;
        down.button = 3;
        down.packet = EncodeMouseButtonPacket(3, true);
        RoutedInputAction up;
        up.kind = RoutedInputAction::Kind::ButtonUp;
        up.button = 3;
        up.packet = EncodeMouseButtonPacket(3, false);
        actions.push_back(std::move(down));
        actions.push_back(std::move(up));
        has_last_tap_ = false;
    } else {
        has_last_tap_ = false;
    }
    return actions;
}

std::vector<RoutedInputAction> TouchInputRouter::OnTouchCancel(int pointer_id,
                                                               double x,
                                                               double y,
                                                               double timestamp_s) {
    if (mode_ != TrackpadMode::Off) {
        (void)x;
        (void)y;
        (void)timestamp_s;
        fingers_.erase(pointer_id);
        if (fingers_.empty()) {
            std::vector<RoutedInputAction> actions;
            if (click_drag_active_) {
                click_drag_active_ = false;
                RoutedInputAction up;
                up.kind = RoutedInputAction::Kind::ButtonUp;
                up.button = 1;
                up.packet = EncodeMouseButtonPacket(1, false);
                actions.push_back(std::move(up));
            }
            has_last_tap_ = false;
            return actions;
        }
        return {};
    }
    std::vector<RoutedInputAction> actions;
    if (fingers_.erase(pointer_id) == 0) {
        return actions;
    }
    const auto ax = static_cast<std::int16_t>(std::clamp(static_cast<int>(std::lround(x)), 0, ref_width_));
    const auto ay = static_cast<std::int16_t>(std::clamp(static_cast<int>(std::lround(y)), 0, ref_height_));
    const float nx = static_cast<float>(std::clamp(x / static_cast<double>(std::max(1, ref_width_)), 0.0, 1.0));
    const float ny = static_cast<float>(std::clamp(y / static_cast<double>(std::max(1, ref_height_)), 0.0, 1.0));
    const auto pid = static_cast<std::uint32_t>(pointer_id);
    RoutedInputAction cancel;
    cancel.kind = RoutedInputAction::Kind::TouchCancel;
    cancel.abs_x = ax;
    cancel.abs_y = ay;
    cancel.pointer_id = pid;
    cancel.norm_x = nx;
    cancel.norm_y = ny;
    cancel.packet = EncodeTouchPacket(TouchEventType::Cancel, pid, nx, ny, 0.0f);
    actions.push_back(std::move(cancel));
    return actions;
}

std::vector<RoutedInputAction> TouchInputRouter::CancelAllTouches() {
    std::vector<RoutedInputAction> actions;
    if (mode_ == TrackpadMode::Off && !fingers_.empty()) {
        fingers_.clear();
        RoutedInputAction cancel;
        cancel.kind = RoutedInputAction::Kind::TouchCancel;
        cancel.packet = EncodeTouchPacket(TouchEventType::CancelAll, 0, 0.0f, 0.0f, 0.0f);
        actions.push_back(std::move(cancel));
    } else {
        Reset();
    }
    return actions;
}

} // namespace den::streaming
