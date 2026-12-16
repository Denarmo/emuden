// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "den/base/result.h"

namespace den::host {

struct ServerIdentity {
    std::string cert_pem;
    std::string key_pem;
    std::string fingerprint_sha256;
    std::vector<std::uint8_t> cert_signature;
};

struct PairedClient {
    std::string unique_id;
    std::string device_name;
    std::string cert_pem;
    std::string fingerprint_sha256;
    std::int64_t paired_at = 0;
};

struct PendingPairStatus {
    bool active = false;
    std::string unique_id;
    std::string client_address;
    std::int64_t started_at = 0;
};

/// Manages the host's RSA-2048 X.509 identity, paired clients list, and the 5-stage
/// Moonlight/Sunshine/Apollo cryptographic pairing state machine.
class PairingStore {
public:
    explicit PairingStore(std::filesystem::path host_dir);

    Status Initialize();

    const ServerIdentity& Identity() const {
        return identity_;
    }

    bool IsClientPaired(std::string_view unique_id, std::string_view cert_fingerprint = {}) const;
    bool IsFingerprintTrusted(std::string_view cert_fingerprint) const;
    std::vector<PairedClient> PairedClients() const;
    PendingPairStatus PendingStatus() const;

    /// Approves the currently pending pairing request with the 4-digit PIN shown on the client.
    Status SubmitPin(std::string_view pin);

    /// Cancels any active pending pairing session (e.g., `/unpair` or shutdown).
    void CancelPendingPairing();

    /// Handles `/pair?...` HTTP stage 1..4 (and stage 5 when `over_https_mtls == true`).
    /// Returns an HTTP response XML body + HTTP status code (usually 200).
    std::string HandlePairRequest(const std::map<std::string, std::string>& params,
                                  std::string_view client_address,
                                  bool over_https_mtls,
                                  bool auto_approve_pin = false);

    /// Removes a paired client by `unique_id` and cancels any pending pairing for it.
    std::string HandleUnpair(std::string_view unique_id);

private:
    struct PendingSession {
        std::string unique_id;
        std::string device_name;
        std::string client_address;
        std::string client_cert_pem;
        std::string client_fingerprint;
        std::vector<std::uint8_t> client_cert_sig;
        std::vector<std::uint8_t> salt;
        std::array<std::uint8_t, 16> aes_key{};
        std::vector<std::uint8_t> server_secret;
        std::vector<std::uint8_t> server_challenge;
        std::vector<std::uint8_t> client_resp_hash;
        bool pin_submitted = false;
        bool stage2_done = false;
        bool stage3_done = false;
        bool stage4_done = false;
        bool aborted = false;
        std::int64_t started_at = 0;
    };

    void LoadPairedClients();
    void SavePairedClients() const;

    std::filesystem::path host_dir_;
    ServerIdentity identity_;

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::vector<PairedClient> clients_;
    std::optional<PendingSession> pending_;
};

} // namespace den::host
