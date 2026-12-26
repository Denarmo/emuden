// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "den/host/tls_server_win.h"

#ifndef SECURITY_WIN32
#define SECURITY_WIN32
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <wincrypt.h>
#include <bcrypt.h>
#include <ncrypt.h>
#include <security.h>
#include <schannel.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <format>
#include <mutex>
#include <vector>

#include "den/base/files.h"
#include "den/base/hash.h"
#include "den/platform/artemis_crypto.h"

namespace den::host {

namespace {

std::vector<std::uint8_t> StripLeadingZero(std::span<const std::uint8_t> bytes) {
    std::size_t pos = 0;
    while (pos + 1 < bytes.size() && bytes[pos] == 0x00u) {
        ++pos;
    }
    return std::vector<std::uint8_t>(bytes.begin() + static_cast<std::ptrdiff_t>(pos), bytes.end());
}

Result<std::vector<std::uint8_t>> BuildBcryptRsaPrivateBlobFromPem(std::string_view key_pem) {
    auto der = pal::artemis::PemToDer(key_pem);
    if (!der) {
        return der.status();
    }
    std::size_t off = 0;
    pal::artemis::detail::DerTlv outer;
    if (!pal::artemis::detail::ReadDerTlv(*der, off, outer) || outer.tag != 0x30u) {
        return Status::Fail("RSA private key is not an ASN.1 SEQUENCE.");
    }
    std::span<const std::uint8_t> pkcs1_seq = outer.value;
    std::size_t seq_off = 0;
    pal::artemis::detail::DerTlv first, second;
    if (!pal::artemis::detail::ReadDerTlv(outer.value, seq_off, first) || first.tag != 0x02u ||
        !pal::artemis::detail::ReadDerTlv(outer.value, seq_off, second)) {
        return Status::Fail("Malformed RSA private key ASN.1.");
    }
    if (second.tag == 0x30u) {
        pal::artemis::detail::DerTlv octets;
        if (!pal::artemis::detail::ReadDerTlv(outer.value, seq_off, octets) || octets.tag != 0x04u) {
            return Status::Fail("PKCS#8 missing private OCTET STRING.");
        }
        std::size_t inner_off = 0;
        pal::artemis::detail::DerTlv inner_seq;
        if (!pal::artemis::detail::ReadDerTlv(octets.value, inner_off, inner_seq) || inner_seq.tag != 0x30u) {
            return Status::Fail("PKCS#8 inner RSAPrivateKey invalid.");
        }
        pkcs1_seq = inner_seq.value;
        seq_off = 0;
        if (!pal::artemis::detail::ReadDerTlv(pkcs1_seq, seq_off, first) || first.tag != 0x02u) {
            return Status::Fail("RSAPrivateKey missing version.");
        }
    } else {
        seq_off = 0;
        pal::artemis::detail::ReadDerTlv(pkcs1_seq, seq_off, first);
    }

    pal::artemis::detail::DerTlv n_tlv, e_tlv, d_tlv, p_tlv, q_tlv;
    if (!pal::artemis::detail::ReadDerTlv(pkcs1_seq, seq_off, n_tlv) || n_tlv.tag != 0x02u ||
        !pal::artemis::detail::ReadDerTlv(pkcs1_seq, seq_off, e_tlv) || e_tlv.tag != 0x02u ||
        !pal::artemis::detail::ReadDerTlv(pkcs1_seq, seq_off, d_tlv) || d_tlv.tag != 0x02u ||
        !pal::artemis::detail::ReadDerTlv(pkcs1_seq, seq_off, p_tlv) || p_tlv.tag != 0x02u ||
        !pal::artemis::detail::ReadDerTlv(pkcs1_seq, seq_off, q_tlv) || q_tlv.tag != 0x02u) {
        return Status::Fail("RSAPrivateKey missing CRT fields.");
    }

    const auto n = StripLeadingZero(n_tlv.value);
    const auto e = StripLeadingZero(e_tlv.value);
    const auto p = StripLeadingZero(p_tlv.value);
    const auto q = StripLeadingZero(q_tlv.value);
    const std::size_t total = sizeof(BCRYPT_RSAKEY_BLOB) + e.size() + n.size() + p.size() + q.size();
    std::vector<std::uint8_t> blob(total, 0);
    auto* hdr = reinterpret_cast<BCRYPT_RSAKEY_BLOB*>(blob.data());
    hdr->Magic = BCRYPT_RSAPRIVATE_MAGIC;
    hdr->BitLength = static_cast<ULONG>(n.size() * 8);
    hdr->cbPublicExp = static_cast<ULONG>(e.size());
    hdr->cbModulus = static_cast<ULONG>(n.size());
    hdr->cbPrime1 = static_cast<ULONG>(p.size());
    hdr->cbPrime2 = static_cast<ULONG>(q.size());

    std::uint8_t* dst = blob.data() + sizeof(BCRYPT_RSAKEY_BLOB);
    std::memcpy(dst, e.data(), e.size()); dst += e.size();
    std::memcpy(dst, n.data(), n.size()); dst += n.size();
    std::memcpy(dst, p.data(), p.size()); dst += p.size();
    std::memcpy(dst, q.data(), q.size());
    return blob;
}

void EnsureWinsock() {
    static const bool ok = [] {
        WSADATA wsa{};
        return WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
    }();
    (void)ok;
}

bool SendRawAll(SOCKET s, const void* data, std::size_t len) {
    const auto* p = static_cast<const char*>(data);
    std::size_t off = 0;
    while (off < len) {
        const int chunk = static_cast<int>(std::min<std::size_t>(len - off, 256u * 1024u));
        const int n = send(s, p + off, chunk, 0);
        if (n <= 0) {
            return false;
        }
        off += static_cast<std::size_t>(n);
    }
    return true;
}

std::string ToUpperAscii(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    }
    return out;
}

std::string ReasonPhrase(int code) {
    switch (code) {
    case 200:
        return "OK";
    case 400:
        return "Bad Request";
    case 401:
        return "Unauthorized";
    case 403:
        return "Forbidden";
    case 404:
        return "Not Found";
    default:
        return "Error";
    }
}

bool ParseHttpWireRequest(std::string_view raw,
                          std::string& method,
                          std::string& path,
                          std::string& query,
                          std::map<std::string, std::string>& headers) {
    const std::size_t hdr_end = raw.find("\r\n\r\n");
    if (hdr_end == std::string_view::npos) {
        return false;
    }
    const std::string_view block = raw.substr(0, hdr_end);
    const std::size_t eol = block.find("\r\n");
    const std::string_view line0 = eol == std::string_view::npos ? block : block.substr(0, eol);
    const std::size_t sp1 = line0.find(' ');
    const std::size_t sp2 = sp1 == std::string_view::npos ? std::string_view::npos : line0.find(' ', sp1 + 1);
    if (sp1 == std::string_view::npos || sp2 == std::string_view::npos) {
        return false;
    }
    method = ToUpperAscii(Trim(line0.substr(0, sp1)));
    const std::string target_owned = Trim(line0.substr(sp1 + 1, sp2 - sp1 - 1));
    std::string_view target = target_owned;
    if (const std::size_t scheme = target.find("://"); scheme != std::string_view::npos) {
        const std::size_t slash = target.find('/', scheme + 3);
        target = (slash == std::string_view::npos) ? std::string_view("/") : target.substr(slash);
    }
    const std::size_t q = target.find('?');
    path = std::string(q == std::string_view::npos ? target : target.substr(0, q));
    query = std::string(q == std::string_view::npos ? std::string_view{} : target.substr(q + 1));

    std::size_t pos = eol == std::string_view::npos ? block.size() : eol + 2;
    while (pos < block.size()) {
        std::size_t next = block.find("\r\n", pos);
        if (next == std::string_view::npos) {
            next = block.size();
        }
        const std::string_view l = block.substr(pos, next - pos);
        if (const std::size_t colon = l.find(':'); colon != std::string_view::npos) {
            headers[ToLower(Trim(l.substr(0, colon)))] = Trim(l.substr(colon + 1));
        }
        pos = next + 2;
    }
    return true;
}

std::vector<std::uint8_t> FormatHttpWireResponse(const HttpServerResponse& resp) {
    const std::string hdr = std::format(
        "HTTP/1.1 {} {}\r\n"
        "Content-Type: {}\r\n"
        "Content-Length: {}\r\n"
        "Connection: close\r\n\r\n",
        resp.status_code,
        ReasonPhrase(resp.status_code),
        resp.content_type.empty() ? "application/xml" : resp.content_type,
        resp.body.size());
    std::vector<std::uint8_t> out;
    out.reserve(hdr.size() + resp.body.size());
    out.insert(out.end(), hdr.begin(), hdr.end());
    out.insert(out.end(), resp.body.begin(), resp.body.end());
    return out;
}

struct SChannelStream {
    CredHandle cred{};
    bool has_cred = false;
    CtxtHandle ctx{};
    bool has_ctx = false;
    SecPkgContext_StreamSizes sizes{};
    std::vector<std::uint8_t> enc_in;
    std::vector<std::uint8_t> dec_in;
    std::string client_fingerprint;

    ~SChannelStream() {
        if (has_ctx) {
            DeleteSecurityContext(&ctx);
        }
    }

    bool Handshake(SOCKET s, CredHandle& shared_cred) {
        cred = shared_cred;
        has_cred = true;

        bool first = true;
        std::array<std::uint8_t, 16384> tmp{};
        while (true) {
            if (enc_in.empty() || !first) {
                const int n = recv(s, reinterpret_cast<char*>(tmp.data()), static_cast<int>(tmp.size()), 0);
                if (n <= 0) {
                    return false;
                }
                enc_in.insert(enc_in.end(), tmp.begin(), tmp.begin() + n);
            }

            SecBuffer in_bufs[2]{};
            in_bufs[0].BufferType = SECBUFFER_TOKEN;
            in_bufs[0].cbBuffer = static_cast<unsigned long>(enc_in.size());
            in_bufs[0].pvBuffer = enc_in.data();
            in_bufs[1].BufferType = SECBUFFER_EMPTY;
            in_bufs[1].cbBuffer = 0;
            in_bufs[1].pvBuffer = nullptr;
            SecBufferDesc in_desc{SECBUFFER_VERSION, 2, in_bufs};

            SecBuffer out_bufs[1]{};
            out_bufs[0].BufferType = SECBUFFER_TOKEN;
            out_bufs[0].cbBuffer = 0;
            out_bufs[0].pvBuffer = nullptr;
            SecBufferDesc out_desc{SECBUFFER_VERSION, 1, out_bufs};

            DWORD ctx_attr = 0;
            const ULONG flags = ASC_REQ_SEQUENCE_DETECT | ASC_REQ_REPLAY_DETECT |
                                ASC_REQ_CONFIDENTIALITY | ASC_REQ_EXTENDED_ERROR |
                                ASC_REQ_ALLOCATE_MEMORY | ASC_REQ_STREAM | ASC_REQ_MUTUAL_AUTH;
            const SECURITY_STATUS st = AcceptSecurityContext(
                &cred,
                first ? nullptr : &ctx,
                &in_desc,
                flags,
                SECURITY_NATIVE_DREP,
                first ? &ctx : nullptr,
                &out_desc,
                &ctx_attr,
                nullptr);
            first = false;
            has_ctx = true;

            if (out_bufs[0].pvBuffer && out_bufs[0].cbBuffer > 0) {
                const bool sent = SendRawAll(s, out_bufs[0].pvBuffer, out_bufs[0].cbBuffer);
                FreeContextBuffer(out_bufs[0].pvBuffer);
                if (!sent) {
                    return false;
                }
            }

            if (st == SEC_E_INCOMPLETE_MESSAGE) {
                continue;
            }
            if (in_bufs[1].BufferType == SECBUFFER_EXTRA && in_bufs[1].cbBuffer > 0) {
                const std::size_t extra = in_bufs[1].cbBuffer;
                std::vector<std::uint8_t> tail(enc_in.end() - static_cast<std::ptrdiff_t>(extra), enc_in.end());
                enc_in = std::move(tail);
            } else {
                enc_in.clear();
            }

            if (st == SEC_E_OK) {
                QueryContextAttributesW(&ctx, SECPKG_ATTR_STREAM_SIZES, &sizes);
                PCCERT_CONTEXT peer = nullptr;
                if (QueryContextAttributesW(&ctx, SECPKG_ATTR_REMOTE_CERT_CONTEXT, &peer) == SEC_E_OK && peer) {
                    client_fingerprint = Sha256Hex(peer->pbCertEncoded, peer->cbCertEncoded);
                    CertFreeCertificateContext(peer);
                }
                return true;
            }
            if (st != SEC_I_CONTINUE_NEEDED) {
                return false;
            }
            if (!enc_in.empty()) {
                // Loop immediately with remaining buffered bytes before calling recv again.
                first = false;
                SecBuffer probe_in[2]{};
                probe_in[0].BufferType = SECBUFFER_TOKEN;
                probe_in[0].cbBuffer = static_cast<unsigned long>(enc_in.size());
                probe_in[0].pvBuffer = enc_in.data();
                probe_in[1].BufferType = SECBUFFER_EMPTY;
                SecBufferDesc probe_desc{SECBUFFER_VERSION, 2, probe_in};
                SecBuffer out2[1]{};
                out2[0].BufferType = SECBUFFER_TOKEN;
                SecBufferDesc out2_desc{SECBUFFER_VERSION, 1, out2};
                DWORD attr2 = 0;
                const SECURITY_STATUS st2 = AcceptSecurityContext(
                    &cred, &ctx, &probe_desc, flags, SECURITY_NATIVE_DREP, nullptr, &out2_desc, &attr2, nullptr);
                if (out2[0].pvBuffer && out2[0].cbBuffer > 0) {
                    const bool sent = SendRawAll(s, out2[0].pvBuffer, out2[0].cbBuffer);
                    FreeContextBuffer(out2[0].pvBuffer);
                    if (!sent) {
                        return false;
                    }
                }
                if (st2 == SEC_E_INCOMPLETE_MESSAGE) {
                    continue;
                }
                if (probe_in[1].BufferType == SECBUFFER_EXTRA && probe_in[1].cbBuffer > 0) {
                    const std::size_t extra = probe_in[1].cbBuffer;
                    std::vector<std::uint8_t> tail(enc_in.end() - static_cast<std::ptrdiff_t>(extra), enc_in.end());
                    enc_in = std::move(tail);
                } else {
                    enc_in.clear();
                }
                if (st2 == SEC_E_OK) {
                    QueryContextAttributesW(&ctx, SECPKG_ATTR_STREAM_SIZES, &sizes);
                    PCCERT_CONTEXT peer = nullptr;
                    if (QueryContextAttributesW(&ctx, SECPKG_ATTR_REMOTE_CERT_CONTEXT, &peer) == SEC_E_OK && peer) {
                        client_fingerprint = Sha256Hex(peer->pbCertEncoded, peer->cbCertEncoded);
                        CertFreeCertificateContext(peer);
                    }
                    return true;
                }
                if (st2 != SEC_I_CONTINUE_NEEDED) {
                    return false;
                }
            }
        }
    }

    bool ReadPlaintext(SOCKET s, std::vector<std::uint8_t>& out, int max_total = 65536) {
        std::array<std::uint8_t, 16384> tmp{};
        while (static_cast<int>(dec_in.size()) < max_total) {
            if (!enc_in.empty()) {
                SecBuffer bufs[4]{};
                bufs[0].BufferType = SECBUFFER_DATA;
                bufs[0].cbBuffer = static_cast<unsigned long>(enc_in.size());
                bufs[0].pvBuffer = enc_in.data();
                bufs[1].BufferType = SECBUFFER_EMPTY;
                bufs[2].BufferType = SECBUFFER_EMPTY;
                bufs[3].BufferType = SECBUFFER_EMPTY;
                SecBufferDesc desc{SECBUFFER_VERSION, 4, bufs};
                const SECURITY_STATUS st = DecryptMessage(&ctx, &desc, 0, nullptr);
                if (st == SEC_E_OK || st == SEC_I_CONTEXT_EXPIRED || st == SEC_I_RENEGOTIATE) {
                    for (int i = 0; i < 4; ++i) {
                        if (bufs[i].BufferType == SECBUFFER_DATA && bufs[i].cbBuffer > 0) {
                            const auto* p = static_cast<const std::uint8_t*>(bufs[i].pvBuffer);
                            dec_in.insert(dec_in.end(), p, p + bufs[i].cbBuffer);
                        }
                    }
                    std::vector<std::uint8_t> extra_buf;
                    for (int i = 0; i < 4; ++i) {
                        if (bufs[i].BufferType == SECBUFFER_EXTRA && bufs[i].cbBuffer > 0) {
                            const auto* p = static_cast<const std::uint8_t*>(bufs[i].pvBuffer);
                            extra_buf.assign(p, p + bufs[i].cbBuffer);
                            break;
                        }
                    }
                    enc_in = std::move(extra_buf);
                    if (!dec_in.empty()) {
                        out = dec_in;
                        return true;
                    }
                    if (st == SEC_I_CONTEXT_EXPIRED) {
                        return false;
                    }
                    continue;
                }
                if (st != SEC_E_INCOMPLETE_MESSAGE) {
                    return false;
                }
            }
            const int n = recv(s, reinterpret_cast<char*>(tmp.data()), static_cast<int>(tmp.size()), 0);
            if (n <= 0) {
                return false;
            }
            enc_in.insert(enc_in.end(), tmp.begin(), tmp.begin() + n);
        }
        return false;
    }

    bool WriteEncrypted(SOCKET s, std::span<const std::uint8_t> plain) {
        const std::size_t max_chunk = sizes.cbMaximumMessage > 0 ? sizes.cbMaximumMessage : 16384;
        std::size_t off = 0;
        while (off < plain.size()) {
            const std::size_t chunk = std::min(max_chunk, plain.size() - off);
            std::vector<std::uint8_t> buf(sizes.cbHeader + chunk + sizes.cbTrailer, 0);
            std::memcpy(buf.data() + sizes.cbHeader, plain.data() + off, chunk);

            SecBuffer sec[4]{};
            sec[0].BufferType = SECBUFFER_STREAM_HEADER;
            sec[0].cbBuffer = sizes.cbHeader;
            sec[0].pvBuffer = buf.data();
            sec[1].BufferType = SECBUFFER_DATA;
            sec[1].cbBuffer = static_cast<unsigned long>(chunk);
            sec[1].pvBuffer = buf.data() + sizes.cbHeader;
            sec[2].BufferType = SECBUFFER_STREAM_TRAILER;
            sec[2].cbBuffer = sizes.cbTrailer;
            sec[2].pvBuffer = buf.data() + sizes.cbHeader + chunk;
            sec[3].BufferType = SECBUFFER_EMPTY;
            SecBufferDesc desc{SECBUFFER_VERSION, 4, sec};

            if (EncryptMessage(&ctx, 0, &desc, 0) != SEC_E_OK) {
                return false;
            }
            const std::size_t total = sec[0].cbBuffer + sec[1].cbBuffer + sec[2].cbBuffer;
            if (!SendRawAll(s, buf.data(), total)) {
                return false;
            }
            off += chunk;
        }
        return true;
    }
};

} // namespace

struct WinHttpServer::Impl {
    SOCKET listen_sock = INVALID_SOCKET;
    bool use_tls = false;
    HttpRequestHandler handler;
    std::atomic<bool> stop_requested{false};
    std::thread accept_thread;

    NCRYPT_PROV_HANDLE ncrypt_prov = 0;
    NCRYPT_KEY_HANDLE ncrypt_key = 0;
    std::wstring ksp_key_name;
    bool ksp_machine_key = false;
    PCCERT_CONTEXT cert_ctx = nullptr;
    CredHandle cred{};
    bool has_cred = false;

    ~Impl() {
        CleanupTls();
    }

    void CleanupTls() {
        if (has_cred) {
            FreeCredentialsHandle(&cred);
            has_cred = false;
        }
        if (cert_ctx) {
            CertFreeCertificateContext(cert_ctx);
            cert_ctx = nullptr;
        }
        if (ncrypt_key) {
            NCryptDeleteKey(ncrypt_key, 0);
            ncrypt_key = 0;
        }
        if (ncrypt_prov) {
            NCryptFreeObject(ncrypt_prov);
            ncrypt_prov = 0;
        }
        ksp_machine_key = false;
    }

    Status InitTlsCreds(std::string_view cert_pem, std::string_view key_pem) {
        auto cert_der = pal::artemis::PemToDer(cert_pem);
        if (!cert_der) {
            return Status::Fail("Invalid server certificate PEM: " + cert_der.error());
        }
        auto key_blob = BuildBcryptRsaPrivateBlobFromPem(key_pem);
        if (!key_blob) {
            return key_blob.status();
        }

        // Windows SChannel SECPKG_CRED_INBOUND (lsass.exe) requires a named key in KSP referenced
        // via CERT_KEY_PROV_INFO_PROP_ID rather than an ephemeral in-memory handle.
        auto try_init = [&](bool machine_key) -> Status {
            CleanupTls();
            if (NCryptOpenStorageProvider(&ncrypt_prov, MS_KEY_STORAGE_PROVIDER, 0) != ERROR_SUCCESS) {
                return Status::Fail("NCryptOpenStorageProvider failed.");
            }

            static std::atomic<std::uint64_t> seq{0};
            ksp_key_name = std::format(L"EmuDEN_Host_TLS_{}_{}",
                                       GetCurrentProcessId(),
                                       ++seq);
            ksp_machine_key = machine_key;

            NCryptBuffer name_buf{};
            name_buf.BufferType = NCRYPTBUFFER_PKCS_KEY_NAME;
            name_buf.cbBuffer = static_cast<ULONG>((ksp_key_name.size() + 1) * sizeof(wchar_t));
            name_buf.pvBuffer = ksp_key_name.data();
            NCryptBufferDesc import_desc{};
            import_desc.ulVersion = NCRYPTBUFFER_VERSION;
            import_desc.cBuffers = 1;
            import_desc.pBuffers = &name_buf;

            DWORD import_flags = NCRYPT_OVERWRITE_KEY_FLAG | NCRYPT_DO_NOT_FINALIZE_FLAG;
            if (machine_key) {
                import_flags |= NCRYPT_MACHINE_KEY_FLAG;
            }
            const SECURITY_STATUS imp_st = NCryptImportKey(
                ncrypt_prov,
                0,
                BCRYPT_RSAPRIVATE_BLOB,
                &import_desc,
                &ncrypt_key,
                key_blob->data(),
                static_cast<DWORD>(key_blob->size()),
                import_flags);
            if (imp_st != ERROR_SUCCESS) {
                return Status::Fail(std::format("NCryptImportKey failed (0x{:08x}).",
                                                static_cast<std::uint32_t>(imp_st)));
            }
            // Explicitly allow key usage for TLS Server signature/decryption before finalizing.
            const DWORD usage = NCRYPT_ALLOW_ALL_USAGES;
            NCryptSetProperty(ncrypt_key, NCRYPT_KEY_USAGE_PROPERTY,
                              reinterpret_cast<PBYTE>(const_cast<DWORD*>(&usage)), sizeof(usage), 0);
            const SECURITY_STATUS fin_st = NCryptFinalizeKey(ncrypt_key, 0);
            if (fin_st != ERROR_SUCCESS) {
                return Status::Fail(std::format("NCryptFinalizeKey failed (0x{:08x}).",
                                                static_cast<std::uint32_t>(fin_st)));
            }

            cert_ctx = CertCreateCertificateContext(X509_ASN_ENCODING, cert_der->data(),
                                                    static_cast<DWORD>(cert_der->size()));
            if (!cert_ctx) {
                return Status::Fail("CertCreateCertificateContext failed.");
            }
            CRYPT_KEY_PROV_INFO kpi{};
            kpi.pwszContainerName = ksp_key_name.data();
            kpi.pwszProvName = const_cast<LPWSTR>(MS_KEY_STORAGE_PROVIDER);
            kpi.dwProvType = 0;
            kpi.dwFlags = machine_key ? CRYPT_MACHINE_KEYSET : 0;
            kpi.dwKeySpec = 0;
            if (!CertSetCertificateContextProperty(cert_ctx, CERT_KEY_PROV_INFO_PROP_ID, 0, &kpi)) {
                return Status::Fail(std::format("CertSetCertificateContextProperty failed ({}).", GetLastError()));
            }

            SCHANNEL_CRED sc{};
            sc.dwVersion = SCHANNEL_CRED_VERSION;
            sc.cCreds = 1;
            sc.paCred = &cert_ctx;
            sc.dwFlags = SCH_USE_STRONG_CRYPTO | SCH_CRED_NO_SYSTEM_MAPPER;

            const SECURITY_STATUS st = AcquireCredentialsHandleW(
                nullptr,
                const_cast<LPWSTR>(UNISP_NAME_W),
                SECPKG_CRED_INBOUND,
                nullptr,
                &sc,
                nullptr,
                nullptr,
                &cred,
                nullptr);
            if (st != SEC_E_OK) {
                return Status::Fail(std::format("AcquireCredentialsHandleW failed (0x{:08x}).",
                                                static_cast<std::uint32_t>(st)));
            }
            has_cred = true;
            return {};
        };

        Status st = try_init(false);
        if (!st.ok) {
            Status machine_st = try_init(true);
            if (!machine_st.ok) {
                CleanupTls();
                return machine_st;
            }
        }
        return {};
    }

    void ServeClient(SOCKET s, std::string client_ip) {
        struct Guard {
            SOCKET s;
            ~Guard() {
                if (s != INVALID_SOCKET) {
                    closesocket(s);
                }
            }
        } closer{s};

        int nodelay = 1;
        setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));
        DWORD timeout_ms = 65000;
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout_ms), sizeof(timeout_ms));
        setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeout_ms), sizeof(timeout_ms));

        std::string method, path, query;
        std::map<std::string, std::string> headers;
        std::string cert_fp;

        if (use_tls) {
            SChannelStream tls;
            if (!tls.Handshake(s, cred)) {
                return;
            }
            cert_fp = tls.client_fingerprint;
            std::vector<std::uint8_t> plain;
            while (tls.ReadPlaintext(s, plain)) {
                const std::string_view sv(reinterpret_cast<const char*>(plain.data()), plain.size());
                if (ParseHttpWireRequest(sv, method, path, query, headers)) {
                    break;
                }
            }
            if (method.empty()) {
                return;
            }
            HttpServerRequest req{method, path, query, std::move(headers), client_ip, cert_fp};
            const HttpServerResponse resp = handler(req);
            const std::vector<std::uint8_t> wire = FormatHttpWireResponse(resp);
            (void)tls.WriteEncrypted(s, wire);
            return;
        }

        std::string raw;
        std::array<char, 4096> buf{};
        while (raw.size() < 65536) {
            const int n = recv(s, buf.data(), static_cast<int>(buf.size()), 0);
            if (n <= 0) {
                return;
            }
            raw.append(buf.data(), static_cast<std::size_t>(n));
            if (ParseHttpWireRequest(raw, method, path, query, headers)) {
                break;
            }
        }
        if (method.empty()) {
            return;
        }
        HttpServerRequest req{method, path, query, std::move(headers), client_ip, {}};
        const HttpServerResponse resp = handler(req);
        const std::vector<std::uint8_t> wire = FormatHttpWireResponse(resp);
        (void)SendRawAll(s, wire.data(), wire.size());
    }
};

WinHttpServer::WinHttpServer() = default;

WinHttpServer::~WinHttpServer() {
    Stop();
}

Status WinHttpServer::Start(std::uint16_t port,
                            bool use_tls,
                            std::string_view server_cert_pem,
                            std::string_view server_key_pem,
                            HttpRequestHandler handler) {
    Stop();
    EnsureWinsock();

    auto impl = std::make_unique<Impl>();
    impl->use_tls = use_tls;
    impl->handler = std::move(handler);
    if (use_tls) {
        const Status tls_st = impl->InitTlsCreds(server_cert_pem, server_key_pem);
        if (!tls_st.ok) {
            return tls_st;
        }
    }

    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) {
        return Status::Fail("Failed creating TCP socket for WinHttpServer.");
    }
    int opt = 1;
    setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&opt), sizeof(opt));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(port);
    if (bind(s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0 || listen(s, 32) != 0) {
        closesocket(s);
        return Status::Fail(std::format("Failed binding {} server to port {}.", use_tls ? "HTTPS" : "HTTP", port));
    }

    sockaddr_in bound{};
    int len = sizeof(bound);
    if (getsockname(s, reinterpret_cast<sockaddr*>(&bound), &len) == 0) {
        bound_port_.store(ntohs(bound.sin_port));
    } else {
        bound_port_.store(port);
    }

    impl->listen_sock = s;
    impl_ = std::move(impl);
    running_.store(true);

    impl_->accept_thread = std::thread([this, raw_impl = impl_.get()] {
        while (!raw_impl->stop_requested.load()) {
            const SOCKET srv = raw_impl->listen_sock;
            if (srv == INVALID_SOCKET) {
                break;
            }
            fd_set fds;
            FD_ZERO(&fds);
            FD_SET(srv, &fds);
            timeval tv{0, 200000};
            const int ready = select(0, &fds, nullptr, nullptr, &tv);
            if (ready <= 0) {
                continue;
            }
            sockaddr_in peer{};
            int plen = sizeof(peer);
            const SOCKET client = accept(srv, reinterpret_cast<sockaddr*>(&peer), &plen);
            if (client == INVALID_SOCKET) {
                continue;
            }
            char ip_buf[INET_ADDRSTRLEN]{};
            inet_ntop(AF_INET, &peer.sin_addr, ip_buf, sizeof(ip_buf));
            std::string ip_str(ip_buf);
            std::thread([raw_impl, client, ip = std::move(ip_str)]() mutable {
                raw_impl->ServeClient(client, std::move(ip));
            }).detach();
        }
    });
    return {};
}

void WinHttpServer::Stop() {
    if (!impl_) {
        return;
    }
    impl_->stop_requested.store(true);
    if (impl_->listen_sock != INVALID_SOCKET) {
        closesocket(impl_->listen_sock);
        impl_->listen_sock = INVALID_SOCKET;
    }
    if (impl_->accept_thread.joinable()) {
        impl_->accept_thread.join();
    }
    impl_.reset();
    running_.store(false);
    bound_port_.store(0);
}

} // namespace den::host
