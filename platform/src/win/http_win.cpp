// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <windows.h>
#include <winhttp.h>

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <system_error>

#include "den/base/files.h"
#include "den/platform/pal.h"

namespace den::pal {

namespace {

constexpr int MAX_REDIRECTS = 10;

std::wstring Widen(const std::string& text) {
    if (text.empty()) {
        return {};
    }
    const int size = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    std::wstring out(static_cast<std::size_t>(size), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size);
    return out;
}

std::string Narrow(const std::wstring& text) {
    if (text.empty()) {
        return {};
    }
    const int size = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0,
                                         nullptr, nullptr);
    std::string out(static_cast<std::size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size, nullptr,
                        nullptr);
    return out;
}

std::string LowerAscii(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return text;
}

std::string TrimAscii(std::string_view text) {
    while (!text.empty() && static_cast<unsigned char>(text.front()) <= 0x20) {
        text.remove_prefix(1);
    }
    while (!text.empty() && static_cast<unsigned char>(text.back()) <= 0x20) {
        text.remove_suffix(1);
    }
    return std::string(text);
}

struct CrackedUrl {
    bool valid = false;
    bool https = false;
    INTERNET_PORT port = 0;
    std::wstring host;
    std::wstring path;
};

CrackedUrl Crack(const std::string& url) {
    CrackedUrl out;
    const std::wstring wide = Widen(url);
    URL_COMPONENTS parts{};
    parts.dwStructSize = sizeof(parts);
    wchar_t host[256];
    wchar_t path[4096];
    parts.lpszHostName = host;
    parts.dwHostNameLength = 256;
    parts.lpszUrlPath = path;
    parts.dwUrlPathLength = 4096;
    if (!WinHttpCrackUrl(wide.c_str(), 0, 0, &parts)) {
        return out;
    }
    out.valid = parts.nScheme == INTERNET_SCHEME_HTTPS || parts.nScheme == INTERNET_SCHEME_HTTP;
    out.https = parts.nScheme == INTERNET_SCHEME_HTTPS;
    out.port = parts.nPort;
    out.host.assign(parts.lpszHostName, parts.dwHostNameLength);
    out.path.assign(parts.lpszUrlPath, parts.dwUrlPathLength);
    if (out.path.empty()) {
        out.path = L"/";
    }
    return out;
}

std::string OriginOf(const CrackedUrl& parts) {
    if (!parts.valid) {
        return {};
    }
    const std::string scheme = parts.https ? "https" : "http";
    const INTERNET_PORT default_port = parts.https ? 443 : 80;
    std::string origin = scheme + "://" + Narrow(parts.host);
    if (parts.port != 0 && parts.port != default_port) {
        origin += ":" + std::to_string(parts.port);
    }
    return origin;
}

bool SameOrigin(const CrackedUrl& a, const CrackedUrl& b) {
    return a.valid && b.valid && a.https == b.https && a.port == b.port &&
           LowerAscii(Narrow(a.host)) == LowerAscii(Narrow(b.host));
}

std::string ResolveRedirectUrl(const std::string& base, const CrackedUrl& base_parts, const std::string& location) {
    const std::string trimmed = TrimAscii(location);
    if (trimmed.empty()) {
        return {};
    }
    const std::string lower = LowerAscii(trimmed);
    if (lower.starts_with("https://") || lower.starts_with("http://")) {
        return trimmed;
    }
    if (!base_parts.valid) {
        return {};
    }
    const std::string scheme = base_parts.https ? "https" : "http";
    if (trimmed.starts_with("//")) {
        return scheme + ":" + trimmed;
    }
    const std::string origin = OriginOf(base_parts);
    if (trimmed.starts_with("/")) {
        return origin + trimmed;
    }
    // Relative to current path directory.
    const std::size_t q = base.find_first_of("?#");
    const std::string no_query = q == std::string::npos ? base : base.substr(0, q);
    const std::size_t scheme_sep = no_query.find("://");
    const std::size_t authority_end =
        scheme_sep == std::string::npos ? no_query.size() : no_query.find('/', scheme_sep + 3);
    if (authority_end == std::string::npos) {
        return origin + "/" + trimmed;
    }
    const std::size_t last_slash = no_query.rfind('/');
    if (last_slash == std::string::npos || last_slash < authority_end) {
        return origin + "/" + trimmed;
    }
    return no_query.substr(0, last_slash + 1) + trimmed;
}

struct Handle {
    HINTERNET h = nullptr;
    ~Handle() {
        if (h) {
            WinHttpCloseHandle(h);
        }
    }
};

HttpResponse Fail(const char* what) {
    HttpResponse response;
    response.error = std::string(what) + " failed (" + std::to_string(GetLastError()) + ")";
    return response;
}

// The raw header block after the status line: "Name: value" lines.
void ReadHeaders(HINTERNET call, HttpResponse& response) {
    DWORD size = 0;
    WinHttpQueryHeaders(call, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX, nullptr, &size,
                        WINHTTP_NO_HEADER_INDEX);
    if (size == 0) {
        return;
    }
    std::wstring raw(size / sizeof(wchar_t) + 1, L'\0');
    if (!WinHttpQueryHeaders(call, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX, raw.data(),
                             &size, WINHTTP_NO_HEADER_INDEX)) {
        return;
    }
    raw.resize(size / sizeof(wchar_t));
    const std::string text = Narrow(raw);
    std::size_t at = text.find("\r\n"); // skips the status line
    while (at != std::string::npos && at + 2 < text.size()) {
        const std::size_t start = at + 2;
        at = text.find("\r\n", start);
        const std::string line = text.substr(start, at == std::string::npos ? std::string::npos : at - start);
        const std::size_t colon = line.find(':');
        if (colon == std::string::npos || colon == 0) {
            continue;
        }
        std::string name = LowerAscii(line.substr(0, colon));
        std::string value = line.substr(colon + 1);
        const std::size_t first = value.find_first_not_of(' ');
        value = first == std::string::npos ? std::string() : value.substr(first);
        response.headers.emplace_back(std::move(name), std::move(value));
    }
}

// Sends the request with its body (from memory or streamed from a file).
bool Send(HINTERNET call, const HttpRequest& request, std::wstring headers, HttpResponse& response) {
    std::ifstream file;
    const std::uint64_t length = HttpBodySize(request);
    if (!request.body_file.empty()) {
        file.open(request.body_file, std::ios::binary);
        file.seekg(static_cast<std::streamoff>(request.body_offset));
        if (!file) {
            response.error = "could not read " + PathToUtf8(request.body_file);
            return false;
        }
    }
    DWORD total = static_cast<DWORD>(length);
    if (length > 0xFFFFFFFFull) {
        headers += L"Content-Length: " + std::to_wstring(length) + L"\r\n";
        total = WINHTTP_IGNORE_REQUEST_TOTAL_LENGTH;
    }
    const bool streamed = !request.body_file.empty();
    LPVOID optional = !streamed && !request.body.empty() ? const_cast<char*>(request.body.data())
                                                           : WINHTTP_NO_REQUEST_DATA;
    const DWORD optional_size = !streamed ? static_cast<DWORD>(request.body.size()) : 0;
    if (!WinHttpSendRequest(call, headers.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : headers.c_str(),
                            static_cast<DWORD>(-1), optional, optional_size, total, 0)) {
        response = Fail("the request");
        return false;
    }
    if (streamed) {
        std::string buffer(1u << 16, '\0');
        std::uint64_t left = length;
        while (file && left > 0) {
            file.read(buffer.data(), static_cast<std::streamsize>(std::min<std::uint64_t>(buffer.size(), left)));
            const auto got = static_cast<DWORD>(file.gcount());
            if (got == 0) {
                break;
            }
            left -= got;
            DWORD written = 0;
            if (got > 0 && !WinHttpWriteData(call, buffer.data(), got, &written)) {
                response = Fail("sending the file");
                return false;
            }
        }
    }
    if (!WinHttpReceiveResponse(call, nullptr)) {
        response = Fail("the request");
        return false;
    }
    return true;
}

} // namespace

HttpResponse HttpGet(const HttpRequest& request) {
    Handle session;
    session.h = WinHttpOpen(L"EmuDEN", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                            WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session.h) {
        return Fail("WinHttpOpen");
    }
    const int ms = request.timeout_seconds * 1000;
    WinHttpSetTimeouts(session.h, ms, ms, ms, ms);

    HttpRequest current = request;
    if (current.method.empty()) {
        current.method = "GET";
    }

    for (int hop = 0; ; ++hop) {
        const CrackedUrl parts = Crack(current.url);
        if (!parts.valid) {
            return Fail("parsing the address");
        }

        Handle connect;
        connect.h = WinHttpConnect(session.h, parts.host.c_str(), parts.port, 0);
        if (!connect.h) {
            return Fail("connecting");
        }
        const std::wstring method = Widen(current.method);
        Handle call;
        call.h = WinHttpOpenRequest(connect.h, method.c_str(), parts.path.c_str(), nullptr, WINHTTP_NO_REFERER,
                                    WINHTTP_DEFAULT_ACCEPT_TYPES, parts.https ? WINHTTP_FLAG_SECURE : 0);
        if (!call.h) {
            return Fail("opening the request");
        }

        // Disable automatic WinHTTP redirects: WinHTTP treats HTTP 308 without a Location header
        // (such as Google Drive's 308 Resume Incomplete) as ERROR_WINHTTP_REDIRECT_FAILED (12156).
        // Handle true redirects manually below when Location is present.
        DWORD redirect = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
        WinHttpSetOption(call.h, WINHTTP_OPTION_REDIRECT_POLICY, &redirect, sizeof(redirect));
        if (parts.https && current.loopback_any_certificate && IsLoopbackUrl(current.url)) {
            DWORD flags = SECURITY_FLAG_IGNORE_UNKNOWN_CA | SECURITY_FLAG_IGNORE_CERT_DATE_INVALID |
                          SECURITY_FLAG_IGNORE_CERT_CN_INVALID | SECURITY_FLAG_IGNORE_CERT_WRONG_USAGE;
            WinHttpSetOption(call.h, WINHTTP_OPTION_SECURITY_FLAGS, &flags, sizeof(flags));
        }
        DWORD decompress = WINHTTP_DECOMPRESSION_FLAG_ALL;
        WinHttpSetOption(call.h, WINHTTP_OPTION_DECOMPRESSION, &decompress, sizeof(decompress));

        std::wstring headers;
        for (const auto& [name, value] : current.headers) {
            headers += Widen(name) + L": " + Widen(value) + L"\r\n";
        }
        HttpResponse response;
        if (!Send(call.h, current, std::move(headers), response)) {
            return response;
        }

        DWORD status = 0;
        DWORD size = sizeof(status);
        WinHttpQueryHeaders(call.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX);
        response.status = static_cast<int>(status);
        ReadHeaders(call.h, response);

        const std::string location = response.Header("location");
        const bool is_redirect = status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
        if (current.follow_redirects && is_redirect && !location.empty() && hop < MAX_REDIRECTS) {
            const std::string next_url = ResolveRedirectUrl(current.url, parts, location);
            const CrackedUrl next_parts = Crack(next_url);
            if (!next_parts.valid) {
                return Fail("parsing the redirect address");
            }
            if (!SameOrigin(parts, next_parts)) {
                std::erase_if(current.headers, [](const auto& h) {
                    const std::string low = LowerAscii(h.first);
                    return low == "authorization" || low == "cookie";
                });
            }
            if (status == 303 || ((status == 301 || status == 302) && current.method == "POST")) {
                current.method = "GET";
                current.body.clear();
                current.body_file.clear();
                current.body_offset = 0;
                current.body_length = 0;
                std::erase_if(current.headers, [](const auto& h) { return LowerAscii(h.first) == "content-type"; });
            }
            current.url = next_url;
            continue;
        }

        std::uint64_t total = 0;
        wchar_t length[32];
        size = sizeof(length);
        if (WinHttpQueryHeaders(call.h, WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_HEADER_NAME_BY_INDEX,
                                length, &size, WINHTTP_NO_HEADER_INDEX)) {
            total = _wcstoui64(length, nullptr, 10);
        }

        const bool to_file = !current.to_file.empty() && response.status >= 200 && response.status < 300;
        std::filesystem::path part = current.to_file;
        part += ".part";
        std::ofstream file;
        if (to_file) {
            file.open(part, std::ios::binary | std::ios::trunc);
            if (!file) {
                response.error = "could not write " + PathToUtf8(part);
                return response;
            }
        }
        std::string buffer(1u << 16, '\0');
        for (;;) {
            DWORD read = 0;
            if (!WinHttpReadData(call.h, buffer.data(), static_cast<DWORD>(buffer.size()), &read)) {
                response.error = "reading the answer failed (" + std::to_string(GetLastError()) + ")";
                break;
            }
            if (read == 0) {
                break;
            }
            response.received += read;
            if (to_file) {
                file.write(buffer.data(), read);
                if (!file) {
                    response.error = "could not write " + PathToUtf8(part);
                    break;
                }
            } else if (response.body.size() + read > current.max_body) {
                response.error = "the answer is larger than allowed";
                break;
            } else {
                response.body.append(buffer.data(), read);
            }
            if (current.progress && !current.progress(response.received, total)) {
                response.error = "cancelled";
                break;
            }
        }
        if (to_file) {
            file.close();
            std::error_code ec;
            if (response.error.empty()) {
                std::filesystem::rename(part, current.to_file, ec);
                if (ec) {
                    response.error = "could not rename " + PathToUtf8(part);
                }
            }
            if (!response.error.empty()) {
                std::filesystem::remove(part, ec);
            }
        }
        return response;
    }
}

} // namespace den::pal
