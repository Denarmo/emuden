// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Platform-backed cryptographic and mutual-TLS primitives for Artemis / Moonlight / Sunshine / Apollo
// pairing and session control:
// - Real 2048-bit RSA keypair + self-signed X.509 v3 PEM certificate generation
// - Cryptographically secure random bytes
// - AES-128-ECB encryption & decryption (NoPadding)
// - RSASSA-PKCS1-v1_5 SHA-256 signing & SHA-256/SHA-1 X.509 certificate verification
// - Mutual-TLS HTTPS GET (with client cert/key authentication and optional server cert pinning)
// - Plain LAN HTTP GET (bypassing Android's WebView/HttpURLConnection cleartext block for port 47989)

#pragma once

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "den/base/result.h"
#include "den/platform/pal.h"

namespace den::pal::artemis {

struct ClientKeyPair {
    std::string cert_pem;        // Self-signed X.509 v3 PEM certificate
    std::string key_pem;         // PKCS#8 2048-bit RSA private key PEM
    std::string cert_der_sha256; // Lowercase hex SHA-256 of DER-encoded certificate
};

struct MutualTlsRequest {
    std::string url;
    std::string client_cert_pem;
    std::string client_key_pem;
    std::string pinned_server_cert_pem; // Optional: when non-empty, requires exact DER match
    int timeout_seconds = 15;
};

struct MutualTlsResponse {
    int status = 0;
    std::string body;
    std::string error;

    bool ok() const {
        return error.empty() && status >= 200 && status < 300;
    }
};

/// Generates a real 2048-bit RSA keypair and self-signed X.509 v3 PEM certificate.
Result<ClientKeyPair> GenerateClientCertAndKey(std::string_view common_name = "NVIDIA GameStream Client");

/// Returns `count` cryptographically secure random bytes.
Result<std::vector<std::uint8_t>> RandomBytes(std::size_t count);

/// AES-128-ECB encryption (no padding; `key.size() == 16`, `plaintext.size()` non-zero multiple of 16).
Result<std::vector<std::uint8_t>> Aes128EcbEncrypt(std::span<const std::uint8_t> key,
                                                   std::span<const std::uint8_t> plaintext);

/// AES-128-ECB decryption (no padding; `key.size() == 16`, `ciphertext.size()` non-zero multiple of 16).
Result<std::vector<std::uint8_t>> Aes128EcbDecrypt(std::span<const std::uint8_t> key,
                                                   std::span<const std::uint8_t> ciphertext);

/// Signs `data` using RSASSA-PKCS1-v1_5 + SHA-256 with the PEM private key (`key_pem`).
Result<std::vector<std::uint8_t>> RsaSha256Sign(std::string_view key_pem,
                                                std::span<const std::uint8_t> data);

/// Verifies an RSASSA-PKCS1-v1_5 + SHA-256 signature using the public key in `cert_pem`.
Result<bool> RsaSha256VerifyCert(std::string_view cert_pem,
                                 std::span<const std::uint8_t> data,
                                 std::span<const std::uint8_t> signature);

/// Verifies an RSASSA-PKCS1-v1_5 + SHA-1 signature using the public key in `cert_pem` (legacy GFE < gen 7).
Result<bool> RsaSha1VerifyCert(std::string_view cert_pem,
                               std::span<const std::uint8_t> data,
                               std::span<const std::uint8_t> signature);

/// Performs an HTTPS GET request authenticating with `client_cert_pem` + `client_key_pem` (mutual TLS)
/// and trusting the host's self-signed certificate (pinning when `pinned_server_cert_pem` is non-empty).
MutualTlsResponse MutualTlsHttpGet(const MutualTlsRequest& request);

/// Performs a plain HTTP GET to a Sunshine/Apollo pairing/serverinfo endpoint (uses a raw socket on
/// Android so LAN port 47989 pairing works despite cleartextTrafficPermitted="false" in network_security.xml).
HttpResponse PlainHttpGet(const std::string& url, int timeout_seconds = 10);

// --- Shared Base64 / PEM / ASN.1 DER utilities ----------------------------------------------

namespace detail {

inline std::string Base64Encode(std::span<const std::uint8_t> data, bool wrap_64 = true) {
    static constexpr char kTable[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((data.size() + 2) / 3 * 4 + (wrap_64 ? data.size() / 48 + 4 : 0));
    std::size_t col = 0;
    auto push = [&](char c) {
        out.push_back(c);
        if (wrap_64 && ++col == 64) {
            out.push_back('\n');
            col = 0;
        }
    };
    for (std::size_t i = 0; i < data.size(); i += 3) {
        const std::uint32_t b0 = data[i];
        const bool has1 = (i + 1) < data.size();
        const bool has2 = (i + 2) < data.size();
        const std::uint32_t b1 = has1 ? data[i + 1] : 0u;
        const std::uint32_t b2 = has2 ? data[i + 2] : 0u;
        const std::uint32_t triple = (b0 << 16) | (b1 << 8) | b2;
        push(kTable[(triple >> 18) & 0x3fu]);
        push(kTable[(triple >> 12) & 0x3fu]);
        push(has1 ? kTable[(triple >> 6) & 0x3fu] : '=');
        push(has2 ? kTable[triple & 0x3fu] : '=');
    }
    if (wrap_64 && !out.empty() && out.back() != '\n') {
        out.push_back('\n');
    }
    return out;
}

inline Result<std::vector<std::uint8_t>> Base64Decode(std::string_view text) {
    auto val = [](unsigned char c) -> int {
        if (c >= 'A' && c <= 'Z') {
            return c - 'A';
        }
        if (c >= 'a' && c <= 'z') {
            return c - 'a' + 26;
        }
        if (c >= '0' && c <= '9') {
            return c - '0' + 52;
        }
        if (c == '+') {
            return 62;
        }
        if (c == '/') {
            return 63;
        }
        return -1;
    };
    std::vector<std::uint8_t> out;
    out.reserve(text.size() * 3 / 4);
    std::uint32_t buf = 0;
    int bits = 0;
    for (const char ch : text) {
        const auto u = static_cast<unsigned char>(ch);
        if (u == ' ' || u == '\t' || u == '\r' || u == '\n') {
            continue;
        }
        if (u == '=') {
            break;
        }
        const int v = val(u);
        if (v < 0) {
            return Status::Fail("Invalid Base64 character in PEM block.");
        }
        buf = (buf << 6) | static_cast<std::uint32_t>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<std::uint8_t>((buf >> bits) & 0xffu));
        }
    }
    return out;
}

struct DerTlv {
    std::uint8_t tag = 0;
    std::span<const std::uint8_t> value;
};

inline bool ReadDerTlv(std::span<const std::uint8_t> data, std::size_t& offset, DerTlv& out) {
    if (offset + 2 > data.size()) {
        return false;
    }
    const std::uint8_t tag = data[offset++];
    const std::uint8_t first_len = data[offset++];
    std::size_t len = 0;
    if ((first_len & 0x80u) == 0) {
        len = first_len;
    } else {
        const std::size_t count = first_len & 0x7fu;
        if (count == 0 || count > 4 || offset + count > data.size()) {
            return false;
        }
        for (std::size_t i = 0; i < count; ++i) {
            len = (len << 8) | data[offset++];
        }
    }
    if (offset + len > data.size()) {
        return false;
    }
    out.tag = tag;
    out.value = data.subspan(offset, len);
    offset += len;
    return true;
}

inline void AppendDerLength(std::vector<std::uint8_t>& out, std::size_t len) {
    if (len < 0x80u) {
        out.push_back(static_cast<std::uint8_t>(len));
    } else if (len <= 0xffu) {
        out.push_back(0x81u);
        out.push_back(static_cast<std::uint8_t>(len));
    } else if (len <= 0xffffu) {
        out.push_back(0x82u);
        out.push_back(static_cast<std::uint8_t>((len >> 8) & 0xffu));
        out.push_back(static_cast<std::uint8_t>(len & 0xffu));
    } else {
        out.push_back(0x83u);
        out.push_back(static_cast<std::uint8_t>((len >> 16) & 0xffu));
        out.push_back(static_cast<std::uint8_t>((len >> 8) & 0xffu));
        out.push_back(static_cast<std::uint8_t>(len & 0xffu));
    }
}

inline std::vector<std::uint8_t> WrapDerTlv(std::uint8_t tag, std::span<const std::uint8_t> body) {
    std::vector<std::uint8_t> out;
    out.reserve(body.size() + 6);
    out.push_back(tag);
    AppendDerLength(out, body.size());
    out.insert(out.end(), body.begin(), body.end());
    return out;
}

inline std::vector<std::uint8_t> EncodeDerPositiveInteger(std::span<const std::uint8_t> raw) {
    std::size_t start = 0;
    while (start + 1 < raw.size() && raw[start] == 0x00u) {
        ++start;
    }
    std::vector<std::uint8_t> body;
    if (raw.empty()) {
        body.push_back(0x00u);
    } else {
        if ((raw[start] & 0x80u) != 0) {
            body.push_back(0x00u);
        }
        body.insert(body.end(), raw.begin() + static_cast<std::ptrdiff_t>(start), raw.end());
    }
    return WrapDerTlv(0x02u, body);
}

inline std::vector<std::uint8_t> EncodeDerBitString(std::span<const std::uint8_t> bytes) {
    std::vector<std::uint8_t> body;
    body.reserve(bytes.size() + 1);
    body.push_back(0x00u); // 0 unused bits
    body.insert(body.end(), bytes.begin(), bytes.end());
    return WrapDerTlv(0x03u, body);
}

inline std::vector<std::uint8_t> EncodeDerUtcOrGeneralizedTime(std::time_t unix_time) {
    std::tm utc{};
#ifdef _WIN32
    gmtime_s(&utc, &unix_time);
#else
    gmtime_r(&unix_time, &utc);
#endif
    const int year = utc.tm_year + 1900;
    char buf[32];
    std::uint8_t tag = 0x17u; // UTCTime
    int len = 0;
    if (year >= 1950 && year < 2050) {
        len = std::snprintf(buf, sizeof(buf), "%02d%02d%02d%02d%02d%02dZ", year % 100, utc.tm_mon + 1,
                            utc.tm_mday, utc.tm_hour, utc.tm_min, utc.tm_sec);
    } else {
        tag = 0x18u; // GeneralizedTime
        len = std::snprintf(buf, sizeof(buf), "%04d%02d%02d%02d%02d%02dZ", year, utc.tm_mon + 1,
                            utc.tm_mday, utc.tm_hour, utc.tm_min, utc.tm_sec);
    }
    if (len < 0) {
        len = 0;
    }
    return WrapDerTlv(tag, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(buf),
                                                         static_cast<std::size_t>(len)));
}

inline std::vector<std::uint8_t> BuildX509TbsCertificate(std::string_view common_name,
                                                         std::span<const std::uint8_t> serial_bytes,
                                                         std::span<const std::uint8_t> spki_der) {
    // AlgorithmIdentifier: sha256WithRSAEncryption (1.2.840.113549.1.1.11) + NULL
    static constexpr std::array<std::uint8_t, 15> kSha256WithRsaAlgId = {
        0x30, 0x0d, 0x06, 0x09, 0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01, 0x0b, 0x05, 0x00,
    };
    // version [0] EXPLICIT INTEGER 2 (X.509 v3)
    static constexpr std::array<std::uint8_t, 5> kVersionV3 = {0xa0, 0x03, 0x02, 0x01, 0x02};
    // OID id-at-commonName (2.5.4.3)
    static constexpr std::array<std::uint8_t, 5> kOidCommonName = {0x06, 0x03, 0x55, 0x04, 0x03};

    // Build Name ::= SEQUENCE { SET { SEQUENCE { OID(CN), UTF8String(cn) } } }
    std::string_view cn = common_name.empty() ? "NVIDIA GameStream Client" : common_name;
    const auto cn_str = WrapDerTlv(
        0x0cu, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(cn.data()), cn.size()));
    std::vector<std::uint8_t> atv_body;
    atv_body.insert(atv_body.end(), kOidCommonName.begin(), kOidCommonName.end());
    atv_body.insert(atv_body.end(), cn_str.begin(), cn_str.end());
    const auto rdn = WrapDerTlv(0x31u, WrapDerTlv(0x30u, atv_body));
    const auto name_seq = WrapDerTlv(0x30u, rdn);

    // Validity: [now - 1 day, now + 20 years]
    const std::time_t now = std::time(nullptr);
    const auto not_before = EncodeDerUtcOrGeneralizedTime(now - 86400);
    const auto not_after = EncodeDerUtcOrGeneralizedTime(now + 20LL * 365 * 86400);
    std::vector<std::uint8_t> validity_body;
    validity_body.insert(validity_body.end(), not_before.begin(), not_before.end());
    validity_body.insert(validity_body.end(), not_after.begin(), not_after.end());
    const auto validity = WrapDerTlv(0x30u, validity_body);

    const auto serial = EncodeDerPositiveInteger(serial_bytes);

    std::vector<std::uint8_t> tbs_body;
    tbs_body.reserve(spki_der.size() + 160);
    tbs_body.insert(tbs_body.end(), kVersionV3.begin(), kVersionV3.end());
    tbs_body.insert(tbs_body.end(), serial.begin(), serial.end());
    tbs_body.insert(tbs_body.end(), kSha256WithRsaAlgId.begin(), kSha256WithRsaAlgId.end());
    tbs_body.insert(tbs_body.end(), name_seq.begin(), name_seq.end()); // issuer
    tbs_body.insert(tbs_body.end(), validity.begin(), validity.end());
    tbs_body.insert(tbs_body.end(), name_seq.begin(), name_seq.end()); // subject
    tbs_body.insert(tbs_body.end(), spki_der.begin(), spki_der.end());
    return WrapDerTlv(0x30u, tbs_body);
}

inline std::vector<std::uint8_t> AssembleX509Certificate(std::span<const std::uint8_t> tbs_der,
                                                         std::span<const std::uint8_t> rsa_sha256_sig) {
    static constexpr std::array<std::uint8_t, 15> kSha256WithRsaAlgId = {
        0x30, 0x0d, 0x06, 0x09, 0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01, 0x0b, 0x05, 0x00,
    };
    const auto sig_bits = EncodeDerBitString(rsa_sha256_sig);
    std::vector<std::uint8_t> cert_body;
    cert_body.reserve(tbs_der.size() + kSha256WithRsaAlgId.size() + sig_bits.size());
    cert_body.insert(cert_body.end(), tbs_der.begin(), tbs_der.end());
    cert_body.insert(cert_body.end(), kSha256WithRsaAlgId.begin(), kSha256WithRsaAlgId.end());
    cert_body.insert(cert_body.end(), sig_bits.begin(), sig_bits.end());
    return WrapDerTlv(0x30u, cert_body);
}

} // namespace detail

/// Decodes the first PEM block into DER bytes.
inline Result<std::vector<std::uint8_t>> PemToDer(std::string_view pem) {
    const std::size_t begin = pem.find("-----BEGIN ");
    if (begin == std::string_view::npos) {
        return Status::Fail("Missing PEM BEGIN header.");
    }
    const std::size_t header_end = pem.find("-----", begin + 11);
    if (header_end == std::string_view::npos) {
        return Status::Fail("Malformed PEM BEGIN header.");
    }
    const std::size_t body_start = header_end + 5;
    const std::size_t end = pem.find("-----END ", body_start);
    if (end == std::string_view::npos) {
        return Status::Fail("Missing PEM END footer.");
    }
    auto decoded = detail::Base64Decode(pem.substr(body_start, end - body_start));
    if (!decoded) {
        return decoded.status();
    }
    if (decoded->empty()) {
        return Status::Fail("PEM block decoded to empty DER payload.");
    }
    return decoded;
}

/// Encodes DER bytes into PEM with the given label (e.g., "CERTIFICATE", "PRIVATE KEY").
inline std::string DerToPem(std::span<const std::uint8_t> der, std::string_view label) {
    std::string pem;
    pem.reserve(der.size() * 4 / 3 + label.size() * 2 + 64);
    pem += "-----BEGIN ";
    pem.append(label);
    pem += "-----\n";
    pem += detail::Base64Encode(der, true);
    pem += "-----END ";
    pem.append(label);
    pem += "-----\n";
    return pem;
}

/// Extracts the raw signature bytes (without the BIT STRING unused-bits octet) from an X.509 PEM certificate.
inline Result<std::vector<std::uint8_t>> ExtractX509CertSignature(std::string_view cert_pem) {
    auto der = PemToDer(cert_pem);
    if (!der) {
        return der.status();
    }
    std::size_t off = 0;
    detail::DerTlv outer;
    if (!detail::ReadDerTlv(*der, off, outer) || outer.tag != 0x30u) {
        return Status::Fail("X.509 certificate is not a valid ASN.1 SEQUENCE.");
    }
    std::size_t inner_off = 0;
    detail::DerTlv tbs, alg, sig;
    if (!detail::ReadDerTlv(outer.value, inner_off, tbs) || tbs.tag != 0x30u ||
        !detail::ReadDerTlv(outer.value, inner_off, alg) || alg.tag != 0x30u ||
        !detail::ReadDerTlv(outer.value, inner_off, sig) || sig.tag != 0x03u) {
        return Status::Fail("X.509 certificate missing signatureValue BIT STRING.");
    }
    if (sig.value.size() < 2 || sig.value[0] != 0x00u) {
        return Status::Fail("X.509 signatureValue BIT STRING is malformed.");
    }
    return std::vector<std::uint8_t>(sig.value.begin() + 1, sig.value.end());
}

} // namespace den::pal::artemis
