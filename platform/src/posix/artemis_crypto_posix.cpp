// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Linux / POSIX implementation of Artemis pairing crypto & mutual-TLS HTTP.
// Uses OpenSSL (libssl + libcrypto) when available, with a portable compile-safe fallback.

#include "den/platform/artemis_crypto.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include "den/base/hash.h"

#ifdef DEN_HAVE_OPENSSL
#include <arpa/inet.h>
#include <netdb.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <openssl/bio.h>
#include <openssl/bn.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#endif

namespace den::pal::artemis {

namespace {

#ifdef DEN_HAVE_OPENSSL

struct BioDeleter {
    void operator()(BIO* b) const {
        if (b) {
            BIO_free_all(b);
        }
    }
};
struct PkeyDeleter {
    void operator()(EVP_PKEY* k) const {
        if (k) {
            EVP_PKEY_free(k);
        }
    }
};
struct PkeyCtxDeleter {
    void operator()(EVP_PKEY_CTX* c) const {
        if (c) {
            EVP_PKEY_CTX_free(c);
        }
    }
};
struct X509Deleter {
    void operator()(X509* x) const {
        if (x) {
            X509_free(x);
        }
    }
};
struct CipherCtxDeleter {
    void operator()(EVP_CIPHER_CTX* c) const {
        if (c) {
            EVP_CIPHER_CTX_free(c);
        }
    }
};
struct MdCtxDeleter {
    void operator()(EVP_MD_CTX* c) const {
        if (c) {
            EVP_MD_CTX_free(c);
        }
    }
};
struct SslCtxDeleter {
    void operator()(SSL_CTX* c) const {
        if (c) {
            SSL_CTX_free(c);
        }
    }
};
struct SslDeleter {
    void operator()(SSL* s) const {
        if (s) {
            SSL_shutdown(s);
            SSL_free(s);
        }
    }
};

struct FdGuard {
    int fd = -1;
    ~FdGuard() {
        if (fd >= 0) {
            ::close(fd);
        }
    }
};

struct ParsedHttpsUrl {
    std::string host;
    std::uint16_t port = 443;
    std::string path = "/";
};

bool ParseHttpsUrl(std::string_view url, ParsedHttpsUrl& out) {
    constexpr std::string_view kHttps = "https://";
    if (!url.starts_with(kHttps)) {
        return false;
    }
    const std::string_view rest = url.substr(kHttps.size());
    const std::size_t slash = rest.find('/');
    const std::string_view authority = slash == std::string_view::npos ? rest : rest.substr(0, slash);
    out.path = slash == std::string_view::npos ? "/" : std::string(rest.substr(slash));
    const std::size_t colon = authority.rfind(':');
    if (colon != std::string_view::npos) {
        out.host = std::string(authority.substr(0, colon));
        const int p = std::atoi(std::string(authority.substr(colon + 1)).c_str());
        if (p <= 0 || p > 65535) {
            return false;
        }
        out.port = static_cast<std::uint16_t>(p);
    } else {
        out.host = std::string(authority);
        out.port = 443;
    }
    return !out.host.empty();
}

std::string DecodeChunkedBody(std::string_view raw) {
    std::string out;
    std::size_t pos = 0;
    while (pos < raw.size()) {
        const std::size_t crlf = raw.find("\r\n", pos);
        if (crlf == std::string_view::npos) {
            break;
        }
        std::string size_str(raw.substr(pos, crlf - pos));
        if (const std::size_t semi = size_str.find(';'); semi != std::string::npos) {
            size_str.resize(semi);
        }
        const std::size_t chunk_len = static_cast<std::size_t>(std::strtoull(size_str.c_str(), nullptr, 16));
        pos = crlf + 2;
        if (chunk_len == 0 || pos + chunk_len > raw.size()) {
            break;
        }
        out.append(raw.data() + pos, chunk_len);
        pos += chunk_len;
        if (pos + 2 <= raw.size() && raw[pos] == '\r' && raw[pos + 1] == '\n') {
            pos += 2;
        }
    }
    return out;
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
    std::unique_ptr<EVP_CIPHER_CTX, CipherCtxDeleter> ctx(EVP_CIPHER_CTX_new());
    if (!ctx) {
        return Status::Fail("EVP_CIPHER_CTX_new failed.");
    }
    const int init_ok = encrypt ? EVP_EncryptInit_ex(ctx.get(), EVP_aes_128_ecb(), nullptr, key.data(), nullptr)
                                : EVP_DecryptInit_ex(ctx.get(), EVP_aes_128_ecb(), nullptr, key.data(), nullptr);
    if (init_ok != 1) {
        return Status::Fail("OpenSSL AES-128-ECB init failed.");
    }
    EVP_CIPHER_CTX_set_padding(ctx.get(), 0);
    std::vector<std::uint8_t> out(input.size() + 16);
    int out1 = 0;
    int out2 = 0;
    const int up_ok =
        encrypt
            ? EVP_EncryptUpdate(ctx.get(), out.data(), &out1, input.data(), static_cast<int>(input.size()))
            : EVP_DecryptUpdate(ctx.get(), out.data(), &out1, input.data(), static_cast<int>(input.size()));
    if (up_ok != 1) {
        return Status::Fail("OpenSSL AES-128-ECB update failed.");
    }
    const int fin_ok = encrypt ? EVP_EncryptFinal_ex(ctx.get(), out.data() + out1, &out2)
                               : EVP_DecryptFinal_ex(ctx.get(), out.data() + out1, &out2);
    if (fin_ok != 1) {
        return Status::Fail("OpenSSL AES-128-ECB final failed.");
    }
    out.resize(static_cast<std::size_t>(out1 + out2));
    return out;
}

Result<bool> RsaVerifyCertImpl(std::string_view cert_pem,
                               std::span<const std::uint8_t> data,
                               std::span<const std::uint8_t> signature,
                               bool sha256) {
    std::unique_ptr<BIO, BioDeleter> bio(BIO_new_mem_buf(cert_pem.data(), static_cast<int>(cert_pem.size())));
    if (!bio) {
        return Status::Fail("BIO_new_mem_buf failed.");
    }
    std::unique_ptr<X509, X509Deleter> cert(PEM_read_bio_X509(bio.get(), nullptr, nullptr, nullptr));
    if (!cert) {
        return Status::Fail("Could not parse X.509 certificate PEM.");
    }
    EVP_PKEY* pub = X509_get0_pubkey(cert.get());
    if (!pub) {
        return Status::Fail("Certificate has no public key.");
    }
    std::unique_ptr<EVP_MD_CTX, MdCtxDeleter> md(EVP_MD_CTX_new());
    if (!md) {
        return Status::Fail("EVP_MD_CTX_new failed.");
    }
    const EVP_MD* hash_alg = sha256 ? EVP_sha256() : EVP_sha1();
    if (EVP_DigestVerifyInit(md.get(), nullptr, hash_alg, nullptr, pub) != 1) {
        return Status::Fail("EVP_DigestVerifyInit failed.");
    }
    const int rc = EVP_DigestVerify(md.get(), signature.data(), signature.size(), data.data(), data.size());
    return rc == 1;
}

#endif // DEN_HAVE_OPENSSL

} // namespace

Result<ClientKeyPair> GenerateClientCertAndKey(std::string_view common_name) {
#ifdef DEN_HAVE_OPENSSL
    std::unique_ptr<EVP_PKEY_CTX, PkeyCtxDeleter> kctx(EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr));
    if (!kctx || EVP_PKEY_keygen_init(kctx.get()) <= 0 ||
        EVP_PKEY_CTX_set_rsa_keygen_bits(kctx.get(), 2048) <= 0) {
        return Status::Fail("OpenSSL RSA-2048 keygen init failed.");
    }
    EVP_PKEY* raw_pkey = nullptr;
    if (EVP_PKEY_keygen(kctx.get(), &raw_pkey) <= 0 || !raw_pkey) {
        return Status::Fail("OpenSSL RSA-2048 keygen failed.");
    }
    std::unique_ptr<EVP_PKEY, PkeyDeleter> pkey(raw_pkey);

    std::unique_ptr<X509, X509Deleter> cert(X509_new());
    if (!cert) {
        return Status::Fail("X509_new failed.");
    }
    X509_set_version(cert.get(), 2); // X.509 v3
    std::uint8_t serial_buf[16]{};
    if (RAND_bytes(serial_buf, sizeof(serial_buf)) != 1) {
        return Status::Fail("RAND_bytes failed.");
    }
    serial_buf[0] = static_cast<std::uint8_t>((serial_buf[0] & 0x7fu) | 0x01u);
    BIGNUM* bn = BN_bin2bn(serial_buf, sizeof(serial_buf), nullptr);
    if (bn) {
        BN_to_ASN1_INTEGER(bn, X509_get_serialNumber(cert.get()));
        BN_free(bn);
    }
    X509_gmtime_adj(X509_getm_notBefore(cert.get()), -86400L);
    X509_gmtime_adj(X509_getm_notAfter(cert.get()), 20L * 365L * 86400L);
    X509_set_pubkey(cert.get(), pkey.get());

    const std::string cn(common_name.empty() ? "NVIDIA GameStream Client" : common_name);
    X509_NAME* name = X509_get_subject_name(cert.get());
    X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_UTF8,
                               reinterpret_cast<const unsigned char*>(cn.c_str()), -1, -1, 0);
    X509_set_issuer_name(cert.get(), name);

    if (X509_sign(cert.get(), pkey.get(), EVP_sha256()) <= 0) {
        return Status::Fail("X509_sign failed.");
    }

    std::unique_ptr<BIO, BioDeleter> cert_bio(BIO_new(BIO_s_mem()));
    std::unique_ptr<BIO, BioDeleter> key_bio(BIO_new(BIO_s_mem()));
    if (!cert_bio || !key_bio || PEM_write_bio_X509(cert_bio.get(), cert.get()) != 1 ||
        PEM_write_bio_PKCS8PrivateKey(key_bio.get(), pkey.get(), nullptr, nullptr, 0, nullptr, nullptr) != 1) {
        return Status::Fail("PEM export failed.");
    }

    char* cert_ptr = nullptr;
    const long cert_len = BIO_get_mem_data(cert_bio.get(), &cert_ptr);
    char* key_ptr = nullptr;
    const long key_len = BIO_get_mem_data(key_bio.get(), &key_ptr);

    unsigned char* der_raw = nullptr;
    const int der_len = i2d_X509(cert.get(), &der_raw);
    if (der_len <= 0 || !der_raw) {
        return Status::Fail("i2d_X509 failed.");
    }
    const std::string sha = Sha256Hex(der_raw, static_cast<std::size_t>(der_len));
    OPENSSL_free(der_raw);

    ClientKeyPair out;
    out.cert_pem.assign(cert_ptr, static_cast<std::size_t>(cert_len));
    out.key_pem.assign(key_ptr, static_cast<std::size_t>(key_len));
    out.cert_der_sha256 = sha;
    return out;
#else
    (void)common_name;
    return Status::Fail("OpenSSL was not found at build time; cannot generate Artemis RSA certificate.");
#endif
}

Result<std::vector<std::uint8_t>> RandomBytes(std::size_t count) {
    std::vector<std::uint8_t> out(count);
    if (count == 0) {
        return out;
    }
#ifdef DEN_HAVE_OPENSSL
    if (RAND_bytes(out.data(), static_cast<int>(count)) == 1) {
        return out;
    }
#endif
    std::ifstream urandom("/dev/urandom", std::ios::binary);
    if (urandom.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(count))) {
        return out;
    }
    std::random_device rd;
    for (std::uint8_t& b : out) {
        b = static_cast<std::uint8_t>(rd() & 0xffu);
    }
    return out;
}

Result<std::vector<std::uint8_t>> Aes128EcbEncrypt(std::span<const std::uint8_t> key,
                                                   std::span<const std::uint8_t> plaintext) {
#ifdef DEN_HAVE_OPENSSL
    return Aes128EcbOp(key, plaintext, true);
#else
    (void)key;
    (void)plaintext;
    return Status::Fail("OpenSSL is required on POSIX for AES-128-ECB.");
#endif
}

Result<std::vector<std::uint8_t>> Aes128EcbDecrypt(std::span<const std::uint8_t> key,
                                                   std::span<const std::uint8_t> ciphertext) {
#ifdef DEN_HAVE_OPENSSL
    return Aes128EcbOp(key, ciphertext, false);
#else
    (void)key;
    (void)ciphertext;
    return Status::Fail("OpenSSL is required on POSIX for AES-128-ECB.");
#endif
}

Result<std::vector<std::uint8_t>> RsaSha256Sign(std::string_view key_pem,
                                                std::span<const std::uint8_t> data) {
#ifdef DEN_HAVE_OPENSSL
    std::unique_ptr<BIO, BioDeleter> bio(BIO_new_mem_buf(key_pem.data(), static_cast<int>(key_pem.size())));
    if (!bio) {
        return Status::Fail("BIO_new_mem_buf failed.");
    }
    std::unique_ptr<EVP_PKEY, PkeyDeleter> pkey(PEM_read_bio_PrivateKey(bio.get(), nullptr, nullptr, nullptr));
    if (!pkey) {
        return Status::Fail("Could not parse RSA private key PEM.");
    }
    std::unique_ptr<EVP_MD_CTX, MdCtxDeleter> md(EVP_MD_CTX_new());
    if (!md || EVP_DigestSignInit(md.get(), nullptr, EVP_sha256(), nullptr, pkey.get()) != 1) {
        return Status::Fail("EVP_DigestSignInit failed.");
    }
    std::size_t sig_len = 0;
    if (EVP_DigestSign(md.get(), nullptr, &sig_len, data.data(), data.size()) != 1) {
        return Status::Fail("EVP_DigestSign(size) failed.");
    }
    std::vector<std::uint8_t> sig(sig_len);
    if (EVP_DigestSign(md.get(), sig.data(), &sig_len, data.data(), data.size()) != 1) {
        return Status::Fail("EVP_DigestSign failed.");
    }
    sig.resize(sig_len);
    return sig;
#else
    (void)key_pem;
    (void)data;
    return Status::Fail("OpenSSL is required on POSIX for RSA signing.");
#endif
}

Result<bool> RsaSha256VerifyCert(std::string_view cert_pem,
                                 std::span<const std::uint8_t> data,
                                 std::span<const std::uint8_t> signature) {
#ifdef DEN_HAVE_OPENSSL
    return RsaVerifyCertImpl(cert_pem, data, signature, true);
#else
    (void)cert_pem;
    (void)data;
    (void)signature;
    return Status::Fail("OpenSSL is required on POSIX for RSA verification.");
#endif
}

Result<bool> RsaSha1VerifyCert(std::string_view cert_pem,
                               std::span<const std::uint8_t> data,
                               std::span<const std::uint8_t> signature) {
#ifdef DEN_HAVE_OPENSSL
    return RsaVerifyCertImpl(cert_pem, data, signature, false);
#else
    (void)cert_pem;
    (void)data;
    (void)signature;
    return Status::Fail("OpenSSL is required on POSIX for RSA verification.");
#endif
}

MutualTlsResponse MutualTlsHttpGet(const MutualTlsRequest& request) {
    MutualTlsResponse resp;
#ifdef DEN_HAVE_OPENSSL
    ParsedHttpsUrl parsed;
    if (!ParseHttpsUrl(request.url, parsed)) {
        resp.error = "Invalid HTTPS URL for mutual-TLS request.";
        return resp;
    }
    std::vector<std::uint8_t> pinned_der;
    if (!request.pinned_server_cert_pem.empty()) {
        auto pin = PemToDer(request.pinned_server_cert_pem);
        if (!pin) {
            resp.error = "Invalid pinned server certificate PEM.";
            return resp;
        }
        pinned_der = pin.take();
    }

    std::unique_ptr<SSL_CTX, SslCtxDeleter> ctx(SSL_CTX_new(TLS_client_method()));
    if (!ctx) {
        resp.error = "SSL_CTX_new failed.";
        return resp;
    }
    SSL_CTX_set_verify(ctx.get(), SSL_VERIFY_NONE, nullptr);

    {
        std::unique_ptr<BIO, BioDeleter> cbio(
            BIO_new_mem_buf(request.client_cert_pem.data(), static_cast<int>(request.client_cert_pem.size())));
        std::unique_ptr<X509, X509Deleter> x509(PEM_read_bio_X509(cbio.get(), nullptr, nullptr, nullptr));
        std::unique_ptr<BIO, BioDeleter> kbio(
            BIO_new_mem_buf(request.client_key_pem.data(), static_cast<int>(request.client_key_pem.size())));
        std::unique_ptr<EVP_PKEY, PkeyDeleter> pkey(PEM_read_bio_PrivateKey(kbio.get(), nullptr, nullptr, nullptr));
        if (!x509 || !pkey || SSL_CTX_use_certificate(ctx.get(), x509.get()) != 1 ||
            SSL_CTX_use_PrivateKey(ctx.get(), pkey.get()) != 1) {
            resp.error = "Could not load client certificate/key for mutual TLS.";
            return resp;
        }
    }

    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* res = nullptr;
    const std::string port_str = std::to_string(parsed.port);
    if (::getaddrinfo(parsed.host.c_str(), port_str.c_str(), &hints, &res) != 0 || !res) {
        resp.error = "Could not resolve host address.";
        return resp;
    }

    FdGuard sock;
    for (addrinfo* p = res; p != nullptr; p = p->ai_next) {
        const int fd = ::socket(p->ai_family, p->ai_socktype, p->ai_protocol);
        if (fd < 0) {
            continue;
        }
        timeval tv{};
        tv.tv_sec = std::max(1, request.timeout_seconds);
        ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        if (::connect(fd, p->ai_addr, p->ai_addrlen) == 0) {
            sock.fd = fd;
            break;
        }
        ::close(fd);
    }
    ::freeaddrinfo(res);
    if (sock.fd < 0) {
        resp.error = "Could not connect to host HTTPS port.";
        return resp;
    }

    std::unique_ptr<SSL, SslDeleter> ssl(SSL_new(ctx.get()));
    if (!ssl || SSL_set_fd(ssl.get(), sock.fd) != 1 || SSL_connect(ssl.get()) != 1) {
        resp.error = "Mutual-TLS handshake with host failed.";
        return resp;
    }

    if (!pinned_der.empty()) {
#if OPENSSL_VERSION_NUMBER >= 0x30000000L
        std::unique_ptr<X509, X509Deleter> peer(SSL_get1_peer_certificate(ssl.get()));
#else
        std::unique_ptr<X509, X509Deleter> peer(SSL_get_peer_certificate(ssl.get()));
#endif
        if (!peer) {
            resp.error = "Host did not present a TLS certificate.";
            return resp;
        }
        unsigned char* peer_der = nullptr;
        const int peer_len = i2d_X509(peer.get(), &peer_der);
        const bool match = peer_len == static_cast<int>(pinned_der.size()) && peer_der != nullptr &&
                           std::memcmp(peer_der, pinned_der.data(), pinned_der.size()) == 0;
        if (peer_der) {
            OPENSSL_free(peer_der);
        }
        if (!match) {
            resp.error = "Host TLS certificate did not match paired certificate.";
            return resp;
        }
    }

    const std::string req_text = "GET " + parsed.path + " HTTP/1.1\r\nHost: " + parsed.host + ":" + port_str +
                                 "\r\nUser-Agent: EmuDEN\r\nConnection: close\r\n\r\n";
    if (SSL_write(ssl.get(), req_text.data(), static_cast<int>(req_text.size())) <= 0) {
        resp.error = "Failed to send mutual-TLS HTTP request.";
        return resp;
    }

    std::string raw;
    char buf[8192];
    constexpr std::size_t kMaxRaw = 16u << 20;
    for (;;) {
        const int n = SSL_read(ssl.get(), buf, sizeof(buf));
        if (n <= 0) {
            break;
        }
        if (raw.size() + static_cast<std::size_t>(n) > kMaxRaw) {
            resp.error = "Host HTTPS response exceeded size limit.";
            return resp;
        }
        raw.append(buf, static_cast<std::size_t>(n));
    }

    const std::size_t header_end = raw.find("\r\n\r\n");
    if (header_end == std::string::npos) {
        resp.error = "Incomplete HTTPS response from host.";
        return resp;
    }
    const std::string_view headers(raw.data(), header_end);
    const std::size_t sp1 = headers.find(' ');
    if (sp1 != std::string_view::npos) {
        resp.status = std::atoi(std::string(headers.substr(sp1 + 1, 3)).c_str());
    }
    std::string lower_headers(headers);
    std::transform(lower_headers.begin(), lower_headers.end(), lower_headers.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    const std::string_view body_view(raw.data() + header_end + 4, raw.size() - (header_end + 4));
    if (lower_headers.find("transfer-encoding: chunked") != std::string::npos) {
        resp.body = DecodeChunkedBody(body_view);
    } else {
        resp.body.assign(body_view);
    }
#else
    (void)request;
    resp.error = "OpenSSL is required on POSIX for mutual-TLS HTTPS requests.";
#endif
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
