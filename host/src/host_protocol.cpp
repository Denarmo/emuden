// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "den/host/host_protocol.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <format>

#include "den/base/files.h"

namespace den::host {

namespace {

std::string XmlEsc(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (const char c : s) {
        switch (c) {
        case '&':
            out += "&amp;";
            break;
        case '<':
            out += "&lt;";
            break;
        case '>':
            out += "&gt;";
            break;
        case '"':
            out += "&quot;";
            break;
        default:
            out.push_back(c);
            break;
        }
    }
    return out;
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

void AppendDnsPtr(std::vector<std::uint8_t>& out, std::string_view service, std::string_view instance) {
    AppendDnsName(out, service);
    AppendBe16(out, 12);     // PTR
    AppendBe16(out, 0x0001); // IN
    AppendBe32(out, 120);    // TTL
    std::vector<std::uint8_t> rdata;
    AppendDnsName(rdata, instance);
    AppendBe16(out, static_cast<std::uint16_t>(rdata.size()));
    out.insert(out.end(), rdata.begin(), rdata.end());
}

void AppendDnsSrv(std::vector<std::uint8_t>& out,
                  std::string_view instance,
                  std::uint16_t port,
                  std::string_view target_host) {
    AppendDnsName(out, instance);
    AppendBe16(out, 33);     // SRV
    AppendBe16(out, 0x8001); // cache flush + IN
    AppendBe32(out, 120);
    std::vector<std::uint8_t> rdata;
    AppendBe16(rdata, 0);
    AppendBe16(rdata, 0);
    AppendBe16(rdata, port);
    AppendDnsName(rdata, target_host);
    AppendBe16(out, static_cast<std::uint16_t>(rdata.size()));
    out.insert(out.end(), rdata.begin(), rdata.end());
}

void AppendDnsTxt(std::vector<std::uint8_t>& out,
                  std::string_view instance,
                  const std::vector<std::string>& kvs) {
    AppendDnsName(out, instance);
    AppendBe16(out, 16);     // TXT
    AppendBe16(out, 0x8001); // cache flush + IN
    AppendBe32(out, 120);
    std::vector<std::uint8_t> rdata;
    for (const std::string& kv : kvs) {
        const std::size_t n = std::min<std::size_t>(kv.size(), 255);
        rdata.push_back(static_cast<std::uint8_t>(n));
        rdata.insert(rdata.end(), kv.begin(), kv.begin() + static_cast<std::ptrdiff_t>(n));
    }
    if (rdata.empty()) {
        rdata.push_back(0);
    }
    AppendBe16(out, static_cast<std::uint16_t>(rdata.size()));
    out.insert(out.end(), rdata.begin(), rdata.end());
}

void AppendDnsA(std::vector<std::uint8_t>& out, std::string_view host, std::uint32_t ipv4_host_order) {
    AppendDnsName(out, host);
    AppendBe16(out, 1);      // A
    AppendBe16(out, 0x8001); // cache flush + IN
    AppendBe32(out, 120);
    AppendBe16(out, 4);
    AppendBe32(out, ipv4_host_order);
}

std::string SanitizeMdnsLabel(std::string_view s) {
    std::string out;
    for (const char c : s) {
        const auto u = static_cast<unsigned char>(c);
        if (std::isalnum(u) || c == '-' || c == '_') {
            out.push_back(c);
        } else if (c == ' ') {
            out.push_back('-');
        }
    }
    return out.empty() ? std::string("EmuDEN-PC") : out;
}

std::string ToUpperAscii(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    }
    return out;
}

std::string UrlDecode(std::string_view in) {
    auto hex = [](char c) -> int {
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
    std::string out;
    out.reserve(in.size());
    for (std::size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '%' && i + 2 < in.size()) {
            const int hi = hex(in[i + 1]);
            const int lo = hex(in[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        } else if (in[i] == '+') {
            out.push_back(' ');
            continue;
        }
        out.push_back(in[i]);
    }
    return out;
}

} // namespace

std::string BuildServerInfoXml(const ServerInfoParams& p) {
    // Moonlight codec support bitmask:
    // 0x0100 = HEVC, 0x0200 = HEVC 10-bit, 0x10000 = AV1, 0x20000 = AV1 10-bit
    std::uint32_t codec_mask = 0x01u;
    if (p.hw_hevc) {
        codec_mask |= 0x0100u;
        if (p.hdr) {
            codec_mask |= 0x0200u;
        }
    }
    if (p.hw_av1) {
        codec_mask |= 0x10000u;
        if (p.hdr) {
            codec_mask |= 0x20000u;
        }
    }

    return std::format(
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
        "<root status_code=\"200\">\n"
        "  <hostname>{}</hostname>\n"
        "  <appversion>7.1.450.0</appversion>\n"
        "  <GfeVersion>3.23.0.74</GfeVersion>\n"
        "  <uniqueid>{}</uniqueid>\n"
        "  <HttpsPort>{}</HttpsPort>\n"
        "  <ExternalPort>{}</ExternalPort>\n"
        "  <mac>{}</mac>\n"
        "  <LocalIP>{}</LocalIP>\n"
        "  <MaxLumaPixelsHEVC>1869449984</MaxLumaPixelsHEVC>\n"
        "  <ServerCodecModeSupport>{}</ServerCodecModeSupport>\n"
        "  <SupportedDisplayMode>\n"
        "    <DisplayMode><Width>1920</Width><Height>1080</Height><RefreshRate>{}</RefreshRate></DisplayMode>\n"
        "    <DisplayMode><Width>2560</Width><Height>1440</Height><RefreshRate>{}</RefreshRate></DisplayMode>\n"
        "    <DisplayMode><Width>3840</Width><Height>2160</Height><RefreshRate>60</RefreshRate></DisplayMode>\n"
        "  </SupportedDisplayMode>\n"
        "  <PairStatus>{}</PairStatus>\n"
        "  <currentgame>{}</currentgame>\n"
        "  <state>{}</state>\n"
        "  <VirtualDisplay>{}</VirtualDisplay>\n"
        "  <VirtualDisplayCapable>{}</VirtualDisplayCapable>\n"
        "  <VirtualDisplayDriverReady>{}</VirtualDisplayDriverReady>\n"
        "  <EmuDENHost>1</EmuDENHost>\n"
        "  <EmuDENRomPort>{}</EmuDENRomPort>\n"
        "  <EmuDENGpu>{}</EmuDENGpu>\n"
        "  <EmuDENOptimalSummary>{}</EmuDENOptimalSummary>\n"
        "  <EmuDENMaxFps>{}</EmuDENMaxFps>\n"
        "  <EmuDENAutoPairLan>{}</EmuDENAutoPairLan>\n"
        "  <EmuDENVersion>{}</EmuDENVersion>\n"
        "  <EmuDENProtocolVersion>{}</EmuDENProtocolVersion>\n"
        "</root>\n",
        XmlEsc(p.hostname),
        XmlEsc(p.unique_id),
        p.https_port,
        p.https_port,
        XmlEsc(p.mac),
        XmlEsc(p.local_ip),
        codec_mask,
        p.max_fps,
        p.max_fps,
        p.paired ? 1 : 0,
        p.current_game_id,
        p.current_game_id != 0 ? "SUNSHINE_SERVER_BUSY" : "SUNSHINE_SERVER_FREE",
        p.virtual_display_capable ? 1 : 0,
        p.virtual_display_capable ? 1 : 0,
        p.virtual_display_capable ? 1 : 0,
        p.rom_port,
        XmlEsc(p.gpu_name),
        XmlEsc(p.optimal_summary),
        p.max_fps,
        p.auto_pair_lan ? 1 : 0,
        XmlEsc(p.host_version),
        p.protocol_version);
}

std::map<std::string, std::string> ParseQueryString(std::string_view query) {
    std::map<std::string, std::string> out;
    std::size_t pos = 0;
    while (pos < query.size()) {
        std::size_t amp = query.find('&', pos);
        if (amp == std::string_view::npos) {
            amp = query.size();
        }
        const std::string_view pair = query.substr(pos, amp - pos);
        const std::size_t eq = pair.find('=');
        if (eq != std::string_view::npos) {
            const std::string key = UrlDecode(pair.substr(0, eq));
            const std::string val = UrlDecode(pair.substr(eq + 1));
            out[key] = val;
        }
        pos = amp + 1;
    }
    return out;
}

std::vector<std::uint8_t> BuildHostMdnsAnnouncement(std::string_view host_name,
                                                    std::uint32_t ipv4_host_order,
                                                    std::uint16_t http_port,
                                                    std::uint16_t https_port,
                                                    std::uint16_t rom_port,
                                                    bool virtual_display_capable,
                                                    std::uint16_t transaction_id,
                                                    bool auto_pair_lan) {
    const std::string label = SanitizeMdnsLabel(host_name);
    const std::string target_host = label + ".local";
    const std::string nv_instance = label + "._nvstream._tcp.local";
    const std::string den_instance = label + "._emuden-host._tcp.local";

    const std::vector<std::string> txt = {
        "emuden_host=1",
        virtual_display_capable ? "apollo=1" : "apollo=0",
        virtual_display_capable ? "virtual_display=1" : "virtual_display=0",
        auto_pair_lan ? "auto_pair_lan=1" : "auto_pair_lan=0",
        std::format("http_port={}", http_port),
        std::format("https_port={}", https_port),
        std::format("rom_port={}", rom_port),
    };

    std::vector<std::uint8_t> pkt;
    pkt.reserve(384);
    AppendBe16(pkt, transaction_id);
    AppendBe16(pkt, 0x8400); // Standard DNS Response, Authoritative
    AppendBe16(pkt, 0);      // QDCOUNT
    AppendBe16(pkt, 7);      // ANCOUNT
    AppendBe16(pkt, 0);      // NSCOUNT
    AppendBe16(pkt, 0);      // ARCOUNT

    AppendDnsPtr(pkt, "_nvstream._tcp.local", nv_instance);
    AppendDnsSrv(pkt, nv_instance, http_port, target_host);
    AppendDnsTxt(pkt, nv_instance, txt);

    AppendDnsPtr(pkt, "_emuden-host._tcp.local", den_instance);
    AppendDnsSrv(pkt, den_instance, rom_port > 0 ? rom_port : http_port, target_host);
    AppendDnsTxt(pkt, den_instance, txt);

    AppendDnsA(pkt, target_host, ipv4_host_order);
    return pkt;
}

bool IsRelevantMdnsQuery(std::span<const std::uint8_t> packet, std::uint16_t& out_tx_id) {
    if (packet.size() < 12) {
        return false;
    }
    const std::uint16_t flags = static_cast<std::uint16_t>((packet[2] << 8) | packet[3]);
    if ((flags & 0x8000u) != 0) {
        return false; // Response, not a query
    }
    out_tx_id = static_cast<std::uint16_t>((packet[0] << 8) | packet[1]);
    const std::string_view ascii(reinterpret_cast<const char*>(packet.data()), packet.size());
    return ascii.find("_nvstream") != std::string_view::npos ||
           ascii.find("_emuden-host") != std::string_view::npos;
}

bool ParseRtspRequest(std::string_view raw, RtspServerRequest& out) {
    const std::size_t hdr_end = raw.find("\r\n\r\n");
    if (hdr_end == std::string_view::npos) {
        return false;
    }
    const std::string_view header_block = raw.substr(0, hdr_end);
    const std::size_t line_end = header_block.find("\r\n");
    const std::string_view first =
        line_end == std::string_view::npos ? header_block : header_block.substr(0, line_end);
    const std::size_t sp1 = first.find(' ');
    const std::size_t sp2 = sp1 == std::string_view::npos ? std::string_view::npos : first.find(' ', sp1 + 1);
    if (sp1 == std::string_view::npos || sp2 == std::string_view::npos) {
        return false;
    }
    out = {};
    out.method = ToUpperAscii(Trim(first.substr(0, sp1)));
    out.target = Trim(first.substr(sp1 + 1, sp2 - sp1 - 1));

    int content_length = 0;
    std::size_t pos = line_end == std::string_view::npos ? header_block.size() : line_end + 2;
    while (pos < header_block.size()) {
        std::size_t next = header_block.find("\r\n", pos);
        if (next == std::string_view::npos) {
            next = header_block.size();
        }
        const std::string_view line = header_block.substr(pos, next - pos);
        if (const std::size_t colon = line.find(':'); colon != std::string_view::npos) {
            const std::string k = ToLower(Trim(line.substr(0, colon)));
            const std::string v = Trim(line.substr(colon + 1));
            if (k == "cseq") {
                out.cseq = std::max(1, std::atoi(v.c_str()));
            } else if (k == "content-length") {
                content_length = std::max(0, std::atoi(v.c_str()));
            }
            out.headers[k] = v;
        }
        pos = next + 2;
    }

    const std::size_t body_off = hdr_end + 4;
    if (raw.size() - body_off < static_cast<std::size_t>(content_length)) {
        return false;
    }
    out.body = std::string(raw.substr(body_off, static_cast<std::size_t>(content_length)));
    return true;
}

RtspAnnounceParams ParseAnnounceSdp(std::string_view sdp) {
    RtspAnnounceParams out;
    std::size_t pos = 0;
    while (pos < sdp.size()) {
        std::size_t eol = sdp.find('\n', pos);
        if (eol == std::string_view::npos) {
            eol = sdp.size();
        }
        std::string_view line = sdp.substr(pos, eol - pos);
        if (!line.empty() && line.back() == '\r') {
            line.remove_suffix(1);
        }
        pos = eol + 1;
        if (!line.starts_with("a=")) {
            continue;
        }
        const std::string_view kv = line.substr(2);
        const std::size_t colon = kv.find(':');
        if (colon == std::string_view::npos) {
            continue;
        }
        const std::string_view key = kv.substr(0, colon);
        const std::string val(Trim(kv.substr(colon + 1)));
        const int num = std::atoi(val.c_str());

        if (key == "x-nv-video[0].clientViewportWd" && num >= 320) {
            out.width = std::clamp(num, 320, 7680);
        } else if (key == "x-nv-video[0].clientViewportHt" && num >= 240) {
            out.height = std::clamp(num, 240, 4320);
        } else if (key == "x-nv-video[0].maxFPS" && num >= 24) {
            out.fps = std::clamp(num, 24, 240);
        } else if (key == "x-nv-video[0].packetSize" && num >= 512) {
            out.packet_size = std::clamp(num, 512, 1450);
        } else if (key == "x-nv-video[0].dynamicRangeMode") {
            out.hdr = (num == 1);
        } else if (key == "x-nv-vqos[0].bitStreamFormat") {
            if (num == 3) {
                out.codec = streaming::Codec::DenWave;
            } else if (num == 2) {
                out.codec = streaming::Codec::Av1;
            } else if (num == 1) {
                out.codec = streaming::Codec::Hevc;
            } else {
                out.codec = streaming::Codec::H264;
            }
        } else if ((key == "x-nv-vqos[0].bw.maximumBitrateKbps" || key == "x-ml-video.configuredBitrateKbps") &&
                   num > 0) {
            out.bitrate_kbps = std::clamp(num, 1000, 250000);
        } else if (key == "x-nv-vqos[0].fec.repairPercent") {
            out.fec_percentage = std::clamp(num, 0, 50);
        } else if (key == "x-nv-audio.surround.numChannels" && num > 0) {
            out.audio_channels = std::clamp(num, 1, 8);
        }
    }
    return out;
}

DisplayResolution ResolveVirtualDisplaySize(int stream_width, int stream_height) {
    const int sw = std::clamp(stream_width, 320, 7680);
    const int sh = std::clamp(stream_height, 240, 4320);
    if (sh >= 720) {
        return {sw, sh};
    }
    const int vd_h = 1080;
    const double aspect = static_cast<double>(sw) / static_cast<double>(sh);
    int vd_w = static_cast<int>(std::lround(static_cast<double>(vd_h) * aspect));
    vd_w = (vd_w + 1) & ~1;
    if (std::abs(vd_w - 1920) <= 8) {
        vd_w = 1920;
    }
    vd_w = std::clamp(vd_w, 1280, 3840);
    return {vd_w, vd_h};
}

std::string BuildRtspOkResponse(int cseq,
                                const std::vector<std::pair<std::string, std::string>>& headers,
                                std::string_view body) {
    std::string out = std::format("RTSP/1.0 200 OK\r\nCSeq: {}\r\n", cseq);
    for (const auto& [k, v] : headers) {
        out += k + ": " + v + "\r\n";
    }
    if (!body.empty()) {
        out += std::format("Content-Type: application/sdp\r\nContent-Length: {}\r\n", body.size());
    }
    out += "\r\n";
    out.append(body);
    return out;
}

std::string BuildRtspDescribeSdp(std::uint16_t audio_port, std::uint16_t video_port) {
    return std::format(
        "v=0\r\n"
        "o=- 0 0 IN IP4 0.0.0.0\r\n"
        "s=EmuDEN Host Stream\r\n"
        "t=0 0\r\n"
        "m=video {} RTP/AVP 96\r\n"
        "a=rtpmap:96 H264/90000\r\n"
        "m=audio {} RTP/AVP 97\r\n"
        "a=rtpmap:97 opus/48000/2\r\n"
        "a=fmtp:97 x-ss-general.featureFlags=135\r\n",
        video_port, audio_port);
}

std::vector<std::uint8_t> BuildEnetVerifyConnectReply(std::uint16_t assigned_peer_id,
                                                      std::uint8_t incoming_session_id,
                                                      std::uint8_t outgoing_session_id,
                                                      std::uint16_t reliable_seq,
                                                      std::uint16_t sent_time_ms,
                                                      std::uint32_t connect_id) {
    // 48-byte ENet VERIFY_CONNECT packet (matched by ParseEnetVerifyConnect in stream_session.cpp).
    std::vector<std::uint8_t> pkt(48, 0);
    pkt[0] = 0x80u; // peerID=0 (connecting peer) + SENT_TIME flag
    pkt[1] = 0x00u;
    pkt[2] = static_cast<std::uint8_t>((sent_time_ms >> 8) & 0xFFu);
    pkt[3] = static_cast<std::uint8_t>(sent_time_ms & 0xFFu);
    pkt[4] = 0x83u; // ENET_PROTOCOL_COMMAND_VERIFY_CONNECT (3) | ACKNOWLEDGE (0x80)
    pkt[5] = 0xFFu; // channelID = 255
    pkt[6] = static_cast<std::uint8_t>((reliable_seq >> 8) & 0xFFu);
    pkt[7] = static_cast<std::uint8_t>(reliable_seq & 0xFFu);
    pkt[8] = static_cast<std::uint8_t>((assigned_peer_id >> 8) & 0xFFu);
    pkt[9] = static_cast<std::uint8_t>(assigned_peer_id & 0xFFu);
    pkt[10] = incoming_session_id;
    pkt[11] = outgoing_session_id;
    // mtu = 1400
    pkt[12] = 0x00; pkt[13] = 0x00; pkt[14] = 0x05; pkt[15] = 0x78;
    // windowSize = 32768
    pkt[16] = 0x00; pkt[17] = 0x00; pkt[18] = 0x80; pkt[19] = 0x00;
    // channelCount = 4
    pkt[20] = 0x00; pkt[21] = 0x00; pkt[22] = 0x00; pkt[23] = 0x04;
    // connectID at cmd[40..43] -> pkt[44..47]
    pkt[44] = static_cast<std::uint8_t>((connect_id >> 24) & 0xFFu);
    pkt[45] = static_cast<std::uint8_t>((connect_id >> 16) & 0xFFu);
    pkt[46] = static_cast<std::uint8_t>((connect_id >> 8) & 0xFFu);
    pkt[47] = static_cast<std::uint8_t>(connect_id & 0xFFu);
    return pkt;
}

std::vector<std::uint8_t> BuildHostEnetAckPacket(std::uint16_t peer_id,
                                                 std::uint8_t session_id,
                                                 std::uint8_t channel_id,
                                                 std::uint16_t recv_reliable_seq,
                                                 std::uint16_t recv_sent_time,
                                                 std::uint16_t sent_time_ms) {
    std::vector<std::uint8_t> pkt;
    pkt.reserve(12);
    const std::uint16_t hdr = static_cast<std::uint16_t>(
        0x8000u | ((static_cast<std::uint16_t>(session_id) & 0x03u) << 12) | (peer_id & 0x0FFFu));
    AppendBe16(pkt, hdr);
    AppendBe16(pkt, sent_time_ms);
    pkt.push_back(0x01u); // ENET_PROTOCOL_COMMAND_ACKNOWLEDGE
    pkt.push_back(channel_id);
    AppendBe16(pkt, 0);
    AppendBe16(pkt, recv_reliable_seq);
    AppendBe16(pkt, recv_sent_time);
    return pkt;
}

std::vector<std::uint8_t> BuildHostEnetSendReliable(std::uint16_t peer_id,
                                                    std::uint8_t session_id,
                                                    std::uint8_t channel_id,
                                                    std::uint16_t reliable_seq,
                                                    std::uint16_t sent_time_ms,
                                                    std::span<const std::uint8_t> payload) {
    std::vector<std::uint8_t> pkt;
    pkt.reserve(10 + payload.size());
    const std::uint16_t hdr = static_cast<std::uint16_t>(
        0x8000u | ((static_cast<std::uint16_t>(session_id) & 0x03u) << 12) | (peer_id & 0x0FFFu));
    AppendBe16(pkt, hdr);
    AppendBe16(pkt, sent_time_ms);
    pkt.push_back(0x86u); // SEND_RELIABLE | ACKNOWLEDGE
    pkt.push_back(channel_id);
    AppendBe16(pkt, reliable_seq);
    AppendBe16(pkt, static_cast<std::uint16_t>(payload.size()));
    pkt.insert(pkt.end(), payload.begin(), payload.end());
    return pkt;
}

std::vector<std::uint8_t> BuildHostEnetDisconnectPacket(std::uint16_t peer_id,
                                                        std::uint8_t session_id,
                                                        std::uint16_t reliable_seq,
                                                        std::uint16_t sent_time_ms) {
    std::vector<std::uint8_t> pkt;
    pkt.reserve(12);
    const std::uint16_t hdr = static_cast<std::uint16_t>(
        0x8000u | ((static_cast<std::uint16_t>(session_id) & 0x03u) << 12) | (peer_id & 0x0FFFu));
    AppendBe16(pkt, hdr);
    AppendBe16(pkt, sent_time_ms);
    pkt.push_back(0x84u); // ENET_PROTOCOL_COMMAND_DISCONNECT (4) | ACKNOWLEDGE (0x80)
    pkt.push_back(0xFFu); // channelID = 255
    AppendBe16(pkt, reliable_seq);
    AppendBe32(pkt, 0u);
    return pkt;
}

} // namespace den::host
