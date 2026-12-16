// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Windows implementation of Artemis pairing crypto & mutual-TLS HTTP using native CNG
// (bcrypt.lib, ncrypt.lib), CryptoAPI (crypt32.lib), and WinHTTP (winhttp.lib).

#include "den/platform/artemis_crypto.h"

#include <windows.h>
#include <bcrypt.h>
#include <ncrypt.h>
#include <wincrypt.h>
#include <winhttp.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <format>
#include <vector>

#include "den/base/hash.h"

#ifndef NT_SUCCESS
#define NT_SUCCESS(Status) (((NTSTATUS)(Status)) >= 0)
#endif

namespace den::pal::artemis {

namespace {

struct AlgHandle {
    BCRYPT_ALG_HANDLE h = nullptr;
    ~AlgHandle() {
        if (h) {
            BCryptCloseAlgorithmProvider(h, 0);
        }
    }
};

struct KeyHandle {
    BCRYPT_KEY_HANDLE h = nullptr;
    ~KeyHandle() {
        if (h) {
            BCryptDestroyKey(h);
        }
    }
};

struct HashHandle {
    BCRYPT_HASH_HANDLE h = nullptr;
    ~HashHandle() {
        if (h) {
            BCryptDestroyHash(h);
        }
    }
};

struct NCryptProvHandle {
    NCRYPT_PROV_HANDLE h = 0;
    ~NCryptProvHandle() {
        if (h) {
            NCryptFreeObject(h);
        }
    }
};

struct NCryptKeyHandle {
    NCRYPT_KEY_HANDLE h = 0;
    ~NCryptKeyHandle() {
        if (h) {
            NCryptFreeObject(h);
        }
    }
};

struct PersistedNCryptKeyGuard {
    NCRYPT_KEY_HANDLE h = 0;
    ~PersistedNCryptKeyGuard() {
        if (h) {
            NCryptDeleteKey(h, 0);
        }
    }
};

struct CertHandle {
    PCCERT_CONTEXT ctx = nullptr;
    ~CertHandle() {
        if (ctx) {
            CertFreeCertificateContext(ctx);
        }
    }
};

struct HttpHandle {
    HINTERNET h = nullptr;
    ~HttpHandle() {
        if (h) {
            WinHttpCloseHandle(h);
        }
    }
};

std::wstring Widen(std::string_view text) {
    if (text.empty()) {
        return {};
    }
    const int size = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    std::wstring out(static_cast<std::size_t>(size), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size);
    return out;
}

std::vector<std::uint8_t> StripLeadingZero(std::span<const std::uint8_t> bytes) {
    std::size_t pos = 0;
    while (pos + 1 < bytes.size() && bytes[pos] == 0x00u) {
        ++pos;
    }
    return std::vector<std::uint8_t>(bytes.begin() + static_cast<std::ptrdiff_t>(pos), bytes.end());
}

Result<std::vector<std::uint8_t>> HashWithCng(LPCWSTR alg_id, std::span<const std::uint8_t> data) {
    AlgHandle alg;
    NTSTATUS st = BCryptOpenAlgorithmProvider(&alg.h, alg_id, nullptr, 0);
    if (!NT_SUCCESS(st)) {
        return Status::Fail("BCryptOpenAlgorithmProvider failed for hash.");
    }
    DWORD hash_len = 0;
    DWORD cb = 0;
    st = BCryptGetProperty(alg.h, BCRYPT_HASH_LENGTH, reinterpret_cast<PUCHAR>(&hash_len), sizeof(hash_len), &cb, 0);
    if (!NT_SUCCESS(st) || hash_len == 0) {
        return Status::Fail("BCryptGetProperty(BCRYPT_HASH_LENGTH) failed.");
    }
    HashHandle hash;
    st = BCryptCreateHash(alg.h, &hash.h, nullptr, 0, nullptr, 0, 0);
    if (!NT_SUCCESS(st)) {
        return Status::Fail("BCryptCreateHash failed.");
    }
    if (!data.empty()) {
        st = BCryptHashData(hash.h, const_cast<PUCHAR>(data.data()), static_cast<ULONG>(data.size()), 0);
        if (!NT_SUCCESS(st)) {
            return Status::Fail("BCryptHashData failed.");
        }
    }
    std::vector<std::uint8_t> digest(hash_len);
    st = BCryptFinishHash(hash.h, digest.data(), hash_len, 0);
    if (!NT_SUCCESS(st)) {
        return Status::Fail("BCryptFinishHash failed.");
    }
    return digest;
}

struct RsaPrivateComponents {
    std::vector<std::uint8_t> n;
    std::vector<std::uint8_t> e;
    std::vector<std::uint8_t> p;
    std::vector<std::uint8_t> q;
};

Result<RsaPrivateComponents> ParseRsaPrivateKeyPem(std::string_view key_pem) {
    auto der = PemToDer(key_pem);
    if (!der) {
        return der.status();
    }
    std::size_t off = 0;
    detail::DerTlv outer;
    if (!detail::ReadDerTlv(*der, off, outer) || outer.tag != 0x30u) {
        return Status::Fail("RSA private key is not a valid ASN.1 SEQUENCE.");
    }

    std::span<const std::uint8_t> pkcs1_seq = outer.value;
    std::size_t seq_off = 0;
    detail::DerTlv first, second;
    if (!detail::ReadDerTlv(outer.value, seq_off, first) || first.tag != 0x02u ||
        !detail::ReadDerTlv(outer.value, seq_off, second)) {
        return Status::Fail("Malformed RSA private key ASN.1 structure.");
    }

    if (second.tag == 0x30u) {
        // PKCS#8 PrivateKeyInfo: version, AlgorithmIdentifier, OCTET STRING(RSAPrivateKey)
        detail::DerTlv priv_octets;
        if (!detail::ReadDerTlv(outer.value, seq_off, priv_octets) || priv_octets.tag != 0x04u) {
            return Status::Fail("PKCS#8 private key missing OCTET STRING.");
        }
        std::size_t inner_off = 0;
        detail::DerTlv inner_seq;
        if (!detail::ReadDerTlv(priv_octets.value, inner_off, inner_seq) || inner_seq.tag != 0x30u) {
            return Status::Fail("PKCS#8 inner RSAPrivateKey is not a SEQUENCE.");
        }
        pkcs1_seq = inner_seq.value;
        seq_off = 0;
        if (!detail::ReadDerTlv(pkcs1_seq, seq_off, first) || first.tag != 0x02u) {
            return Status::Fail("RSAPrivateKey missing version integer.");
        }
    } else {
        // Already PKCS#1 RSAPrivateKey; rewind to read n as second element.
        seq_off = 0;
        detail::ReadDerTlv(pkcs1_seq, seq_off, first);
    }

    detail::DerTlv n_tlv, e_tlv, d_tlv, p_tlv, q_tlv;
    if (!detail::ReadDerTlv(pkcs1_seq, seq_off, n_tlv) || n_tlv.tag != 0x02u ||
        !detail::ReadDerTlv(pkcs1_seq, seq_off, e_tlv) || e_tlv.tag != 0x02u ||
        !detail::ReadDerTlv(pkcs1_seq, seq_off, d_tlv) || d_tlv.tag != 0x02u ||
        !detail::ReadDerTlv(pkcs1_seq, seq_off, p_tlv) || p_tlv.tag != 0x02u ||
        !detail::ReadDerTlv(pkcs1_seq, seq_off, q_tlv) || q_tlv.tag != 0x02u) {
        return Status::Fail("RSAPrivateKey missing required CRT components.");
    }

    RsaPrivateComponents out;
    out.n = StripLeadingZero(n_tlv.value);
    out.e = StripLeadingZero(e_tlv.value);
    out.p = StripLeadingZero(p_tlv.value);
    out.q = StripLeadingZero(q_tlv.value);
    if (out.n.empty() || out.e.empty() || out.p.empty() || out.q.empty()) {
        return Status::Fail("RSAPrivateKey contains empty integer field.");
    }
    return out;
}

Result<std::vector<std::uint8_t>> BuildBcryptRsaPrivateBlob(std::string_view key_pem) {
    auto comp = ParseRsaPrivateKeyPem(key_pem);
    if (!comp) {
        return comp.status();
    }
    const std::size_t total =
        sizeof(BCRYPT_RSAKEY_BLOB) + comp->e.size() + comp->n.size() + comp->p.size() + comp->q.size();
    std::vector<std::uint8_t> blob(total, 0);
    auto* hdr = reinterpret_cast<BCRYPT_RSAKEY_BLOB*>(blob.data());
    hdr->Magic = BCRYPT_RSAPRIVATE_MAGIC;
    hdr->BitLength = static_cast<ULONG>(comp->n.size() * 8);
    hdr->cbPublicExp = static_cast<ULONG>(comp->e.size());
    hdr->cbModulus = static_cast<ULONG>(comp->n.size());
    hdr->cbPrime1 = static_cast<ULONG>(comp->p.size());
    hdr->cbPrime2 = static_cast<ULONG>(comp->q.size());

    std::uint8_t* dst = blob.data() + sizeof(BCRYPT_RSAKEY_BLOB);
    std::memcpy(dst, comp->e.data(), comp->e.size());
    dst += comp->e.size();
    std::memcpy(dst, comp->n.data(), comp->n.size());
    dst += comp->n.size();
    std::memcpy(dst, comp->p.data(), comp->p.size());
    dst += comp->p.size();
    std::memcpy(dst, comp->q.data(), comp->q.size());
    return blob;
}

Result<std::vector<std::uint8_t>> BuildBcryptRsaPublicBlobFromCert(std::string_view cert_pem) {
    auto der = PemToDer(cert_pem);
    if (!der) {
        return der.status();
    }
    std::size_t off = 0;
    detail::DerTlv outer, tbs;
    if (!detail::ReadDerTlv(*der, off, outer) || outer.tag != 0x30u) {
        return Status::Fail("X.509 certificate is not a valid SEQUENCE.");
    }
    std::size_t inner = 0;
    if (!detail::ReadDerTlv(outer.value, inner, tbs) || tbs.tag != 0x30u) {
        return Status::Fail("X.509 certificate missing TBSCertificate.");
    }
    std::size_t tbs_off = 0;
    detail::DerTlv elem;
    if (!detail::ReadDerTlv(tbs.value, tbs_off, elem)) {
        return Status::Fail("Empty TBSCertificate.");
    }
    if (elem.tag == 0xa0u) {
        // Explicit version [0]; advance to serialNumber.
        if (!detail::ReadDerTlv(tbs.value, tbs_off, elem)) {
            return Status::Fail("TBSCertificate missing serialNumber.");
        }
    }
    // elem is serialNumber; skip signature, issuer, validity, subject -> 4 elements, then read spki.
    detail::DerTlv spki;
    for (int i = 0; i < 4; ++i) {
        if (!detail::ReadDerTlv(tbs.value, tbs_off, elem)) {
            return Status::Fail("Truncated TBSCertificate header.");
        }
    }
    if (!detail::ReadDerTlv(tbs.value, tbs_off, spki) || spki.tag != 0x30u) {
        return Status::Fail("TBSCertificate missing SubjectPublicKeyInfo.");
    }
    std::size_t spki_off = 0;
    detail::DerTlv alg, pub_bits;
    if (!detail::ReadDerTlv(spki.value, spki_off, alg) || alg.tag != 0x30u ||
        !detail::ReadDerTlv(spki.value, spki_off, pub_bits) || pub_bits.tag != 0x03u ||
        pub_bits.value.size() < 2 || pub_bits.value[0] != 0x00u) {
        return Status::Fail("SubjectPublicKeyInfo BIT STRING is invalid.");
    }
    const auto pub_der = pub_bits.value.subspan(1);
    std::size_t pk_off = 0;
    detail::DerTlv rsa_seq;
    if (!detail::ReadDerTlv(pub_der, pk_off, rsa_seq) || rsa_seq.tag != 0x30u) {
        return Status::Fail("SubjectPublicKey is not an RSA SEQUENCE.");
    }
    std::size_t rsa_off = 0;
    detail::DerTlv n_tlv, e_tlv;
    if (!detail::ReadDerTlv(rsa_seq.value, rsa_off, n_tlv) || n_tlv.tag != 0x02u ||
        !detail::ReadDerTlv(rsa_seq.value, rsa_off, e_tlv) || e_tlv.tag != 0x02u) {
        return Status::Fail("RSAPublicKey missing modulus or exponent.");
    }
    const std::vector<std::uint8_t> n = StripLeadingZero(n_tlv.value);
    const std::vector<std::uint8_t> e = StripLeadingZero(e_tlv.value);
    if (n.empty() || e.empty()) {
        return Status::Fail("RSAPublicKey contains empty modulus/exponent.");
    }
    std::vector<std::uint8_t> blob(sizeof(BCRYPT_RSAKEY_BLOB) + e.size() + n.size(), 0);
    auto* hdr = reinterpret_cast<BCRYPT_RSAKEY_BLOB*>(blob.data());
    hdr->Magic = BCRYPT_RSAPUBLIC_MAGIC;
    hdr->BitLength = static_cast<ULONG>(n.size() * 8);
    hdr->cbPublicExp = static_cast<ULONG>(e.size());
    hdr->cbModulus = static_cast<ULONG>(n.size());
    std::uint8_t* dst = blob.data() + sizeof(BCRYPT_RSAKEY_BLOB);
    std::memcpy(dst, e.data(), e.size());
    std::memcpy(dst + e.size(), n.data(), n.size());
    return blob;
}

Result<bool> RsaVerifyCertImpl(std::string_view cert_pem,
                               std::span<const std::uint8_t> data,
                               std::span<const std::uint8_t> signature,
                               bool sha256) {
    auto pub_blob = BuildBcryptRsaPublicBlobFromCert(cert_pem);
    if (!pub_blob) {
        return pub_blob.status();
    }
    auto digest = HashWithCng(sha256 ? BCRYPT_SHA256_ALGORITHM : BCRYPT_SHA1_ALGORITHM, data);
    if (!digest) {
        return digest.status();
    }
    AlgHandle alg;
    if (!NT_SUCCESS(BCryptOpenAlgorithmProvider(&alg.h, BCRYPT_RSA_ALGORITHM, nullptr, 0))) {
        return Status::Fail("BCryptOpenAlgorithmProvider(RSA) failed.");
    }
    KeyHandle key;
    if (!NT_SUCCESS(BCryptImportKeyPair(alg.h, nullptr, BCRYPT_RSAPUBLIC_BLOB, &key.h, pub_blob->data(),
                                        static_cast<ULONG>(pub_blob->size()), 0))) {
        return Status::Fail("BCryptImportKeyPair(RSAPUBLIC) failed.");
    }
    BCRYPT_PKCS1_PADDING_INFO pad{};
    pad.pszAlgId = sha256 ? BCRYPT_SHA256_ALGORITHM : BCRYPT_SHA1_ALGORITHM;
    const NTSTATUS st =
        BCryptVerifySignature(key.h, &pad, digest->data(), static_cast<ULONG>(digest->size()),
                              const_cast<PUCHAR>(signature.data()), static_cast<ULONG>(signature.size()),
                              BCRYPT_PAD_PKCS1);
    if (NT_SUCCESS(st)) {
        return true;
    }
    if (st == static_cast<NTSTATUS>(0xC000A000L)) { // STATUS_INVALID_SIGNATURE
        return false;
    }
    return false;
}

Result<std::vector<std::uint8_t>> Aes128EcbOp(std::span<const std::uint8_t> key,
                                              std::span<const std::uint8_t> input,
                                              bool encrypt) {
    if (key.size() != 16) {
        return Status::Fail("AES-128 key must be 16 bytes.");
    }
    if (input.empty() || (input.size() % 16) != 0) {
        return Status::Fail("AES-128-ECB input length must be a non-zero multiple of 16 bytes.");
    }
    AlgHandle alg;
    if (!NT_SUCCESS(BCryptOpenAlgorithmProvider(&alg.h, BCRYPT_AES_ALGORITHM, nullptr, 0))) {
        return Status::Fail("BCryptOpenAlgorithmProvider(AES) failed.");
    }
    if (!NT_SUCCESS(BCryptSetProperty(alg.h, BCRYPT_CHAINING_MODE,
                                      reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(BCRYPT_CHAIN_MODE_ECB)),
                                      sizeof(BCRYPT_CHAIN_MODE_ECB), 0))) {
        return Status::Fail("BCryptSetProperty(ECB) failed.");
    }
    KeyHandle hkey;
    if (!NT_SUCCESS(BCryptGenerateSymmetricKey(alg.h, &hkey.h, nullptr, 0,
                                               const_cast<PUCHAR>(key.data()), static_cast<ULONG>(key.size()), 0))) {
        return Status::Fail("BCryptGenerateSymmetricKey failed.");
    }
    std::vector<std::uint8_t> out(input.size());
    ULONG cb_out = 0;
    const NTSTATUS st =
        encrypt
            ? BCryptEncrypt(hkey.h, const_cast<PUCHAR>(input.data()), static_cast<ULONG>(input.size()), nullptr,
                            nullptr, 0, out.data(), static_cast<ULONG>(out.size()), &cb_out, 0)
            : BCryptDecrypt(hkey.h, const_cast<PUCHAR>(input.data()), static_cast<ULONG>(input.size()), nullptr,
                            nullptr, 0, out.data(), static_cast<ULONG>(out.size()), &cb_out, 0);
    if (!NT_SUCCESS(st) || cb_out != input.size()) {
        return Status::Fail(encrypt ? "BCryptEncrypt(AES-128-ECB) failed." : "BCryptDecrypt(AES-128-ECB) failed.");
    }
    return out;
}

} // namespace

Result<ClientKeyPair> GenerateClientCertAndKey(std::string_view common_name) {
    AlgHandle rsa_alg;
    if (!NT_SUCCESS(BCryptOpenAlgorithmProvider(&rsa_alg.h, BCRYPT_RSA_ALGORITHM, nullptr, 0))) {
        return Status::Fail("BCryptOpenAlgorithmProvider(RSA) failed.");
    }
    KeyHandle rsa_key;
    if (!NT_SUCCESS(BCryptGenerateKeyPair(rsa_alg.h, &rsa_key.h, 2048, 0))) {
        return Status::Fail("BCryptGenerateKeyPair(2048) failed.");
    }
    if (!NT_SUCCESS(BCryptFinalizeKeyPair(rsa_key.h, 0))) {
        return Status::Fail("BCryptFinalizeKeyPair failed.");
    }

    ULONG blob_size = 0;
    if (!NT_SUCCESS(BCryptExportKey(rsa_key.h, nullptr, BCRYPT_RSAFULLPRIVATE_BLOB, nullptr, 0, &blob_size, 0))) {
        return Status::Fail("BCryptExportKey(size) failed.");
    }
    std::vector<std::uint8_t> blob(blob_size);
    if (!NT_SUCCESS(
            BCryptExportKey(rsa_key.h, nullptr, BCRYPT_RSAFULLPRIVATE_BLOB, blob.data(), blob_size, &blob_size, 0))) {
        return Status::Fail("BCryptExportKey(RSAFULLPRIVATE) failed.");
    }
    const auto* hdr = reinterpret_cast<const BCRYPT_RSAKEY_BLOB*>(blob.data());
    const std::uint8_t* ptr = blob.data() + sizeof(BCRYPT_RSAKEY_BLOB);
    const std::span<const std::uint8_t> pub_exp(ptr, hdr->cbPublicExp);
    ptr += hdr->cbPublicExp;
    const std::span<const std::uint8_t> modulus(ptr, hdr->cbModulus);
    ptr += hdr->cbModulus;
    const std::span<const std::uint8_t> prime1(ptr, hdr->cbPrime1);
    ptr += hdr->cbPrime1;
    const std::span<const std::uint8_t> prime2(ptr, hdr->cbPrime2);
    ptr += hdr->cbPrime2;
    const std::span<const std::uint8_t> exp1(ptr, hdr->cbPrime1);
    ptr += hdr->cbPrime1;
    const std::span<const std::uint8_t> exp2(ptr, hdr->cbPrime2);
    ptr += hdr->cbPrime2;
    const std::span<const std::uint8_t> coeff(ptr, hdr->cbPrime1);
    ptr += hdr->cbPrime1;
    const std::span<const std::uint8_t> priv_exp(ptr, hdr->cbModulus);

    // AlgorithmIdentifier: rsaEncryption (1.2.840.113549.1.1.1) + NULL
    static constexpr std::array<std::uint8_t, 15> kRsaAlgId = {
        0x30, 0x0d, 0x06, 0x09, 0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01, 0x01, 0x05, 0x00,
    };

    // Build SubjectPublicKeyInfo DER.
    std::vector<std::uint8_t> rsa_pub_body;
    const auto n_int = detail::EncodeDerPositiveInteger(modulus);
    const auto e_int = detail::EncodeDerPositiveInteger(pub_exp);
    rsa_pub_body.insert(rsa_pub_body.end(), n_int.begin(), n_int.end());
    rsa_pub_body.insert(rsa_pub_body.end(), e_int.begin(), e_int.end());
    const auto rsa_pub_seq = detail::WrapDerTlv(0x30u, rsa_pub_body);
    const auto spki_bits = detail::EncodeDerBitString(rsa_pub_seq);
    std::vector<std::uint8_t> spki_body;
    spki_body.insert(spki_body.end(), kRsaAlgId.begin(), kRsaAlgId.end());
    spki_body.insert(spki_body.end(), spki_bits.begin(), spki_bits.end());
    const auto spki_der = detail::WrapDerTlv(0x30u, spki_body);

    // Build PKCS#1 RSAPrivateKey DER, then wrap in PKCS#8 PrivateKeyInfo DER.
    const std::array<std::uint8_t, 1> zero_byte = {0x00u};
    const auto v0_int = detail::EncodeDerPositiveInteger(zero_byte);
    const auto d_int = detail::EncodeDerPositiveInteger(priv_exp);
    const auto p_int = detail::EncodeDerPositiveInteger(prime1);
    const auto q_int = detail::EncodeDerPositiveInteger(prime2);
    const auto dp_int = detail::EncodeDerPositiveInteger(exp1);
    const auto dq_int = detail::EncodeDerPositiveInteger(exp2);
    const auto qi_int = detail::EncodeDerPositiveInteger(coeff);
    std::vector<std::uint8_t> pkcs1_body;
    for (const auto* part : {&v0_int, &n_int, &e_int, &d_int, &p_int, &q_int, &dp_int, &dq_int, &qi_int}) {
        pkcs1_body.insert(pkcs1_body.end(), part->begin(), part->end());
    }
    const auto pkcs1_der = detail::WrapDerTlv(0x30u, pkcs1_body);
    const auto pkcs1_octets = detail::WrapDerTlv(0x04u, pkcs1_der);
    std::vector<std::uint8_t> pkcs8_body;
    pkcs8_body.insert(pkcs8_body.end(), v0_int.begin(), v0_int.end());
    pkcs8_body.insert(pkcs8_body.end(), kRsaAlgId.begin(), kRsaAlgId.end());
    pkcs8_body.insert(pkcs8_body.end(), pkcs1_octets.begin(), pkcs1_octets.end());
    const auto pkcs8_der = detail::WrapDerTlv(0x30u, pkcs8_body);

    // Build and self-sign X.509 v3 TBSCertificate.
    auto serial = RandomBytes(16);
    if (!serial) {
        return serial.status();
    }
    (*serial)[0] = static_cast<std::uint8_t>(((*serial)[0] & 0x7fu) | 0x01u);
    const auto tbs_der = detail::BuildX509TbsCertificate(common_name, *serial, spki_der);
    auto tbs_hash = HashWithCng(BCRYPT_SHA256_ALGORITHM, tbs_der);
    if (!tbs_hash) {
        return tbs_hash.status();
    }

    BCRYPT_PKCS1_PADDING_INFO pad{};
    pad.pszAlgId = BCRYPT_SHA256_ALGORITHM;
    ULONG sig_len = 0;
    if (!NT_SUCCESS(BCryptSignHash(rsa_key.h, &pad, tbs_hash->data(), static_cast<ULONG>(tbs_hash->size()), nullptr, 0,
                                   &sig_len, BCRYPT_PAD_PKCS1))) {
        return Status::Fail("BCryptSignHash(cert size) failed.");
    }
    std::vector<std::uint8_t> sig(sig_len);
    if (!NT_SUCCESS(BCryptSignHash(rsa_key.h, &pad, tbs_hash->data(), static_cast<ULONG>(tbs_hash->size()), sig.data(),
                                   sig_len, &sig_len, BCRYPT_PAD_PKCS1))) {
        return Status::Fail("BCryptSignHash(cert) failed.");
    }
    sig.resize(sig_len);

    const auto cert_der = detail::AssembleX509Certificate(tbs_der, sig);

    ClientKeyPair out;
    out.cert_pem = DerToPem(cert_der, "CERTIFICATE");
    out.key_pem = DerToPem(pkcs8_der, "PRIVATE KEY");
    out.cert_der_sha256 = Sha256Hex(cert_der.data(), cert_der.size());
    return out;
}

Result<std::vector<std::uint8_t>> RandomBytes(std::size_t count) {
    std::vector<std::uint8_t> buf(count);
    if (count > 0 && !NT_SUCCESS(BCryptGenRandom(nullptr, buf.data(), static_cast<ULONG>(count),
                                                 BCRYPT_USE_SYSTEM_PREFERRED_RNG))) {
        return Status::Fail("BCryptGenRandom failed.");
    }
    return buf;
}

Result<std::vector<std::uint8_t>> Aes128EcbEncrypt(std::span<const std::uint8_t> key,
                                                   std::span<const std::uint8_t> plaintext) {
    return Aes128EcbOp(key, plaintext, true);
}

Result<std::vector<std::uint8_t>> Aes128EcbDecrypt(std::span<const std::uint8_t> key,
                                                   std::span<const std::uint8_t> ciphertext) {
    return Aes128EcbOp(key, ciphertext, false);
}

Result<std::vector<std::uint8_t>> RsaSha256Sign(std::string_view key_pem,
                                                std::span<const std::uint8_t> data) {
    auto blob = BuildBcryptRsaPrivateBlob(key_pem);
    if (!blob) {
        return blob.status();
    }
    auto digest = HashWithCng(BCRYPT_SHA256_ALGORITHM, data);
    if (!digest) {
        return digest.status();
    }
    AlgHandle alg;
    if (!NT_SUCCESS(BCryptOpenAlgorithmProvider(&alg.h, BCRYPT_RSA_ALGORITHM, nullptr, 0))) {
        return Status::Fail("BCryptOpenAlgorithmProvider(RSA) failed.");
    }
    KeyHandle key;
    if (!NT_SUCCESS(BCryptImportKeyPair(alg.h, nullptr, BCRYPT_RSAPRIVATE_BLOB, &key.h, blob->data(),
                                        static_cast<ULONG>(blob->size()), 0))) {
        return Status::Fail("BCryptImportKeyPair(RSAPRIVATE) failed.");
    }
    BCRYPT_PKCS1_PADDING_INFO pad{};
    pad.pszAlgId = BCRYPT_SHA256_ALGORITHM;
    ULONG sig_len = 0;
    if (!NT_SUCCESS(BCryptSignHash(key.h, &pad, digest->data(), static_cast<ULONG>(digest->size()), nullptr, 0,
                                   &sig_len, BCRYPT_PAD_PKCS1))) {
        return Status::Fail("BCryptSignHash(size) failed.");
    }
    std::vector<std::uint8_t> sig(sig_len);
    if (!NT_SUCCESS(BCryptSignHash(key.h, &pad, digest->data(), static_cast<ULONG>(digest->size()), sig.data(),
                                   sig_len, &sig_len, BCRYPT_PAD_PKCS1))) {
        return Status::Fail("BCryptSignHash failed.");
    }
    sig.resize(sig_len);
    return sig;
}

Result<bool> RsaSha256VerifyCert(std::string_view cert_pem,
                                 std::span<const std::uint8_t> data,
                                 std::span<const std::uint8_t> signature) {
    return RsaVerifyCertImpl(cert_pem, data, signature, true);
}

Result<bool> RsaSha1VerifyCert(std::string_view cert_pem,
                               std::span<const std::uint8_t> data,
                               std::span<const std::uint8_t> signature) {
    return RsaVerifyCertImpl(cert_pem, data, signature, false);
}

MutualTlsResponse MutualTlsHttpGet(const MutualTlsRequest& request) {
    MutualTlsResponse resp;
    auto cert_der = PemToDer(request.client_cert_pem);
    if (!cert_der) {
        resp.error = "Invalid client certificate PEM: " + cert_der.error();
        return resp;
    }
    auto priv_blob = BuildBcryptRsaPrivateBlob(request.client_key_pem);
    if (!priv_blob) {
        resp.error = "Invalid client private key PEM: " + priv_blob.error();
        return resp;
    }
    std::vector<std::uint8_t> pinned_der;
    if (!request.pinned_server_cert_pem.empty()) {
        auto pin = PemToDer(request.pinned_server_cert_pem);
        if (!pin) {
            resp.error = "Invalid pinned server certificate PEM: " + pin.error();
            return resp;
        }
        pinned_der = pin.take();
    }

    NCryptProvHandle prov;
    SECURITY_STATUS nst = NCryptOpenStorageProvider(&prov.h, MS_KEY_STORAGE_PROVIDER, 0);
    if (nst != ERROR_SUCCESS) {
        resp.error = std::format("NCryptOpenStorageProvider failed (0x{:08x}).", static_cast<std::uint32_t>(nst));
        return resp;
    }

    static std::atomic<std::uint64_t> client_key_seq{0};
    std::wstring container_name =
        std::format(L"EmuDEN_Client_TLS_{}_{}", GetCurrentProcessId(), ++client_key_seq);
    NCryptBuffer name_buf{};
    name_buf.BufferType = NCRYPTBUFFER_PKCS_KEY_NAME;
    name_buf.cbBuffer = static_cast<ULONG>((container_name.size() + 1) * sizeof(wchar_t));
    name_buf.pvBuffer = container_name.data();
    NCryptBufferDesc import_desc{};
    import_desc.ulVersion = NCRYPTBUFFER_VERSION;
    import_desc.cBuffers = 1;
    import_desc.pBuffers = &name_buf;

    PersistedNCryptKeyGuard nkey;
    nst = NCryptImportKey(prov.h, 0, BCRYPT_RSAPRIVATE_BLOB, &import_desc, &nkey.h, priv_blob->data(),
                          static_cast<DWORD>(priv_blob->size()),
                          NCRYPT_OVERWRITE_KEY_FLAG | NCRYPT_DO_NOT_FINALIZE_FLAG);
    if (nst != ERROR_SUCCESS) {
        resp.error = std::format("NCryptImportKey failed (0x{:08x}).", static_cast<std::uint32_t>(nst));
        return resp;
    }
    const DWORD usage = NCRYPT_ALLOW_ALL_USAGES;
    NCryptSetProperty(nkey.h, NCRYPT_KEY_USAGE_PROPERTY,
                      reinterpret_cast<PBYTE>(const_cast<DWORD*>(&usage)), sizeof(usage), 0);
    nst = NCryptFinalizeKey(nkey.h, 0);
    if (nst != ERROR_SUCCESS) {
        resp.error = std::format("NCryptFinalizeKey failed (0x{:08x}).", static_cast<std::uint32_t>(nst));
        return resp;
    }

    CertHandle client_cert;
    client_cert.ctx =
        CertCreateCertificateContext(X509_ASN_ENCODING, cert_der->data(), static_cast<DWORD>(cert_der->size()));
    if (!client_cert.ctx) {
        resp.error = std::format("CertCreateCertificateContext failed ({}).", GetLastError());
        return resp;
    }
    CRYPT_KEY_PROV_INFO kpi{};
    kpi.pwszContainerName = container_name.data();
    kpi.pwszProvName = const_cast<LPWSTR>(MS_KEY_STORAGE_PROVIDER);
    kpi.dwProvType = 0;
    kpi.dwFlags = 0;
    kpi.dwKeySpec = 0;
    if (!CertSetCertificateContextProperty(client_cert.ctx, CERT_KEY_PROV_INFO_PROP_ID, 0, &kpi)) {
        resp.error = std::format("CertSetCertificateContextProperty failed ({}).", GetLastError());
        return resp;
    }

    const std::wstring wurl = Widen(request.url);
    URL_COMPONENTS parts{};
    parts.dwStructSize = sizeof(parts);
    wchar_t host[256];
    wchar_t path[4096];
    parts.lpszHostName = host;
    parts.dwHostNameLength = 256;
    parts.lpszUrlPath = path;
    parts.dwUrlPathLength = 4096;
    if (!WinHttpCrackUrl(wurl.c_str(), 0, 0, &parts)) {
        resp.error = std::format("WinHttpCrackUrl failed ({}).", GetLastError());
        return resp;
    }

    HttpHandle session;
    session.h = WinHttpOpen(L"EmuDEN", WINHTTP_ACCESS_TYPE_NO_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session.h) {
        resp.error = std::format("WinHttpOpen failed ({}).", GetLastError());
        return resp;
    }
    const int ms = std::max(1, request.timeout_seconds) * 1000;
    WinHttpSetTimeouts(session.h, ms, ms, ms, ms);

    HttpHandle connect;
    connect.h = WinHttpConnect(session.h, host, parts.nPort, 0);
    if (!connect.h) {
        resp.error = std::format("WinHttpConnect failed ({}).", GetLastError());
        return resp;
    }

    HttpHandle call;
    call.h = WinHttpOpenRequest(connect.h, L"GET", path, nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                WINHTTP_FLAG_SECURE);
    if (!call.h) {
        resp.error = std::format("WinHttpOpenRequest failed ({}).", GetLastError());
        return resp;
    }

    DWORD sec_flags = SECURITY_FLAG_IGNORE_UNKNOWN_CA | SECURITY_FLAG_IGNORE_CERT_DATE_INVALID |
                      SECURITY_FLAG_IGNORE_CERT_CN_INVALID | SECURITY_FLAG_IGNORE_CERT_WRONG_USAGE;
    WinHttpSetOption(call.h, WINHTTP_OPTION_SECURITY_FLAGS, &sec_flags, sizeof(sec_flags));
    WinHttpSetOption(call.h, WINHTTP_OPTION_CLIENT_CERT_CONTEXT, const_cast<PCERT_CONTEXT>(client_cert.ctx),
                     sizeof(CERT_CONTEXT));

    if (!WinHttpSendRequest(call.h, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0)) {
        const DWORD err = GetLastError();
        if (err == ERROR_WINHTTP_CLIENT_AUTH_CERT_NEEDED) {
            WinHttpSetOption(call.h, WINHTTP_OPTION_CLIENT_CERT_CONTEXT, const_cast<PCERT_CONTEXT>(client_cert.ctx),
                             sizeof(CERT_CONTEXT));
            if (!WinHttpSendRequest(call.h, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0)) {
                resp.error = std::format("Mutual-TLS request failed ({}).", GetLastError());
                return resp;
            }
        } else {
            resp.error = std::format("Mutual-TLS request failed ({}).", err);
            return resp;
        }
    }
    if (!WinHttpReceiveResponse(call.h, nullptr)) {
        resp.error = std::format("Mutual-TLS response failed ({}).", GetLastError());
        return resp;
    }

    if (!pinned_der.empty()) {
        PCCERT_CONTEXT server_ctx = nullptr;
        DWORD cb_cert = sizeof(server_ctx);
        if (!WinHttpQueryOption(call.h, WINHTTP_OPTION_SERVER_CERT_CONTEXT, &server_ctx, &cb_cert) || !server_ctx) {
            resp.error = "Could not inspect host TLS certificate for pinning.";
            return resp;
        }
        CertHandle server_guard{server_ctx};
        if (server_ctx->cbCertEncoded != pinned_der.size() ||
            std::memcmp(server_ctx->pbCertEncoded, pinned_der.data(), pinned_der.size()) != 0) {
            resp.error = "Host TLS certificate did not match paired certificate.";
            return resp;
        }
    }

    DWORD status = 0;
    DWORD cb_status = sizeof(status);
    WinHttpQueryHeaders(call.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                        &status, &cb_status, WINHTTP_NO_HEADER_INDEX);
    resp.status = static_cast<int>(status);

    std::string buf(16384, '\0');
    constexpr std::size_t kMaxBody = 16u << 20;
    for (;;) {
        DWORD got = 0;
        if (!WinHttpReadData(call.h, buf.data(), static_cast<DWORD>(buf.size()), &got)) {
            resp.error = std::format("WinHttpReadData failed ({}).", GetLastError());
            break;
        }
        if (got == 0) {
            break;
        }
        if (resp.body.size() + got > kMaxBody) {
            resp.error = "Host HTTPS response exceeded size limit.";
            break;
        }
        resp.body.append(buf.data(), got);
    }
    return resp;
}

HttpResponse PlainHttpGet(const std::string& url, int timeout_seconds) {
    HttpRequest req;
    req.url = url;
    req.timeout_seconds = std::max(1, timeout_seconds);
    req.follow_redirects = false;
    return HttpGet(req);
}

} // namespace den::pal::artemis
