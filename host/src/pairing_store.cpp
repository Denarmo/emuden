// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "den/host/pairing_store.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <format>
#include <system_error>

#include "den/base/files.h"
#include "den/base/hash.h"
#include "den/base/json.h"
#include "den/platform/artemis_crypto.h"
#include "den/streaming/moonlight_protocol.h"

namespace den::host {

namespace {

std::int64_t UnixNow() {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::vector<std::uint8_t> Sha256Bytes(std::span<const std::uint8_t> data) {
    const std::string hex = Sha256Hex(data.data(), data.size());
    auto decoded = streaming::HexToBytes(hex);
    return decoded ? decoded.take() : std::vector<std::uint8_t>{};
}

std::string PairXml(int status_code, bool paired, std::string_view extra = {}) {
    return std::format(
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
        "<root status_code=\"{}\"><paired>{}</paired>{}</root>\n",
        status_code, paired ? 1 : 0, extra);
}

std::string PairErrorXml(std::string_view message) {
    return std::format(
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
        "<root status_code=\"400\" status_message=\"{}\"><paired>0</paired></root>\n",
        message);
}

} // namespace

PairingStore::PairingStore(std::filesystem::path host_dir) : host_dir_(std::move(host_dir)) {}

Status PairingStore::Initialize() {
    std::error_code ec;
    std::filesystem::create_directories(host_dir_, ec);

    const std::filesystem::path cert_path = host_dir_ / "server.pem";
    const std::filesystem::path key_path = host_dir_ / "server.key";

    auto cert = ReadTextFile(cert_path);
    auto key = ReadTextFile(key_path);
    bool valid = false;
    if (cert && key) {
        auto sig = pal::artemis::ExtractX509CertSignature(*cert);
        auto der = pal::artemis::PemToDer(*cert);
        if (sig && der) {
            identity_.cert_pem = *cert;
            identity_.key_pem = *key;
            identity_.cert_signature = sig.take();
            identity_.fingerprint_sha256 = Sha256Hex(der->data(), der->size());
            valid = true;
        }
    }
    if (!valid) {
        auto kp = pal::artemis::GenerateClientCertAndKey("EmuDEN Streaming Host");
        if (!kp) {
            return kp.status();
        }
        auto sig = pal::artemis::ExtractX509CertSignature(kp->cert_pem);
        if (!sig) {
            return sig.status();
        }
        identity_.cert_pem = kp->cert_pem;
        identity_.key_pem = kp->key_pem;
        identity_.fingerprint_sha256 = kp->cert_der_sha256;
        identity_.cert_signature = sig.take();
        (void)WriteFileAtomic(cert_path, identity_.cert_pem);
        (void)WriteFileAtomic(key_path, identity_.key_pem);
    }

    LoadPairedClients();
    return {};
}

void PairingStore::LoadPairedClients() {
    std::lock_guard lock(mutex_);
    clients_.clear();
    const auto text = ReadTextFile(host_dir_ / "paired_clients.json");
    if (!text) {
        return;
    }
    const auto parsed = ParseJson(*text);
    if (!parsed || parsed->kind != JsonValue::Kind::Object) {
        return;
    }
    const JsonValue* list = parsed->Find("clients");
    if (!list || list->kind != JsonValue::Kind::Array) {
        return;
    }
    for (const JsonValue& item : list->items) {
        if (item.kind != JsonValue::Kind::Object) {
            continue;
        }
        PairedClient c;
        c.unique_id = Trim(item.String("unique_id"));
        c.device_name = Trim(item.String("device_name"));
        c.cert_pem = item.String("cert_pem");
        c.fingerprint_sha256 = ToLower(Trim(item.String("fingerprint_sha256")));
        if (const JsonValue* t = item.Find("paired_at"); t && t->kind == JsonValue::Kind::Number) {
            c.paired_at = static_cast<std::int64_t>(t->number);
        }
        if (!c.unique_id.empty() && !c.fingerprint_sha256.empty()) {
            clients_.push_back(std::move(c));
        }
    }
}

void PairingStore::SavePairedClients() const {
    JsonValue list = JsonArray();
    list.items.reserve(clients_.size());
    for (const PairedClient& c : clients_) {
        list.items.push_back(JsonObject({
            {"unique_id", JsonString(c.unique_id)},
            {"device_name", JsonString(c.device_name)},
            {"cert_pem", JsonString(c.cert_pem)},
            {"fingerprint_sha256", JsonString(c.fingerprint_sha256)},
            {"paired_at", JsonNumber(static_cast<double>(c.paired_at))},
        }));
    }
    const JsonValue root = JsonObject({{"version", JsonNumber(1)}, {"clients", std::move(list)}});
    (void)WriteFileAtomic(host_dir_ / "paired_clients.json", WriteJson(root) + "\n");
}

bool PairingStore::IsClientPaired(std::string_view unique_id, std::string_view cert_fingerprint) const {
    std::lock_guard lock(mutex_);
    const std::string want_uid = Trim(unique_id);
    const std::string want_fp = ToLower(Trim(cert_fingerprint));
    for (const PairedClient& c : clients_) {
        if (!want_fp.empty() && c.fingerprint_sha256 == want_fp) {
            return true;
        }
        if (!want_uid.empty() && c.unique_id == want_uid) {
            return true;
        }
    }
    return false;
}

bool PairingStore::IsFingerprintTrusted(std::string_view cert_fingerprint) const {
    if (cert_fingerprint.empty()) {
        return false;
    }
    const std::string want = ToLower(Trim(cert_fingerprint));
    std::lock_guard lock(mutex_);
    for (const PairedClient& c : clients_) {
        if (c.fingerprint_sha256 == want) {
            return true;
        }
    }
    return false;
}

std::vector<PairedClient> PairingStore::PairedClients() const {
    std::lock_guard lock(mutex_);
    return clients_;
}

PendingPairStatus PairingStore::PendingStatus() const {
    std::lock_guard lock(mutex_);
    PendingPairStatus st;
    if (pending_ && !pending_->aborted && !pending_->pin_submitted) {
        st.active = true;
        st.unique_id = pending_->unique_id;
        st.client_address = pending_->client_address;
        st.started_at = pending_->started_at;
    }
    return st;
}

Status PairingStore::SubmitPin(std::string_view pin) {
    const std::string cleaned = Trim(pin);
    if (cleaned.size() != 4 || !std::all_of(cleaned.begin(), cleaned.end(), [](char c) { return c >= '0' && c <= '9'; })) {
        return Status::Fail("Pairing PIN must be a 4-digit number.");
    }
    std::lock_guard lock(mutex_);
    if (!pending_ || pending_->aborted) {
        return Status::Fail("No device is currently waiting for a pairing PIN.");
    }
    std::vector<std::uint8_t> salted = pending_->salt;
    salted.insert(salted.end(), cleaned.begin(), cleaned.end());
    const std::vector<std::uint8_t> hash = Sha256Bytes(salted);
    if (hash.size() < 16) {
        return Status::Fail("Failed computing pairing AES key.");
    }
    std::memcpy(pending_->aes_key.data(), hash.data(), 16);
    pending_->pin_submitted = true;
    cv_.notify_all();
    return {};
}

void PairingStore::CancelPendingPairing() {
    std::lock_guard lock(mutex_);
    if (pending_) {
        pending_->aborted = true;
    }
    cv_.notify_all();
}

std::string PairingStore::HandlePairRequest(const std::map<std::string, std::string>& params,
                                            std::string_view client_address,
                                            bool over_https_mtls,
                                            bool auto_approve_pin) {
    auto get = [&](std::string_view key) -> std::string {
        const auto it = params.find(std::string(key));
        return it != params.end() ? it->second : std::string();
    };
    const std::string phrase = ToLower(get("phrase"));
    const std::string unique_id = Trim(get("uniqueid"));

    // Stage 5 (HTTPS mTLS): phrase=pairchallenge
    if (phrase == "pairchallenge") {
        if (!over_https_mtls) {
            return PairErrorXml("Stage 5 pairchallenge requires HTTPS.");
        }
        std::lock_guard lock(mutex_);
        if (!pending_ || !pending_->stage4_done || (!unique_id.empty() && pending_->unique_id != unique_id)) {
            if (IsClientPaired(unique_id, {})) {
                return PairXml(200, true);
            }
            return PairErrorXml("No verified pairing session ready for stage 5.");
        }
        std::erase_if(clients_, [&](const PairedClient& c) {
            return c.unique_id == pending_->unique_id || c.fingerprint_sha256 == pending_->client_fingerprint;
        });
        PairedClient client;
        client.unique_id = pending_->unique_id;
        client.device_name = !pending_->device_name.empty() ? pending_->device_name : pending_->client_address;
        client.cert_pem = pending_->client_cert_pem;
        client.fingerprint_sha256 = pending_->client_fingerprint;
        client.paired_at = UnixNow();
        clients_.push_back(std::move(client));
        SavePairedClients();
        pending_.reset();
        return PairXml(200, true);
    }

    // Stage 1: getservercert (blocks until PIN submitted or 60s timeout)
    if (phrase == "getservercert") {
        const std::string cert_hex = get("clientcert");
        const std::string salt_hex = get("salt");
        auto cert_bytes = streaming::HexToBytes(cert_hex);
        auto salt_bytes = streaming::HexToBytes(salt_hex);
        if (!cert_bytes || cert_bytes->empty() || !salt_bytes || salt_bytes->size() != 16) {
            return PairErrorXml("Invalid clientcert or salt.");
        }
        const std::string client_pem(reinterpret_cast<const char*>(cert_bytes->data()), cert_bytes->size());
        auto client_sig = pal::artemis::ExtractX509CertSignature(client_pem);
        auto client_der = pal::artemis::PemToDer(client_pem);
        if (!client_sig || !client_der) {
            return PairErrorXml("Malformed client X.509 certificate.");
        }

        std::unique_lock lock(mutex_);
        if (pending_ && !pending_->aborted && (UnixNow() - pending_->started_at) < 60 &&
            pending_->unique_id != unique_id) {
            return PairErrorXml("Another device is currently pairing.");
        }
        PendingSession s;
        s.unique_id = unique_id;
        s.device_name = Trim(get("devicename"));
        s.client_address = std::string(client_address);
        s.client_cert_pem = client_pem;
        s.client_fingerprint = Sha256Hex(client_der->data(), client_der->size());
        s.client_cert_sig = client_sig.take();
        s.salt = salt_bytes.take();
        s.started_at = UnixNow();
        if (auto_approve_pin) {
            // Standard unattended pairing when user explicitly enabled auto_approve_lan_pin.
            std::vector<std::uint8_t> salted = s.salt;
            const std::string pin = "0000";
            salted.insert(salted.end(), pin.begin(), pin.end());
            const auto hash = Sha256Bytes(salted);
            if (hash.size() >= 16) {
                std::memcpy(s.aes_key.data(), hash.data(), 16);
                s.pin_submitted = true;
            }
        }
        pending_ = std::move(s);

        const bool ready = cv_.wait_for(lock, std::chrono::seconds(58), [&] {
            return !pending_ || pending_->aborted || pending_->pin_submitted;
        });
        if (!ready || !pending_ || pending_->aborted || !pending_->pin_submitted) {
            pending_.reset();
            return PairErrorXml("Pairing PIN entry timed out or was cancelled.");
        }

        const std::span<const std::uint8_t> cert_pem_bytes(
            reinterpret_cast<const std::uint8_t*>(identity_.cert_pem.data()), identity_.cert_pem.size());
        return PairXml(200, true, "<plaincert>" + streaming::BytesToHex(cert_pem_bytes) + "</plaincert>");
    }

    // Stage 2: clientchallenge
    if (const std::string ch_hex = get("clientchallenge"); !ch_hex.empty()) {
        auto enc_ch = streaming::HexToBytes(ch_hex);
        if (!enc_ch || enc_ch->empty() || (enc_ch->size() % 16) != 0) {
            return PairErrorXml("Invalid clientchallenge.");
        }
        std::lock_guard lock(mutex_);
        if (!pending_ || !pending_->pin_submitted || pending_->unique_id != unique_id) {
            return PairErrorXml("Unexpected Stage 2 challenge.");
        }
        auto client_ch = pal::artemis::Aes128EcbDecrypt(pending_->aes_key, *enc_ch);
        if (!client_ch || client_ch->size() < 16) {
            return PairErrorXml("Could not decrypt client challenge (wrong PIN).");
        }
        auto s_secret = pal::artemis::RandomBytes(16);
        auto s_chal = pal::artemis::RandomBytes(16);
        if (!s_secret || !s_chal) {
            return PairErrorXml("RNG failure.");
        }
        pending_->server_secret = s_secret.take();
        pending_->server_challenge = s_chal.take();

        std::vector<std::uint8_t> hash_in;
        hash_in.reserve(client_ch->size() + identity_.cert_signature.size() + pending_->server_secret.size());
        hash_in.insert(hash_in.end(), client_ch->begin(), client_ch->end());
        hash_in.insert(hash_in.end(), identity_.cert_signature.begin(), identity_.cert_signature.end());
        hash_in.insert(hash_in.end(), pending_->server_secret.begin(), pending_->server_secret.end());
        std::vector<std::uint8_t> resp_plain = Sha256Bytes(hash_in);
        resp_plain.insert(resp_plain.end(), pending_->server_challenge.begin(), pending_->server_challenge.end());
        auto enc_resp = pal::artemis::Aes128EcbEncrypt(pending_->aes_key, resp_plain);
        if (!enc_resp) {
            return PairErrorXml("AES encryption failed.");
        }
        pending_->stage2_done = true;
        return PairXml(200, true, "<challengeresponse>" + streaming::BytesToHex(*enc_resp) + "</challengeresponse>");
    }

    // Stage 3: serverchallengeresp
    if (const std::string sr_hex = get("serverchallengeresp"); !sr_hex.empty()) {
        auto enc_sr = streaming::HexToBytes(sr_hex);
        if (!enc_sr || enc_sr->empty() || (enc_sr->size() % 16) != 0) {
            return PairErrorXml("Invalid serverchallengeresp.");
        }
        std::lock_guard lock(mutex_);
        if (!pending_ || !pending_->stage2_done || pending_->unique_id != unique_id) {
            return PairErrorXml("Unexpected Stage 3 response.");
        }
        auto dec_sr = pal::artemis::Aes128EcbDecrypt(pending_->aes_key, *enc_sr);
        if (!dec_sr || dec_sr->size() < 32) {
            return PairErrorXml("Could not decrypt Stage 3 hash (wrong PIN).");
        }
        pending_->client_resp_hash.assign(dec_sr->begin(), dec_sr->begin() + 32);

        auto sig = pal::artemis::RsaSha256Sign(identity_.key_pem, pending_->server_secret);
        if (!sig) {
            return PairErrorXml("Server RSA sign failure.");
        }
        std::vector<std::uint8_t> secret_blob;
        secret_blob.reserve(pending_->server_secret.size() + sig->size());
        secret_blob.insert(secret_blob.end(), pending_->server_secret.begin(), pending_->server_secret.end());
        secret_blob.insert(secret_blob.end(), sig->begin(), sig->end());
        pending_->stage3_done = true;
        return PairXml(200, true, "<pairingsecret>" + streaming::BytesToHex(secret_blob) + "</pairingsecret>");
    }

    // Stage 4: clientpairingsecret
    if (const std::string cps_hex = get("clientpairingsecret"); !cps_hex.empty()) {
        auto blob = streaming::HexToBytes(cps_hex);
        if (!blob || blob->size() <= 16) {
            return PairErrorXml("Invalid clientpairingsecret.");
        }
        std::lock_guard lock(mutex_);
        if (!pending_ || !pending_->stage3_done || pending_->unique_id != unique_id) {
            return PairErrorXml("Unexpected Stage 4 pairing secret.");
        }
        const std::span<const std::uint8_t> client_secret(blob->data(), 16);
        const std::span<const std::uint8_t> client_sig(blob->data() + 16, blob->size() - 16);

        auto sig_ok = pal::artemis::RsaSha256VerifyCert(pending_->client_cert_pem, client_secret, client_sig);
        if (!sig_ok || !*sig_ok) {
            pending_.reset();
            return PairErrorXml("Client RSA signature verification failed.");
        }

        std::vector<std::uint8_t> hash_in;
        hash_in.reserve(pending_->server_challenge.size() + pending_->client_cert_sig.size() + client_secret.size());
        hash_in.insert(hash_in.end(), pending_->server_challenge.begin(), pending_->server_challenge.end());
        hash_in.insert(hash_in.end(), pending_->client_cert_sig.begin(), pending_->client_cert_sig.end());
        hash_in.insert(hash_in.end(), client_secret.begin(), client_secret.end());
        const std::vector<std::uint8_t> expected_hash = Sha256Bytes(hash_in);
        if (expected_hash != pending_->client_resp_hash) {
            pending_.reset();
            return PairErrorXml("Client pairing challenge hash mismatch.");
        }
        pending_->stage4_done = true;
        return PairXml(200, true);
    }

    return PairErrorXml("Unsupported /pair parameters.");
}

std::string PairingStore::HandleUnpair(std::string_view unique_id) {
    std::lock_guard lock(mutex_);
    const std::string uid = Trim(unique_id);
    if (pending_ && (uid.empty() || pending_->unique_id == uid)) {
        pending_->aborted = true;
        cv_.notify_all();
    }
    if (!uid.empty()) {
        const std::size_t before = clients_.size();
        std::erase_if(clients_, [&](const PairedClient& c) { return c.unique_id == uid; });
        if (clients_.size() != before) {
            SavePairedClients();
        }
    }
    return PairXml(200, false);
}

} // namespace den::host
