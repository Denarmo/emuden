// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "den/streaming/types.h"

namespace den::host {

constexpr std::uint16_t kEmudenDiscoveryPort = 47968;
constexpr std::string_view kEmudenDiscoveryMagic = "EMUDEN_DISCOVER";
constexpr std::string_view kEmudenDiscoveryReplyPrefix = "EMUDEN_HOST_V1\n";

struct ServerInfoParams {
    std::string hostname;
    std::string unique_id;
    std::string mac = "02:00:00:00:00:01";
    std::uint16_t https_port = 47984;
    std::uint16_t rom_port = 47970;
    std::string local_ip = "127.0.0.1";
    int current_game_id = 0;
    bool paired = false;
    bool hw_av1 = false;
    bool hw_hevc = false;
    bool hdr = false;
    bool virtual_display_capable = false;
    std::string gpu_name;
    std::string optimal_summary;
    int max_fps = 120;
    bool auto_pair_lan = false;
    std::string host_version;
    int protocol_version = 1;
};

struct RtspAnnounceParams {
    int width = 1920;
    int height = 1080;
    int fps = 60;
    streaming::Codec codec = streaming::Codec::H264;
    int bitrate_kbps = 50000;
    int fec_percentage = 15;
    int audio_channels = 2;
    bool hdr = false;
    int packet_size = 1392;
};

struct RtspServerRequest {
    std::string method;
    std::string target;
    int cseq = 1;
    std::map<std::string, std::string> headers;
    std::string body;
};

/// Builds Sunshine/Apollo compatible `/serverinfo` XML with EmuDEN host & LAN ROM tags.
std::string BuildServerInfoXml(const ServerInfoParams& p);

/// Parses URL query string parameters (`key=val&...`, URL-decoded).
std::map<std::string, std::string> ParseQueryString(std::string_view query);

/// Builds mDNS response DNS packet advertising `_nvstream._tcp.local` and `_emuden-host._tcp.local`.
std::vector<std::uint8_t> BuildHostMdnsAnnouncement(std::string_view host_name,
                                                    std::uint32_t ipv4_host_order,
                                                    std::uint16_t http_port,
                                                    std::uint16_t https_port,
                                                    std::uint16_t rom_port,
                                                    bool virtual_display_capable,
                                                    std::uint16_t transaction_id = 0,
                                                    bool auto_pair_lan = true);

/// Checks whether a DNS query packet asks about `_nvstream._tcp` or `_emuden-host._tcp`.
bool IsRelevantMdnsQuery(std::span<const std::uint8_t> packet, std::uint16_t& out_tx_id);

/// Parses a single RTSP request from raw buffer (`false` if incomplete).
bool ParseRtspRequest(std::string_view raw, RtspServerRequest& out);

/// Parses RTSP `ANNOUNCE` SDP attributes sent by `BuildArtemisSdp`.
RtspAnnounceParams ParseAnnounceSdp(std::string_view sdp);

struct DisplayResolution {
    int width = 1920;
    int height = 1080;
};

/// Picks the virtual display size for a given stream transport resolution.
/// Sub-720p streams (such as 540p or 480p for Wi-Fi upscaling) run on a 1080p virtual
/// desktop so Windows UI and games stay readable, then GPU-downscale before encoding.
DisplayResolution ResolveVirtualDisplaySize(int stream_width, int stream_height);

/// Builds RTSP responses for OPTIONS, DESCRIBE, SETUP, ANNOUNCE, PLAY.
std::string BuildRtspOkResponse(int cseq,
                                const std::vector<std::pair<std::string, std::string>>& headers = {},
                                std::string_view body = {});

/// Builds the RTSP DESCRIBE SDP response describing video/audio payload formats & ports.
std::string BuildRtspDescribeSdp(std::uint16_t audio_port, std::uint16_t video_port);

/// Encodes ENet CONNECT reply (`VERIFY_CONNECT | ACKNOWLEDGE`, 48 bytes).
std::vector<std::uint8_t> BuildEnetVerifyConnectReply(std::uint16_t assigned_peer_id,
                                                      std::uint8_t incoming_session_id,
                                                      std::uint8_t outgoing_session_id,
                                                      std::uint16_t reliable_seq,
                                                      std::uint16_t sent_time_ms,
                                                      std::uint32_t connect_id = 0);

/// Encodes ENet ACKNOWLEDGE packet (12 bytes).
std::vector<std::uint8_t> BuildHostEnetAckPacket(std::uint16_t peer_id,
                                                 std::uint8_t session_id,
                                                 std::uint8_t channel_id,
                                                 std::uint16_t recv_reliable_seq,
                                                 std::uint16_t recv_sent_time,
                                                 std::uint16_t sent_time_ms);

/// Encodes ENet SEND_RELIABLE packet carrying encrypted control message.
std::vector<std::uint8_t> BuildHostEnetSendReliable(std::uint16_t peer_id,
                                                    std::uint8_t session_id,
                                                    std::uint8_t channel_id,
                                                    std::uint16_t reliable_seq,
                                                    std::uint16_t sent_time_ms,
                                                    std::span<const std::uint8_t> payload);

/// Encodes ENet DISCONNECT packet (12 bytes) to terminate a connected client peer.
std::vector<std::uint8_t> BuildHostEnetDisconnectPacket(std::uint16_t peer_id,
                                                        std::uint8_t session_id,
                                                        std::uint16_t reliable_seq,
                                                        std::uint16_t sent_time_ms);

} // namespace den::host
