// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Moonlight / Sunshine / Apollo protocol layer for Artemis PC Streaming:
// - mDNS/UDP LAN discovery (_nvstream._tcp.local)
// - HTTP/HTTPS XML parsing (/serverinfo, /applist, /pair, /launch, /resume, /cancel)
// - 4-digit PIN pairing flow & Apollo dynamic virtual display parameters
// - RTSP session negotiation (OPTIONS, DESCRIBE, SETUP, ANNOUNCE + SDP, PLAY)
// - Input & control packet encoding (gamepad, dual triggers, rumble, keyboard, Artemis Natural trackpad)

#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "den/base/result.h"
#include "den/platform/artemis_crypto.h"
#include "den/platform/pal.h"
#include "den/streaming/types.h"

namespace den::streaming {

constexpr std::uint16_t kEmudenDiscoveryPort = 47968;

struct DiscoveredHost {
    std::string name;
    std::string address;
    std::uint16_t http_port = 47989;
    std::uint16_t https_port = 47984;
    std::string unique_id;
    bool is_apollo = false;
    bool is_emuden_host = false;
    std::uint16_t rom_port = 0;
    bool paired = false;
    bool auto_pair_lan = false;
    bool is_wan = false;
};

struct ServerInfo {
    int status_code = 0;
    std::string hostname;
    std::string unique_id;
    std::string mac;
    std::string app_version;
    std::string gfe_version;
    std::uint16_t https_port = 47984;
    std::uint32_t codec_mode_support = 0; // bitmask: HEVC / HDR / AV1
    int current_game_id = 0;
    bool paired = false;
    bool supports_hdr = false;
    bool supports_hevc = false;
    bool supports_av1 = false;
    bool supports_apollo_virtual_display = false;
    bool virtual_display_capable = false;
    bool virtual_display_driver_ready = false;
    bool is_emuden_host = false;
    std::uint16_t rom_port = 0;
    std::string gpu_name;
    std::string optimal_summary;
    int max_fps = 120;
    bool auto_pair_lan = false;
    std::string host_version;
    int protocol_version = 0;
};

struct PairResponse {
    int status_code = 0;
    bool paired = false;
    std::string plain_cert_hex;
    std::string challenge_response_hex;
    std::string server_secret_hex;
    std::string status_message;
};

struct LaunchResponse {
    int status_code = 0;
    bool game_session = false;
    std::string rtsp_session_url;
    std::string status_message;
};

struct ClientIdentity {
    std::string unique_id;
    std::string cert_pem;
    std::string key_pem;
    std::string fingerprint_sha256;
};

struct PairingTransport {
    std::function<pal::HttpResponse(const std::string& url, int timeout_seconds)> http_get;
    std::function<pal::artemis::MutualTlsResponse(const pal::artemis::MutualTlsRequest& req)> mtls_get;
};

struct PairResult {
    HostProfile host;
    std::vector<RemoteApp> apps;
    std::string server_cert_pem;
    bool already_paired = false;
};

using PairProgressCallback = std::function<void(int stage, std::string_view status_text)>;

// --- mDNS / LAN Discovery -------------------------------------------------------------------

/// Builds a DNS-SD query packet for a service name (default `_nvstream._tcp.local`).
std::vector<std::uint8_t> BuildMdnsNvStreamQuery(std::uint16_t transaction_id = 0);
std::vector<std::uint8_t> BuildMdnsServiceQuery(std::string_view service_name,
                                                std::uint16_t transaction_id = 0);

/// Parses an mDNS response packet and extracts any `_nvstream._tcp.local` hosts found.
std::vector<DiscoveredHost> ParseMdnsNvStreamResponse(std::span<const std::uint8_t> packet);

/// Parses a direct `EMUDEN_HOST_V1\n{...}` UDP discovery reply packet.
std::optional<DiscoveredHost> ParseEmudenDiscoveryResponse(std::span<const std::uint8_t> packet,
                                                           std::uint32_t sender_ip = 0);

/// Broadcasts mDNS queries on the LAN and collects responding Sunshine/Apollo/GFE hosts
/// up to `timeout_ms` (run on a worker thread / Job).
std::vector<DiscoveredHost> DiscoverLanHosts(int timeout_ms = 900);

// --- Moonlight / Sunshine / Apollo HTTP XML Protocol ----------------------------------------

Result<ServerInfo> ParseServerInfoXml(std::string_view xml);
Result<std::vector<RemoteApp>> ParseAppListXml(std::string_view xml);
Result<PairResponse> ParsePairResponseXml(std::string_view xml);
Result<LaunchResponse> ParseLaunchResponseXml(std::string_view xml);

/// Generates a random 4-digit pairing PIN ("0000" .. "9999").
std::string GeneratePairingPin();

/// Generates a real 2048-bit RSA + self-signed X.509 v3 PEM client identity for Moonlight/Apollo pairing.
ClientIdentity GenerateClientIdentity(std::string_view device_seed);

/// Loads or generates and persists a real RSA-2048 + X.509 v3 PEM client identity in `streaming_dir`
/// (`client.pem`, `client.key`, `unique_id.txt`), automatically replacing legacy/invalid certs.
Result<ClientIdentity> LoadOrCreateClientIdentity(const std::filesystem::path& streaming_dir);

/// Encodes raw bytes to lowercase hex / decodes case-insensitive hex to bytes.
std::string BytesToHex(std::span<const std::uint8_t> bytes);
Result<std::vector<std::uint8_t>> HexToBytes(std::string_view hex);

/// Computes the salted SHA-256 pairing challenge hash used in Moonlight/Sunshine/Apollo pairing.
std::string ComputePairingChallengeHash(std::string_view pin,
                                        std::string_view salt_hex,
                                        std::string_view client_secret_hex);

std::string BuildServerInfoUrl(const HostProfile& host, std::string_view client_unique_id);
std::string BuildAppListUrl(const HostProfile& host, std::string_view client_unique_id);
std::string BuildPairStageUrl(const HostProfile& host,
                              std::string_view client_unique_id,
                              std::string_view stage_params);
std::string BuildUnpairUrl(const HostProfile& host, std::string_view client_unique_id);

struct LaunchParams {
    int app_id = 0;
    ResolvedStreamProfile profile;
    std::string ri_key_hex;
    std::uint32_t ri_key_id = 0;
    bool local_audio_play_mode = false;
    bool sops = false;
    bool resume = false;
    int gamepad_mask = 1;
};

/// Builds a `/launch` or `/resume` URL using Apollo's camelCase query parameters
/// (`virtualDisplay=1`, `hdrMode`, `scaleFactor=100`, `sops=0`, `corever=0`, etc.).
std::string BuildLaunchUrl(const HostProfile& host,
                           std::string_view client_unique_id,
                           const LaunchParams& params);

std::string BuildCancelUrl(const HostProfile& host, std::string_view client_unique_id);

/// Sends `/launch` or `/resume` over mutual-TLS HTTPS and parses the RTSP session URL.
Result<LaunchResponse> LaunchStreamSession(const HostProfile& host,
                                           const ClientIdentity& identity,
                                           const LaunchParams& params,
                                           const PairingTransport* custom_transport = nullptr);

/// Resolves a target `app_id` against `apps` by preferring a case-insensitive match for
/// `preferred_title`, then `"Desktop"`, then the first app in `apps`. Returns 0 when empty.
int ResolveAppIdFromList(std::span<const RemoteApp> apps, std::string_view preferred_title);

/// Launches or resumes a stream session, automatically resolving `params.app_id == 0` or
/// recovering from 403/404/already-running errors via `/applist` and `/cancel`.
Result<LaunchResponse> LaunchOrResolveStreamSession(const HostProfile& host,
                                                    const ClientIdentity& identity,
                                                    LaunchParams& params,
                                                    std::string_view app_title,
                                                    int current_game_id = 0,
                                                    const PairingTransport* custom_transport = nullptr);

/// Sends `/cancel` over mutual-TLS HTTPS so Apollo terminates the session, removes the
/// virtual display, and restores the host's physical monitors.
Status CancelStreamSession(const HostProfile& host,
                           const ClientIdentity& identity,
                           const PairingTransport* custom_transport = nullptr);

/// Fetches and parses `/serverinfo` from a host (run on worker thread).
Result<ServerInfo> FetchServerInfo(const HostProfile& host, std::string_view client_unique_id);

/// Runs the complete 5-stage Moonlight / Sunshine / Apollo cryptographic PIN pairing handshake
/// and immediately fetches `/applist` over mutual-TLS on success. Sends `/unpair` on failure.
Result<PairResult> PairWithHost(const HostProfile& host,
                                const ClientIdentity& identity,
                                std::string_view pin,
                                PairProgressCallback progress = {},
                                const PairingTransport* custom_transport = nullptr);

/// Fetches `/applist` from a paired host over mutual-TLS HTTPS.
Result<std::vector<RemoteApp>> FetchAppList(const HostProfile& host,
                                            const ClientIdentity& identity,
                                            const PairingTransport* custom_transport = nullptr);

/// Fetches an app's cover art bytes from `/appasset` over mutual-TLS HTTPS.
Result<std::vector<std::uint8_t>> FetchAppAsset(const HostProfile& host,
                                               const ClientIdentity& identity,
                                               int app_id,
                                               const PairingTransport* custom_transport = nullptr);

/// Sends `/unpair` cleanup to a host.
void UnpairHost(const HostProfile& host,
                std::string_view client_unique_id,
                const PairingTransport* custom_transport = nullptr);

// --- RTSP Session Negotiation ---------------------------------------------------------------

struct RtspResponse {
    int status_code = 0;
    std::string reason;
    std::map<std::string, std::string> headers; // lower-case keys
    std::string body;
};

/// Builds an RTSP request (OPTIONS, DESCRIBE, SETUP, ANNOUNCE, PLAY) with optional SDP body.
std::string BuildRtspRequest(std::string_view method,
                             std::string_view target_url,
                             int cseq,
                             const std::vector<std::pair<std::string, std::string>>& extra_headers = {},
                             std::string_view body = {});

/// Parses an RTSP/1.0 response message.
Result<RtspResponse> ParseRtspResponse(std::string_view raw);

/// Generates the Moonlight/Artemis RTSP ANNOUNCE SDP payload describing codec, bitrate,
/// FEC percentage, HDR colorimetry, and client refresh rate.
std::string BuildArtemisSdp(const ResolvedStreamProfile& profile, std::string_view client_address);

// --- Input & Control Packet Encoding --------------------------------------------------------

struct GamepadInputState {
    std::uint16_t controller_number = 0;
    std::uint16_t active_gamepad_mask = 1;
    std::uint32_t button_flags = 0; // Moonlight NV button bitmask
    std::uint8_t left_trigger = 0;
    std::uint8_t right_trigger = 0;
    std::int16_t left_stick_x = 0;
    std::int16_t left_stick_y = 0;
    std::int16_t right_stick_x = 0;
    std::int16_t right_stick_y = 0;
};

struct RumbleEvent {
    std::uint16_t controller_number = 0;
    std::uint16_t low_freq_motor = 0;
    std::uint16_t high_freq_motor = 0;
};

struct TrackpadAccumulator {
    double rem_x = 0.0;
    double rem_y = 0.0;
};

struct MouseDelta {
    std::int16_t dx = 0;
    std::int16_t dy = 0;
};

/// Applies Artemis Natural velocity-curved trackpad acceleration, Direct 1:1 scaling, or Off.
MouseDelta ApplyArtemisTrackpad(TrackpadMode mode,
                                double raw_dx,
                                double raw_dy,
                                double dt_seconds,
                                TrackpadAccumulator& accum,
                                double sensitivity = 1.0);

/// Encodes Moonlight binary multi-controller input packet (type 0x0000000C).
std::vector<std::uint8_t> EncodeGamepadPacket(const GamepadInputState& state);

/// Encodes Moonlight relative mouse motion packet (type 0x00000007).
std::vector<std::uint8_t> EncodeMouseMovePacket(std::int16_t dx, std::int16_t dy);

/// Encodes Moonlight absolute mouse position packet (type 0x00000005).
std::vector<std::uint8_t> EncodeMouseAbsolutePacket(std::int16_t x,
                                                    std::int16_t y,
                                                    std::int16_t ref_width,
                                                    std::int16_t ref_height);

/// Encodes Moonlight mouse button press (0x00000008) / release (0x00000009).
/// `button`: 1 = left, 2 = middle, 3 = right.
std::vector<std::uint8_t> EncodeMouseButtonPacket(std::uint8_t button, bool pressed);

/// Encodes Moonlight vertical scroll wheel packet (type 0x0000000A).
std::vector<std::uint8_t> EncodeMouseScrollPacket(std::int16_t scroll_clicks);

/// Encodes Moonlight keyboard key event packet (0x00000003 down / 0x00000004 up).
std::vector<std::uint8_t> EncodeKeyboardPacket(std::uint16_t virtual_key, bool key_down, std::uint8_t modifiers);

/// Moonlight/Artemis native multi-touch event types (magic 0x55000001).
enum class TouchEventType : std::uint8_t {
    Hover = 0x00,
    Down = 0x01,
    Up = 0x02,
    Move = 0x03,
    Cancel = 0x04,
    ButtonOnly = 0x05,
    HoverLeave = 0x06,
    CancelAll = 0x07,
};

/// Encodes a 36-byte native multi-touch input packet (type 0x55000001).
std::vector<std::uint8_t> EncodeTouchPacket(TouchEventType event_type,
                                            std::uint32_t pointer_id,
                                            float norm_x,
                                            float norm_y,
                                            float pressure = 0.5f,
                                            float area_major = 0.0f,
                                            float area_minor = 0.0f,
                                            std::uint16_t rotation = 0xFFFFu);

/// Encodes a Moonlight UTF-8 text input packet (type 0x00000017). Returns empty for empty text.
std::vector<std::uint8_t> EncodeUtf8TextPacket(std::string_view utf8_text);

/// Host-to-client text-input focus state (control packet type 0x0E02).
struct TextInputFocusEvent {
    bool active = false;
    bool has_rect = false;
    bool is_password = false;
    bool user_triggered = false;
    std::uint16_t focus_seq = 0;
    float norm_left = 0.0f;
    float norm_top = 0.0f;
    float norm_right = 0.0f;
    float norm_bottom = 0.0f;
};

/// Encodes a 20-byte plaintext control packet (type 0x0E02) describing focused text input bounds.
std::vector<std::uint8_t> EncodeTextInputStatePacket(const TextInputFocusEvent& ev);

/// Decodes a host-to-client text-input focus control packet (type 0x0E02).
std::optional<TextInputFocusEvent> ParseTextInputStatePacket(std::span<const std::uint8_t> packet);

/// Decodes a host-to-client rumble control packet (type 0x0100).
std::optional<RumbleEvent> ParseRumblePacket(std::span<const std::uint8_t> packet);

// --- Touchscreen Input Router (Defaults to Trackpad Mode!) ----------------------------------

struct RoutedInputAction {
    enum class Kind {
        RelativeMove,
        AbsoluteMove,
        ButtonDown,
        ButtonUp,
        Scroll,
        TouchDown,
        TouchMove,
        TouchUp,
        TouchCancel,
    };
    Kind kind = Kind::RelativeMove;
    std::int16_t dx = 0;
    std::int16_t dy = 0;
    std::int16_t abs_x = 0;
    std::int16_t abs_y = 0;
    std::uint8_t button = 1; // 1 = left, 2 = middle, 3 = right
    std::int16_t scroll = 0;
    std::uint32_t pointer_id = 0;
    float norm_x = 0.0f;
    float norm_y = 0.0f;
    std::vector<std::uint8_t> packet;
};

/// Routes touchscreen gestures to PC mouse input. Defaults to Trackpad mode (`TrackpadMode::Natural`):
/// - Single-finger drag: relative cursor movement via `ApplyArtemisTrackpad`
/// - Single-finger tap: left click
/// - Tap-then-drag: left-button click-and-drag
/// - Two-finger tap: right click
/// - Two-finger vertical drag: scroll wheel
/// Switching to `TrackpadMode::Off` routes native multi-touch packets (`EncodeTouchPacket`).
class TouchInputRouter {
public:
    explicit TouchInputRouter(TrackpadMode mode = TrackpadMode::Natural,
                              double sensitivity = 1.0,
                              int reference_width = 1920,
                              int reference_height = 1080);

    void SetMode(TrackpadMode mode);
    TrackpadMode Mode() const {
        return mode_;
    }
    bool IsTrackpadMode() const {
        return mode_ != TrackpadMode::Off;
    }
    void SetSensitivity(double sensitivity);
    void SetReferenceSize(int width, int height);

    std::vector<RoutedInputAction> OnTouchDown(int pointer_id, double x, double y, double timestamp_s);
    std::vector<RoutedInputAction> OnTouchMove(int pointer_id, double x, double y, double timestamp_s);
    std::vector<RoutedInputAction> OnTouchUp(int pointer_id, double x, double y, double timestamp_s);
    std::vector<RoutedInputAction> OnTouchCancel(int pointer_id, double x, double y, double timestamp_s);
    std::vector<RoutedInputAction> CancelAllTouches();
    void Reset();

private:
    struct FingerState {
        double start_x = 0.0;
        double start_y = 0.0;
        double last_x = 0.0;
        double last_y = 0.0;
        double down_time = 0.0;
        double last_time = 0.0;
        double travel = 0.0;
    };

    TrackpadMode mode_ = TrackpadMode::Natural;
    double sensitivity_ = 1.0;
    int ref_width_ = 1920;
    int ref_height_ = 1080;
    TrackpadAccumulator accum_;
    std::map<int, FingerState> fingers_;
    int max_fingers_in_gesture_ = 0;
    double max_travel_in_gesture_ = 0.0;
    double gesture_start_time_ = 0.0;
    double scroll_accum_ = 0.0;
    bool click_drag_active_ = false;
    bool has_last_tap_ = false;
    double last_tap_time_ = 0.0;
    double last_tap_x_ = 0.0;
    double last_tap_y_ = 0.0;
};

} // namespace den::streaming
