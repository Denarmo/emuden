// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Live Moonlight / Sunshine / Apollo streaming engine:
// - Mutual-TLS /serverinfo + /launch (or /resume) + /cancel (virtual display & monitor restore)
// - RTSP session negotiation (OPTIONS, DESCRIBE, SETUP audio/video/control, ANNOUNCE, PLAY)
// - UDP SS_PING keepalives, Apollo/Moonlight video depacketization + nanors GF(256) FEC recovery
// - Minimal ENet v1.3 reliable UDP control client + AES-128-GCM Sunshine control framing
// - Hardware video decode (AMediaCodec / Windows MF) + Opus audio decode + SDL3 playback

#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "den/base/result.h"
#include "den/platform/media_decode.h"
#include "den/platform/net.h"
#include "den/streaming/fec.h"
#include "den/streaming/moonlight_protocol.h"
#include "den/streaming/types.h"

namespace den::streaming {

// --- Wire Protocol Helpers (exposed for deterministic unit tests) ----------------------------

/// NIST SP 800-38D AES-128-GCM authenticated encryption (supports 12-byte and 16-byte IVs).
bool Aes128GcmEncrypt(std::span<const std::uint8_t> key16,
                      std::span<const std::uint8_t> iv,
                      std::span<const std::uint8_t> plaintext,
                      std::array<std::uint8_t, 16>& out_tag,
                      std::vector<std::uint8_t>& out_ciphertext);

bool Aes128GcmDecrypt(std::span<const std::uint8_t> key16,
                      std::span<const std::uint8_t> iv,
                      std::span<const std::uint8_t> ciphertext,
                      std::span<const std::uint8_t> tag16,
                      std::vector<std::uint8_t>& out_plaintext);

/// Builds a 20-byte Sunshine/Apollo UDP SS_PING packet (16B ASCII payload + BE32 seq),
/// or a 4-byte legacy "PING" packet if `ping_payload_16` is empty.
std::vector<std::uint8_t> BuildSsPingPacket(std::string_view ping_payload_16, std::uint32_t sequence_number);

/// Executes one stateless RTSP/1.0 transaction over a fresh TCP connection (as required by
/// Apollo/Sunshine, which closes the TCP socket after each RTSP response).
Result<RtspResponse> SendRtspTransaction(const std::string& host,
                                         std::uint16_t port,
                                         std::string_view request,
                                         int timeout_ms = 10000);

/// Builds an encrypted Sunshine control packet (`0x0001` + LE length + LE seq + 16B GCM tag +
/// AES-128-GCM(control_header_v2 + payload)).
std::vector<std::uint8_t> BuildEncryptedControlMessage(std::span<const std::uint8_t> key16,
                                                       std::uint32_t seq,
                                                       std::uint16_t ptype,
                                                       std::span<const std::uint8_t> payload,
                                                       bool enc_v2 = false);

// Minimal ENet v1.3 client wire framing
std::vector<std::uint8_t> BuildEnetConnectPacket(std::uint32_t connect_id,
                                                 std::uint32_t connect_data,
                                                 std::uint16_t sent_time_ms,
                                                 std::uint16_t outgoing_peer_id = 0);

struct EnetVerifyConnectInfo {
    std::uint16_t server_peer_id = 0;
    std::uint8_t incoming_session_id = 0;
    std::uint8_t outgoing_session_id = 0;
    std::uint16_t reliable_seq = 0;
    std::uint16_t header_sent_time = 0;
    std::uint32_t connect_id = 0;
};

bool ParseEnetVerifyConnect(std::span<const std::uint8_t> datagram, EnetVerifyConnectInfo& out);

std::vector<std::uint8_t> BuildEnetAckPacket(std::uint16_t server_peer_id,
                                             std::uint8_t outgoing_session_id,
                                             std::uint8_t channel_id,
                                             std::uint16_t recv_reliable_seq,
                                             std::uint16_t recv_sent_time,
                                             std::uint16_t sent_time_ms);

std::vector<std::uint8_t> BuildEnetSendReliablePacket(std::uint16_t server_peer_id,
                                                      std::uint8_t outgoing_session_id,
                                                      std::uint8_t channel_id,
                                                      std::uint16_t reliable_seq,
                                                      std::uint16_t sent_time_ms,
                                                      std::span<const std::uint8_t> data);

std::vector<std::uint8_t> BuildEnetPingPacket(std::uint16_t server_peer_id,
                                              std::uint8_t outgoing_session_id,
                                              std::uint16_t reliable_seq,
                                              std::uint16_t sent_time_ms);

std::vector<std::uint8_t> BuildEnetDisconnectPacket(std::uint16_t server_peer_id,
                                                    std::uint8_t outgoing_session_id,
                                                    std::uint16_t reliable_seq,
                                                    std::uint16_t sent_time_ms);

// Apollo/Moonlight video packet + frame header parsing + nanors GF(256) FEC
struct ParsedVideoPacket {
    std::uint16_t rtp_sequence = 0;
    std::uint32_t rtp_timestamp_90khz = 0;
    std::size_t rtp_header_size = 16;
    std::uint32_t stream_packet_index = 0;
    std::uint32_t frame_index = 0;
    std::uint8_t flags = 0;
    std::uint8_t extra_flags = 0;
    std::uint8_t fec_block_index = 0;
    std::uint8_t fec_block_count = 1;
    std::uint16_t fec_shard_index = 0;
    std::uint16_t fec_data_shards = 1;
    std::uint16_t fec_parity_shards = 0;
    std::uint8_t fec_percentage = 0;
    std::span<const std::uint8_t> raw_shard;
    std::span<const std::uint8_t> payload;
};

struct ParsedFrameHeader {
    std::uint8_t header_type = 0;
    std::uint16_t processing_latency_tenth_ms = 0;
    std::uint8_t frame_type = 1; // 1=P, 2=IDR, 4=intra-refresh, 5=RFI-P
    std::uint16_t last_payload_len = 0;
    std::size_t header_size = 8;
};

bool ParseApolloVideoPacket(std::span<const std::uint8_t> datagram, ParsedVideoPacket& out);
bool ParseApolloFrameHeader(std::span<const std::uint8_t> payload,
                            ParsedFrameHeader& out,
                            int app_version_minor = 450);

// nanors GF(256) parity encode/decode lives in den/streaming/fec.h.

struct DepacketizedFrame {
    std::uint32_t frame_index = 0;
    std::uint64_t timestamp_us = 0;
    std::uint16_t host_latency_tenth_ms = 0;
    bool is_idr = false;
    bool recovered_via_fec = false;
    int recovered_shards = 0;
    std::vector<std::uint8_t> bitstream;
};

enum class DecoderRecoveryAction {
    None,
    FlushAndRequestIdr,
    RecreateDecoderAndRequestIdr,
};

/// Detects when a hardware decoder keeps accepting frames (`input_accepted == true`) without
/// producing any decoded pictures (for example after a broken AV1/HEVC reference chain).
class DecoderStallWatchdog {
public:
    void Reset(double now_s);
    void OnFrameSubmitted(double now_s);
    void OnFrameDecoded(double now_s);
    DecoderRecoveryAction CheckStall(double now_s);

private:
    int submitted_since_output_ = 0;
    int consecutive_recoveries_ = 0;
    double last_output_s_ = -1.0;
    double last_recovery_s_ = -1.0;
};

struct DepacketizerStats {
    std::uint64_t packets_received = 0;
    std::uint64_t packets_recovered_fec = 0;
    std::uint64_t frames_completed = 0;
    std::uint64_t frames_dropped = 0;
};

class ApolloVideoDepacketizer {
public:
    explicit ApolloVideoDepacketizer(Codec codec = Codec::H264, std::uint32_t max_reorder_frames = 2);

    void SetCodec(Codec codec);
    void Reset();
    /// Places the depacketizer into IDR-recovery mode, suppressing delta/P-frames until a valid IDR arrives.
    void RequestRecovery();
    bool WaitingForIdr() const {
        return waiting_for_idr_;
    }

    /// Pushes one raw UDP video datagram; emits any newly completed frames and sets
    /// `out_needs_idr` when an unrecoverable frame drop occurs.
    std::vector<DepacketizedFrame> PushDatagram(std::span<const std::uint8_t> datagram,
                                                bool& out_needs_idr);

    const DepacketizerStats& Stats() const {
        return stats_;
    }

private:
    struct BlockSlot {
        std::uint16_t data_count = 0;
        std::uint16_t parity_count = 0;
        std::size_t rtp_header_size = 16;
        std::size_t max_shard_size = 0;
        std::vector<std::vector<std::uint8_t>> data_shards;
        std::vector<bool> data_present;
        std::vector<std::vector<std::uint8_t>> parity_shards;
        std::vector<bool> parity_present;
        std::size_t data_received = 0;
        std::size_t parity_received = 0;
        bool completed = false;
        bool recovered = false;
        int recovered_count = 0;
    };

    struct FrameAssembly {
        std::uint32_t frame_index = 0;
        std::uint64_t timestamp_us = 0;
        std::uint8_t block_count = 1;
        std::map<std::uint8_t, BlockSlot> blocks;
    };

    bool TryCompleteBlock(BlockSlot& blk);
    bool TryEmitFrame(FrameAssembly& fa, DepacketizedFrame& out);

    Codec codec_ = Codec::H264;
    std::uint32_t max_reorder_frames_ = 2;
    bool waiting_for_idr_ = true;
    bool has_last_emitted_ = false;
    std::uint32_t last_emitted_frame_ = 0;
    std::uint32_t highest_frame_seen_ = 0;
    std::map<std::uint32_t, FrameAssembly> frames_;
    DepacketizerStats stats_;
};

// --- Live Streaming Session ------------------------------------------------------------------

enum class StreamState {
    Idle,
    Connecting,
    Streaming,
    Stopping,
    Disconnected,
    Failed,
};

struct StreamSessionConfig {
    HostProfile host;
    int app_id = 0;
    std::string app_title = "Desktop";
    std::filesystem::path streaming_dir;
    ClientCapabilities client_caps;
    StreamSettings settings;
    bool local_audio_play_mode = false;
    double keepalive_timeout_seconds = 6.0;
    const PairingTransport* custom_transport = nullptr;
    std::function<void(std::uint16_t controller, std::uint16_t low_freq, std::uint16_t high_freq)> on_rumble;
};

struct StreamStats {
    StreamState state = StreamState::Idle;
    std::string status_text;
    std::string error;
    Codec codec = Codec::H264;
    int width = 0;
    int height = 0;
    int target_fps = 60;
    double presented_fps = 0.0;
    double frame_time_ms = 0.0;
    double rtt_ms = 0.0;
    double decode_ms = 0.0;
    double net_to_glass_ms = 0.0;
    int bitrate_kbps = 0;
    int fec_percentage = 0;
    double packet_loss_pct = 0.0;
    std::uint64_t frames_decoded = 0;
    std::uint64_t frames_dropped = 0;
    std::uint64_t packets_recovered_fec = 0;
    std::string decoder_backend;
    bool virtual_display_active = false;
    bool is_emuden_host = false;
    FramePacingMode frame_pacing = FramePacingMode::WarpLowLatency;
};

/// Extracts optional `X-EmuDEN-Host-IP` / `X-EmuDEN-Host-Port` WAN NAT punch headers from an
/// RTSP `SETUP` response, falling back to `fallback_ip` / `fallback_port` when absent.
void ParseRtspPunchEndpoint(const RtspResponse& resp,
                            std::string_view fallback_ip,
                            std::uint16_t fallback_port,
                            std::string& out_ip,
                            std::uint16_t& out_port);

class StreamSession {
public:
    StreamSession() = default;
    ~StreamSession();

    StreamSession(const StreamSession&) = delete;
    StreamSession& operator=(const StreamSession&) = delete;

    /// Begins async connection (/serverinfo -> /launch -> RTSP -> UDP + ENet -> A/V threads).
    void Start(const StreamSessionConfig& config);

    /// Stops all threads, sends ENet DISCONNECT, and invokes mutual-TLS /cancel so Apollo
    /// removes its virtual display and restores physical monitors. Safe & idempotent.
    void Stop();

    StreamState State() const;
    StreamStats Stats() const;

    /// Copies the newest decoded video frame if its sequence number is greater than `in_out_seq`.
    bool TakeLatestFrame(std::uint64_t& in_out_seq, pal::media::DecodedVideoFrame& out_frame);

    /// Queues an encoded Moonlight input packet (type 0x0206 wrapper is added automatically).
    void SendInputPacket(std::span<const std::uint8_t> input_payload);
    void SendGamepad(const GamepadInputState& state);
    void SendUtf8Text(std::string_view utf8_text);
    void SendKeyTap(std::uint16_t virtual_key, std::uint8_t modifiers = 0);
    void SendAltF4();
    TextInputFocusEvent LatestTextInputState() const;
    void SetBitrateOverrideKbps(int kbps);
    void SetFramePacingMode(FramePacingMode mode);
    void SetRemoteCursorVisible(bool visible);
    /// Suspends decode/audio and keepalive timeouts while keeping control and UDP pings alive
    /// (e.g., when a handheld screen turns off). Resuming resets timers and requests an IDR frame.
    void SetSuspended(bool suspended);
    bool Suspended() const {
        return suspended_.load(std::memory_order_acquire);
    }
    void RequestIdrFrame();

private:
    void RunSession(StreamSessionConfig config);
    void SetStatus(StreamState state, std::string status_text, std::string error = {});
    void ControlLoop(std::string host_address,
                     std::uint16_t control_port,
                     std::uint32_t connect_data,
                     std::array<std::uint8_t, 16> ri_key,
                     std::unique_ptr<pal::net::UdpSocket> prebound_sock,
                     bool bridged_udp_punch,
                     std::string punch_target_ip,
                     std::uint16_t punch_target_port = 0);
    void VideoLoop(std::string host_address,
                   std::uint16_t video_port,
                   std::string ping_payload,
                   ResolvedStreamProfile profile,
                   std::unique_ptr<pal::net::UdpSocket> prebound_sock,
                   bool bridged_udp_punch,
                   std::string punch_target_ip,
                   std::uint16_t punch_target_port = 0);
    void VideoDecodeLoop(ResolvedStreamProfile profile);
    void AudioLoop(std::string host_address,
                   std::uint16_t audio_port,
                   std::string ping_payload,
                   int channels,
                   std::unique_ptr<pal::net::UdpSocket> prebound_sock,
                   bool bridged_udp_punch,
                   std::string punch_target_ip,
                   std::uint16_t punch_target_port = 0);

    mutable std::mutex state_mu_;
    StreamStats stats_;
    TextInputFocusEvent latest_text_input_state_;

    std::atomic<bool> stop_requested_{false};
    std::atomic<bool> suspended_{false};
    std::atomic<bool> resume_idr_pending_{false};
    std::atomic<bool> idr_requested_{false};
    std::atomic<bool> alt_f4_requested_{false};
    std::atomic<bool> bitrate_update_pending_{false};
    std::atomic<bool> remote_cursor_visible_{true};
    std::atomic<bool> cursor_vis_update_pending_{false};
    std::atomic<int> bitrate_override_kbps_{0};
    std::atomic<int> initial_bitrate_kbps_{0};
    std::atomic<int> target_fps_{60};
    std::atomic<bool> is_emuden_host_{false};
    std::atomic<FramePacingMode> frame_pacing_mode_{FramePacingMode::WarpLowLatency};
    double last_frame_take_s_ = -1.0;
    std::atomic<bool> decoder_recovery_requested_{false};
    std::atomic<bool> launch_attempted_{false};
    std::atomic<bool> session_launched_{false};
    std::atomic<bool> cancelled_{false};
    std::atomic<bool> connection_lost_{false};
    std::atomic<double> keepalive_timeout_s_{6.0};
    std::atomic<double> last_peer_rx_s_{0.0};

    HostProfile active_host_;
    ClientIdentity active_identity_;
    const PairingTransport* custom_transport_ = nullptr;
    std::function<void(std::uint16_t controller, std::uint16_t low_freq, std::uint16_t high_freq)> on_rumble_;

    std::thread startup_thread_;
    std::thread control_thread_;
    std::thread video_thread_;
    std::thread video_decode_thread_;
    std::thread audio_thread_;

    std::mutex input_mu_;
    std::deque<std::vector<std::uint8_t>> input_queue_;

    std::mutex video_queue_mu_;
    std::condition_variable video_queue_cv_;
    std::deque<DepacketizedFrame> video_frame_queue_;

    std::mutex frame_mu_;
    pal::media::DecodedVideoFrame latest_frame_;
    std::uint64_t latest_frame_seq_ = 0;
    bool latest_frame_ready_ = false;

    std::mutex stop_mu_;
};

} // namespace den::streaming
