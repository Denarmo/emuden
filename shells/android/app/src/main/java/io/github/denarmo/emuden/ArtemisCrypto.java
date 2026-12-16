// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

package io.github.denarmo.emuden;

import java.io.BufferedInputStream;
import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.InetSocketAddress;
import java.net.Socket;
import java.net.URL;
import java.nio.charset.StandardCharsets;
import java.security.KeyFactory;
import java.security.KeyPair;
import java.security.KeyPairGenerator;
import java.security.KeyStore;
import java.security.MessageDigest;
import java.security.PrivateKey;
import java.security.SecureRandom;
import java.security.Signature;
import java.security.cert.Certificate;
import java.security.cert.CertificateException;
import java.security.cert.CertificateFactory;
import java.security.cert.X509Certificate;
import java.security.spec.PKCS8EncodedKeySpec;
import java.text.SimpleDateFormat;
import java.util.Arrays;
import java.util.Base64;
import java.util.Date;
import java.util.Locale;
import java.util.TimeZone;
import javax.crypto.Cipher;
import javax.crypto.spec.SecretKeySpec;
import javax.net.ssl.HttpsURLConnection;
import javax.net.ssl.KeyManagerFactory;
import javax.net.ssl.SSLContext;
import javax.net.ssl.TrustManager;
import javax.net.ssl.X509TrustManager;

/**
 * Cryptographic and HTTP/mutual-TLS bridge for EmuDEN's Artemis PC Streaming pairing handshake.
 * Loaded via JNI using the activity's ClassLoader so background worker threads reach it cleanly
 * without extra NDK dependencies or modifications to EmuDenActivity.java.
 */
public final class ArtemisCrypto {
    private static final SecureRandom RNG = new SecureRandom();
    private static final int MAX_BODY_BYTES = 16 * 1024 * 1024;

    // sha256WithRSAEncryption AlgorithmIdentifier: SEQUENCE { OID 1.2.840.113549.1.1.11, NULL }
    private static final byte[] SHA256_WITH_RSA_ALG_ID = new byte[] {
        0x30, 0x0d, 0x06, 0x09, 0x2a, (byte) 0x86, 0x48, (byte) 0x86,
        (byte) 0xf7, 0x0d, 0x01, 0x01, 0x0b, 0x05, 0x00
    };
    private static final byte[] VERSION_V3 = new byte[] {(byte) 0xa0, 0x03, 0x02, 0x01, 0x02};
    private static final byte[] OID_COMMON_NAME = new byte[] {0x06, 0x03, 0x55, 0x04, 0x03};

    private ArtemisCrypto() {}

    /**
     * Generates a real 2048-bit RSA keypair and self-signed X.509 v3 certificate.
     * Returns [certPem, keyPem, certDerSha256Hex, error].
     */
    public static String[] generateClientCertAndKey(String commonName) {
        try {
            KeyPairGenerator kpg = KeyPairGenerator.getInstance("RSA");
            kpg.initialize(2048, RNG);
            KeyPair kp = kpg.generateKeyPair();

            byte[] serial = new byte[16];
            RNG.nextBytes(serial);
            serial[0] = (byte) ((serial[0] & 0x7f) | 0x01);

            byte[] tbs = buildTbsCertificate(
                    (commonName == null || commonName.isEmpty()) ? "NVIDIA GameStream Client" : commonName,
                    serial,
                    kp.getPublic().getEncoded());

            Signature signer = Signature.getInstance("SHA256withRSA");
            signer.initSign(kp.getPrivate(), RNG);
            signer.update(tbs);
            byte[] sig = signer.sign();

            byte[] certDer = assembleCertificate(tbs, sig);

            // Validate the generated DER certificate with Android's X.509 parser.
            CertificateFactory cf = CertificateFactory.getInstance("X.509");
            cf.generateCertificate(new ByteArrayInputStream(certDer));

            byte[] digest = MessageDigest.getInstance("SHA-256").digest(certDer);
            String certPem = derToPem(certDer, "CERTIFICATE");
            String keyPem = derToPem(kp.getPrivate().getEncoded(), "PRIVATE KEY");
            return new String[] {certPem, keyPem, toHexLower(digest), ""};
        } catch (Exception e) {
            return new String[] {"", "", "", describe(e)};
        }
    }

    public static byte[] randomBytes(int count) {
        byte[] out = new byte[Math.max(0, count)];
        if (out.length > 0) {
            RNG.nextBytes(out);
        }
        return out;
    }

    public static byte[] aes128Ecb(byte[] key, byte[] input, boolean encrypt) throws Exception {
        Cipher cipher = Cipher.getInstance("AES/ECB/NoPadding");
        cipher.init(encrypt ? Cipher.ENCRYPT_MODE : Cipher.DECRYPT_MODE, new SecretKeySpec(key, "AES"));
        return cipher.doFinal(input);
    }

    public static byte[] rsaSha256Sign(String keyPem, byte[] data) throws Exception {
        PrivateKey privateKey = parsePrivateKey(keyPem);
        Signature sig = Signature.getInstance("SHA256withRSA");
        sig.initSign(privateKey, RNG);
        sig.update(data);
        return sig.sign();
    }

    public static boolean rsaVerifyCert(String certPem, byte[] data, byte[] signature, boolean sha256)
            throws Exception {
        X509Certificate cert = parseCertificate(certPem);
        Signature sig = Signature.getInstance(sha256 ? "SHA256withRSA" : "SHA1withRSA");
        sig.initVerify(cert.getPublicKey());
        sig.update(data);
        return sig.verify(signature);
    }

    /**
     * Mutual-TLS HTTPS GET to Sunshine / Apollo port 47984 with client certificate authentication
     * and optional server certificate DER pinning. Returns [statusCode, body, error].
     */
    public static String[] mutualTlsHttpGet(String urlStr, String clientCertPem, String clientKeyPem,
                                            String pinnedServerCertPem, int timeoutSeconds) {
        HttpsURLConnection conn = null;
        try {
            X509Certificate clientCert = parseCertificate(clientCertPem);
            PrivateKey clientKey = parsePrivateKey(clientKeyPem);
            final byte[] pinnedDer = (pinnedServerCertPem != null && !pinnedServerCertPem.isEmpty())
                    ? pemToDer(pinnedServerCertPem)
                    : null;

            KeyStore ks = KeyStore.getInstance("PKCS12");
            ks.load(null, null);
            ks.setKeyEntry("client", clientKey, new char[0], new Certificate[] {clientCert});

            KeyManagerFactory kmf = KeyManagerFactory.getInstance(KeyManagerFactory.getDefaultAlgorithm());
            kmf.init(ks, new char[0]);

            TrustManager[] trustManagers = new TrustManager[] {
                new X509TrustManager() {
                    @Override
                    public void checkClientTrusted(X509Certificate[] chain, String authType) {}

                    @Override
                    public void checkServerTrusted(X509Certificate[] chain, String authType)
                            throws CertificateException {
                        if (pinnedDer != null) {
                            if (chain == null || chain.length == 0
                                    || !Arrays.equals(chain[0].getEncoded(), pinnedDer)) {
                                throw new CertificateException(
                                        "Host TLS certificate did not match paired certificate.");
                            }
                        }
                    }

                    @Override
                    public X509Certificate[] getAcceptedIssuers() {
                        return new X509Certificate[0];
                    }
                }
            };

            SSLContext ssl = SSLContext.getInstance("TLS");
            ssl.init(kmf.getKeyManagers(), trustManagers, RNG);

            URL url = new URL(urlStr);
            conn = (HttpsURLConnection) url.openConnection();
            conn.setSSLSocketFactory(ssl.getSocketFactory());
            conn.setHostnameVerifier((hostname, session) -> true);
            conn.setInstanceFollowRedirects(false);
            int ms = Math.max(1, timeoutSeconds) * 1000;
            conn.setConnectTimeout(ms);
            conn.setReadTimeout(ms);
            conn.setRequestMethod("GET");
            conn.setRequestProperty("User-Agent", "EmuDEN");
            conn.setRequestProperty("Connection", "close");

            int code = conn.getResponseCode();
            InputStream stream = code >= 400 ? conn.getErrorStream() : conn.getInputStream();
            String body = stream != null ? readAllUtf8(stream) : "";
            return new String[] {String.valueOf(code), body, ""};
        } catch (Exception e) {
            return new String[] {"0", "", describe(e)};
        } finally {
            if (conn != null) {
                conn.disconnect();
            }
        }
    }

    /**
     * Binary-safe mutual-TLS HTTP/1.1 GET for endpoints like /appasset that return JPEG/PNG bytes.
     * Returns [Integer statusCode, byte[] bodyBytes, String error].
     */
    public static Object[] mutualTlsHttpGetRaw(String urlStr, String clientCertPem, String clientKeyPem,
                                               String pinnedServerCertPem, int timeoutSeconds) {
        HttpsURLConnection conn = null;
        try {
            X509Certificate clientCert = parseCertificate(clientCertPem);
            PrivateKey clientKey = parsePrivateKey(clientKeyPem);
            final byte[] pinnedDer = (pinnedServerCertPem != null && !pinnedServerCertPem.isEmpty())
                    ? pemToDer(pinnedServerCertPem)
                    : null;

            KeyStore ks = KeyStore.getInstance("PKCS12");
            ks.load(null, null);
            ks.setKeyEntry("client", clientKey, new char[0], new Certificate[] {clientCert});

            KeyManagerFactory kmf = KeyManagerFactory.getInstance(KeyManagerFactory.getDefaultAlgorithm());
            kmf.init(ks, new char[0]);

            TrustManager[] trustManagers = new TrustManager[] {
                new X509TrustManager() {
                    @Override
                    public void checkClientTrusted(X509Certificate[] chain, String authType) {}

                    @Override
                    public void checkServerTrusted(X509Certificate[] chain, String authType)
                            throws CertificateException {
                        if (pinnedDer != null) {
                            if (chain == null || chain.length == 0
                                    || !Arrays.equals(chain[0].getEncoded(), pinnedDer)) {
                                throw new CertificateException(
                                        "Host TLS certificate did not match paired certificate.");
                            }
                        }
                    }

                    @Override
                    public X509Certificate[] getAcceptedIssuers() {
                        return new X509Certificate[0];
                    }
                }
            };

            SSLContext ssl = SSLContext.getInstance("TLS");
            ssl.init(kmf.getKeyManagers(), trustManagers, RNG);

            URL url = new URL(urlStr);
            conn = (HttpsURLConnection) url.openConnection();
            conn.setSSLSocketFactory(ssl.getSocketFactory());
            conn.setHostnameVerifier((hostname, session) -> true);
            conn.setInstanceFollowRedirects(false);
            int ms = Math.max(1, timeoutSeconds) * 1000;
            conn.setConnectTimeout(ms);
            conn.setReadTimeout(ms);
            conn.setRequestMethod("GET");
            conn.setRequestProperty("User-Agent", "EmuDEN");
            conn.setRequestProperty("Connection", "close");

            int code = conn.getResponseCode();
            InputStream stream = code >= 400 ? conn.getErrorStream() : conn.getInputStream();
            byte[] bodyBytes = stream != null ? readToEof(stream) : new byte[0];
            return new Object[] {Integer.valueOf(code), bodyBytes, ""};
        } catch (Exception e) {
            return new Object[] {Integer.valueOf(0), new byte[0], describe(e)};
        } finally {
            if (conn != null) {
                conn.disconnect();
            }
        }
    }

    /**
     * Plain HTTP/1.1 GET over a raw TCP Socket so LAN Sunshine/Apollo port 47989 pairing works on
     * Android even though network_security.xml disables cleartext for HttpURLConnection/WebView.
     * Returns [statusCode, body, error].
     */
    public static String[] plainHttpGet(String urlStr, int timeoutSeconds) {
        try {
            URL url = new URL(urlStr);
            String host = url.getHost();
            int port = url.getPort() > 0 ? url.getPort() : 80;
            String path = url.getFile();
            if (path == null || path.isEmpty()) {
                path = "/";
            }
            int ms = Math.max(1, timeoutSeconds) * 1000;
            try (Socket sock = new Socket()) {
                sock.connect(new InetSocketAddress(host, port), Math.min(ms, 8000));
                sock.setSoTimeout(ms);

                String req = "GET " + path + " HTTP/1.1\r\n"
                        + "Host: " + host + ":" + port + "\r\n"
                        + "User-Agent: EmuDEN\r\n"
                        + "Connection: close\r\n\r\n";
                OutputStream out = sock.getOutputStream();
                out.write(req.getBytes(StandardCharsets.US_ASCII));
                out.flush();

                BufferedInputStream in = new BufferedInputStream(sock.getInputStream());
                String statusLine = readLine(in);
                if (statusLine == null || !statusLine.startsWith("HTTP/")) {
                    return new String[] {"0", "", "Invalid HTTP response from host."};
                }
                int statusCode = 0;
                String[] parts = statusLine.split(" ");
                if (parts.length >= 2) {
                    statusCode = Integer.parseInt(parts[1].trim());
                }

                long contentLength = -1;
                boolean chunked = false;
                while (true) {
                    String line = readLine(in);
                    if (line == null || line.isEmpty()) {
                        break;
                    }
                    int colon = line.indexOf(':');
                    if (colon > 0) {
                        String name = line.substring(0, colon).trim().toLowerCase(Locale.ROOT);
                        String val = line.substring(colon + 1).trim();
                        if (name.equals("content-length")) {
                            contentLength = Long.parseLong(val);
                        } else if (name.equals("transfer-encoding")
                                && val.toLowerCase(Locale.ROOT).contains("chunked")) {
                            chunked = true;
                        }
                    }
                }

                byte[] bodyBytes;
                if (chunked) {
                    bodyBytes = readChunked(in);
                } else if (contentLength >= 0) {
                    bodyBytes = readExact(in, (int) Math.min(contentLength, MAX_BODY_BYTES));
                } else {
                    bodyBytes = readToEof(in);
                }
                return new String[] {
                    String.valueOf(statusCode),
                    new String(bodyBytes, StandardCharsets.UTF_8),
                    ""
                };
            }
        } catch (Exception e) {
            return new String[] {"0", "", describe(e)};
        }
    }

    // --- ASN.1 DER / PEM / HTTP stream helpers --------------------------------------------------

    private static byte[] buildTbsCertificate(String commonName, byte[] serial, byte[] spkiDer) {
        byte[] cnBytes = commonName.getBytes(StandardCharsets.UTF_8);
        byte[] atv = wrapDer(0x30, concat(OID_COMMON_NAME, wrapDer(0x0c, cnBytes)));
        byte[] name = wrapDer(0x30, wrapDer(0x31, atv));

        long nowMs = System.currentTimeMillis();
        byte[] notBefore = encodeDerTime(new Date(nowMs - 86_400_000L));
        byte[] notAfter = encodeDerTime(new Date(nowMs + 20L * 365L * 86_400_000L));
        byte[] validity = wrapDer(0x30, concat(notBefore, notAfter));

        byte[] tbsBody = concat(
                VERSION_V3,
                encodePositiveInt(serial),
                SHA256_WITH_RSA_ALG_ID,
                name,
                validity,
                name,
                spkiDer);
        return wrapDer(0x30, tbsBody);
    }

    private static byte[] assembleCertificate(byte[] tbs, byte[] sig) {
        byte[] bitStringBody = new byte[sig.length + 1];
        bitStringBody[0] = 0x00;
        System.arraycopy(sig, 0, bitStringBody, 1, sig.length);
        byte[] sigBits = wrapDer(0x03, bitStringBody);
        return wrapDer(0x30, concat(tbs, SHA256_WITH_RSA_ALG_ID, sigBits));
    }

    private static byte[] encodeDerTime(Date date) {
        SimpleDateFormat yearFmt = new SimpleDateFormat("yyyy", Locale.US);
        yearFmt.setTimeZone(TimeZone.getTimeZone("UTC"));
        int year = Integer.parseInt(yearFmt.format(date));
        boolean utc = year >= 1950 && year < 2050;
        SimpleDateFormat fmt = new SimpleDateFormat(utc ? "yyMMddHHmmss'Z'" : "yyyyMMddHHmmss'Z'", Locale.US);
        fmt.setTimeZone(TimeZone.getTimeZone("UTC"));
        byte[] bytes = fmt.format(date).getBytes(StandardCharsets.US_ASCII);
        return wrapDer(utc ? 0x17 : 0x18, bytes);
    }

    private static byte[] encodePositiveInt(byte[] raw) {
        int start = 0;
        while (start + 1 < raw.length && raw[start] == 0) {
            start++;
        }
        boolean pad = (raw[start] & 0x80) != 0;
        int len = (raw.length - start) + (pad ? 1 : 0);
        byte[] body = new byte[len];
        System.arraycopy(raw, start, body, pad ? 1 : 0, raw.length - start);
        return wrapDer(0x02, body);
    }

    private static byte[] wrapDer(int tag, byte[] body) {
        ByteArrayOutputStream out = new ByteArrayOutputStream(body.length + 6);
        out.write(tag);
        int len = body.length;
        if (len < 0x80) {
            out.write(len);
        } else if (len <= 0xff) {
            out.write(0x81);
            out.write(len);
        } else if (len <= 0xffff) {
            out.write(0x82);
            out.write((len >> 8) & 0xff);
            out.write(len & 0xff);
        } else {
            out.write(0x83);
            out.write((len >> 16) & 0xff);
            out.write((len >> 8) & 0xff);
            out.write(len & 0xff);
        }
        out.write(body, 0, body.length);
        return out.toByteArray();
    }

    private static byte[] concat(byte[]... arrays) {
        int total = 0;
        for (byte[] a : arrays) {
            total += a.length;
        }
        byte[] out = new byte[total];
        int pos = 0;
        for (byte[] a : arrays) {
            System.arraycopy(a, 0, out, pos, a.length);
            pos += a.length;
        }
        return out;
    }

    private static byte[] pemToDer(String pem) {
        String cleaned = pem
                .replaceAll("-----BEGIN [^-]+-----", "")
                .replaceAll("-----END [^-]+-----", "")
                .replaceAll("\\s+", "");
        return Base64.getDecoder().decode(cleaned);
    }

    private static String derToPem(byte[] der, String label) {
        String b64 = Base64.getMimeEncoder(64, new byte[] {'\n'}).encodeToString(der);
        return "-----BEGIN " + label + "-----\n" + b64 + "\n-----END " + label + "-----\n";
    }

    private static X509Certificate parseCertificate(String certPem) throws Exception {
        byte[] der = pemToDer(certPem);
        CertificateFactory cf = CertificateFactory.getInstance("X.509");
        return (X509Certificate) cf.generateCertificate(new ByteArrayInputStream(der));
    }

    private static PrivateKey parsePrivateKey(String keyPem) throws Exception {
        byte[] der = pemToDer(keyPem);
        KeyFactory kf = KeyFactory.getInstance("RSA");
        return kf.generatePrivate(new PKCS8EncodedKeySpec(der));
    }

    private static String toHexLower(byte[] bytes) {
        char[] hex = "0123456789abcdef".toCharArray();
        char[] out = new char[bytes.length * 2];
        for (int i = 0; i < bytes.length; i++) {
            int v = bytes[i] & 0xff;
            out[i * 2] = hex[v >>> 4];
            out[i * 2 + 1] = hex[v & 0x0f];
        }
        return new String(out);
    }

    private static String readAllUtf8(InputStream in) throws Exception {
        return new String(readToEof(in), StandardCharsets.UTF_8);
    }

    private static byte[] readToEof(InputStream in) throws Exception {
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        byte[] buf = new byte[8192];
        int n;
        while ((n = in.read(buf)) > 0) {
            if (out.size() + n > MAX_BODY_BYTES) {
                throw new IllegalStateException("Response exceeded size limit.");
            }
            out.write(buf, 0, n);
        }
        return out.toByteArray();
    }

    private static byte[] readExact(InputStream in, int length) throws Exception {
        byte[] out = new byte[length];
        int off = 0;
        while (off < length) {
            int n = in.read(out, off, length - off);
            if (n < 0) {
                return Arrays.copyOf(out, off);
            }
            off += n;
        }
        return out;
    }

    private static byte[] readChunked(InputStream in) throws Exception {
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        while (true) {
            String sizeLine = readLine(in);
            if (sizeLine == null) {
                break;
            }
            int semi = sizeLine.indexOf(';');
            if (semi >= 0) {
                sizeLine = sizeLine.substring(0, semi);
            }
            int chunkSize = Integer.parseInt(sizeLine.trim(), 16);
            if (chunkSize == 0) {
                break;
            }
            if (out.size() + chunkSize > MAX_BODY_BYTES) {
                throw new IllegalStateException("Chunked response exceeded size limit.");
            }
            byte[] chunk = readExact(in, chunkSize);
            out.write(chunk);
            readLine(in); // trailing CRLF
        }
        return out.toByteArray();
    }

    private static String readLine(InputStream in) throws Exception {
        ByteArrayOutputStream line = new ByteArrayOutputStream();
        int prev = -1;
        int cur;
        while ((cur = in.read()) != -1) {
            if (cur == '\n') {
                byte[] arr = line.toByteArray();
                int len = arr.length;
                if (len > 0 && arr[len - 1] == '\r') {
                    len--;
                }
                return new String(arr, 0, len, StandardCharsets.ISO_8859_1);
            }
            line.write(cur);
            prev = cur;
        }
        if (prev == -1 && line.size() == 0) {
            return null;
        }
        return new String(line.toByteArray(), StandardCharsets.ISO_8859_1);
    }

    private static String describe(Exception e) {
        String msg = e.getMessage();
        return (msg == null || msg.isEmpty()) ? e.getClass().getSimpleName() : msg;
    }
}
