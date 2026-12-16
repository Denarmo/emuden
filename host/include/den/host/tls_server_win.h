// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "den/base/result.h"

namespace den::host {

struct HttpServerRequest {
    std::string method;
    std::string path;
    std::string query;
    std::map<std::string, std::string> headers;
    std::string client_address;
    std::string client_cert_fingerprint;
};

struct HttpServerResponse {
    int status_code = 200;
    std::string content_type = "application/xml";
    std::vector<std::uint8_t> body;

    static HttpServerResponse Text(int code, std::string_view type, std::string_view text) {
        HttpServerResponse r;
        r.status_code = code;
        r.content_type = std::string(type);
        r.body.assign(text.begin(), text.end());
        return r;
    }

    static HttpServerResponse Bytes(int code, std::string_view type, std::vector<std::uint8_t> data) {
        HttpServerResponse r;
        r.status_code = code;
        r.content_type = std::string(type);
        r.body = std::move(data);
        return r;
    }
};

using HttpRequestHandler = std::function<HttpServerResponse(const HttpServerRequest&)>;

/// Windows SChannel mutual-TLS HTTPS (or plain HTTP when `use_tls == false`) server.
class WinHttpServer {
public:
    WinHttpServer();
    ~WinHttpServer();

    WinHttpServer(const WinHttpServer&) = delete;
    WinHttpServer& operator=(const WinHttpServer&) = delete;

    Status Start(std::uint16_t port,
                 bool use_tls,
                 std::string_view server_cert_pem,
                 std::string_view server_key_pem,
                 HttpRequestHandler handler);
    void Stop();

    std::uint16_t Port() const {
        return bound_port_.load();
    }
    bool Running() const {
        return running_.load();
    }

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::atomic<std::uint16_t> bound_port_{0};
    std::atomic<bool> running_{false};
};

} // namespace den::host
