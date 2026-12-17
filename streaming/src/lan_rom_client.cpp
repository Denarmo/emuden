// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "den/streaming/lan_rom_client.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <format>
#include <fstream>
#include <set>
#include <system_error>

#include "den/base/files.h"
#include "den/base/json.h"
#include "den/platform/net.h"
#include "den/streaming/moonlight_protocol.h"
#include "den/streaming/reverse_bridge.h"

namespace den::streaming {

namespace {

std::string UrlEncode(std::string_view value) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(value.size() * 3);
    for (const unsigned char c : value) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[(c >> 4) & 0x0Fu]);
            out.push_back(kHex[c & 0x0Fu]);
        }
    }
    return out;
}

struct HttpHead {
    int status_code = 0;
    bool has_content_length = false;
    std::uint64_t content_length = 0;
    std::uint64_t total_size = 0;
    std::size_t header_bytes = 0;
};

bool ParseHttpHead(std::string_view raw, HttpHead& out) {
    const std::size_t sep = raw.find("\r\n\r\n");
    if (sep == std::string_view::npos) {
        return false;
    }
    out = {};
    out.header_bytes = sep + 4;
    const std::string_view header_block = raw.substr(0, sep);
    const std::size_t line_end = header_block.find("\r\n");
    const std::string_view status_line =
        line_end == std::string_view::npos ? header_block : header_block.substr(0, line_end);
    const std::size_t sp1 = status_line.find(' ');
    if (sp1 == std::string_view::npos) {
        return false;
    }
    const std::string code_str = Trim(status_line.substr(sp1 + 1));
    out.status_code = std::atoi(code_str.substr(0, 3).c_str());

    std::size_t pos = line_end == std::string_view::npos ? header_block.size() : line_end + 2;
    while (pos < header_block.size()) {
        std::size_t next = header_block.find("\r\n", pos);
        if (next == std::string_view::npos) {
            next = header_block.size();
        }
        const std::string_view line = header_block.substr(pos, next - pos);
        if (const std::size_t colon = line.find(':'); colon != std::string_view::npos) {
            const std::string key = ToLower(Trim(line.substr(0, colon)));
            const std::string val = Trim(line.substr(colon + 1));
            if (key == "content-length") {
                out.content_length = std::strtoull(val.c_str(), nullptr, 10);
                out.has_content_length = true;
            } else if (key == "content-range") {
                if (const std::size_t slash = val.rfind('/'); slash != std::string::npos) {
                    const std::string total_str = val.substr(slash + 1);
                    if (total_str != "*") {
                        out.total_size = std::strtoull(total_str.c_str(), nullptr, 10);
                    }
                }
            }
        }
        pos = next + 2;
    }
    if (out.total_size == 0 && out.has_content_length) {
        out.total_size = out.content_length;
    }
    return out.status_code > 0;
}

bool ReceiveHeaders(pal::net::TcpSocket& sock,
                    std::vector<std::uint8_t>& buffer,
                    HttpHead& head,
                    const std::atomic<bool>* cancel) {
    std::array<std::uint8_t, 4096> tmp{};
    while (buffer.size() < 64u * 1024u) {
        if (cancel && cancel->load()) {
            return false;
        }
        const std::string_view view(reinterpret_cast<const char*>(buffer.data()), buffer.size());
        if (ParseHttpHead(view, head)) {
            return true;
        }
        const long n = sock.Receive(tmp);
        if (n <= 0) {
            return false;
        }
        buffer.insert(buffer.end(), tmp.begin(), tmp.begin() + n);
    }
    return false;
}

} // namespace

std::vector<LanRomHostEndpoint> DiscoverLanRomHosts(const std::vector<HostProfile>& saved_hosts,
                                                    int mdns_timeout_ms) {
    std::vector<LanRomHostEndpoint> out;
    auto add_unique = [&](const std::string& name, const std::string& addr, std::uint16_t port) {
        if (addr.empty() || port == 0) {
            return;
        }
        const bool exists = std::any_of(out.begin(), out.end(), [&](const LanRomHostEndpoint& e) {
            return e.address == addr && e.rom_port == port;
        });
        if (!exists) {
            out.push_back({name.empty() ? addr : name, addr, port});
        }
    };

    for (const HostProfile& host : saved_hosts) {
        const BridgedHostEndpoint ep = ResolveHostForBridge(host);
        if (ep.active && ep.rom_port != 0) {
            add_unique(host.name, ep.address, ep.rom_port);
            continue;
        }
        if (host.rom_port != 0) {
            add_unique(host.name, host.address, host.rom_port);
        } else if (host.paired && !host.address.empty()) {
            add_unique(host.name, host.address, DEFAULT_LAN_ROM_PORT);
        }
    }

    if (mdns_timeout_ms > 0) {
        for (const DiscoveredHost& host : DiscoverLanHosts(mdns_timeout_ms)) {
            const BridgedHostEndpoint ep = ReverseHostBridge::Global().ResolveByKey(
                host.unique_id, {}, host.address);
            if (ep.active && ep.rom_port != 0) {
                add_unique(host.name, ep.address, ep.rom_port);
                continue;
            }
            if (host.rom_port != 0) {
                add_unique(host.name, host.address, host.rom_port);
            } else if (host.is_emuden_host) {
                add_unique(host.name, host.address, DEFAULT_LAN_ROM_PORT);
            }
        }
    } else {
        for (const DiscoveredHost& host : ReverseHostBridge::Global().ListDiscoveredHosts()) {
            const BridgedHostEndpoint ep = ReverseHostBridge::Global().ResolveByKey(
                host.unique_id, {}, host.address);
            if (ep.active && ep.rom_port != 0) {
                add_unique(host.name, ep.address, ep.rom_port);
            }
        }
    }
    return out;
}

Result<std::vector<LanRomEntry>> ParseLanRomCatalogJson(std::string_view json_text,
                                                        std::string_view fallback_host_name,
                                                        std::string_view host_address,
                                                        std::uint16_t rom_port) {
    const std::optional<JsonValue> parsed = ParseJson(json_text);
    if (!parsed || parsed->kind != JsonValue::Kind::Object) {
        return Status::Fail("Invalid LAN ROM catalog JSON.");
    }
    const std::string host_name =
        !parsed->String("host").empty() ? parsed->String("host") : std::string(fallback_host_name);
    const JsonValue* list = parsed->Find("roms");
    if (!list || list->kind != JsonValue::Kind::Array) {
        return Status::Fail("LAN ROM catalog JSON is missing 'roms' array.");
    }
    std::vector<LanRomEntry> entries;
    entries.reserve(list->items.size());
    for (const JsonValue& item : list->items) {
        if (item.kind != JsonValue::Kind::Object) {
            continue;
        }
        LanRomEntry e;
        e.system = ToLower(Trim(item.String("system")));
        e.name = Trim(item.String("name"));
        e.filename = Trim(item.String("filename"));
        e.path = Trim(item.String("path"));
        if (const JsonValue* sz = item.Find("size"); sz && sz->kind == JsonValue::Kind::Number && sz->number >= 0.0) {
            e.size = static_cast<std::uint64_t>(sz->number);
        }
        if (const JsonValue* mt = item.Find("mtime"); mt && mt->kind == JsonValue::Kind::Number) {
            e.mtime = static_cast<std::int64_t>(mt->number);
        }
        e.host_name = host_name;
        e.host_address = std::string(host_address);
        e.rom_port = rom_port;
        if (!e.system.empty() && !e.path.empty()) {
            entries.push_back(std::move(e));
        }
    }
    return entries;
}

Result<std::vector<LanRomEntry>> FetchLanRomCatalog(const LanRomHostEndpoint& host, int timeout_ms) {
    if (host.address.empty() || host.rom_port == 0) {
        return Status::Fail("LAN ROM host address or port is empty.");
    }
    auto sock_res = pal::net::ConnectTcp(host.address, host.rom_port, timeout_ms);
    if (!sock_res) {
        return sock_res.status();
    }
    auto sock = sock_res.take();
    sock->SetTimeoutMs(timeout_ms);

    const std::string req = std::format(
        "GET /emuden/roms/catalog HTTP/1.1\r\n"
        "Host: {}:{}\r\n"
        "Connection: close\r\n\r\n",
        host.address, host.rom_port);
    if (!sock->SendText(req)) {
        return Status::Fail("Failed sending LAN catalog request to " + host.address);
    }

    std::vector<std::uint8_t> buf;
    HttpHead head;
    if (!ReceiveHeaders(*sock, buf, head, nullptr)) {
        return Status::Fail("Host did not reply with HTTP headers for LAN ROM catalog.");
    }
    if (head.status_code != 200) {
        return Status::Fail(std::format("Host rejected LAN ROM catalog (HTTP {}).", head.status_code));
    }

    std::string body(reinterpret_cast<const char*>(buf.data() + head.header_bytes), buf.size() - head.header_bytes);
    std::array<std::uint8_t, 16384> chunk{};
    constexpr std::size_t kMaxCatalogBytes = 16u * 1024u * 1024u;
    while (!head.has_content_length || body.size() < head.content_length) {
        const long n = sock->Receive(chunk);
        if (n <= 0) {
            break;
        }
        if (body.size() + static_cast<std::size_t>(n) > kMaxCatalogBytes) {
            return Status::Fail("LAN ROM catalog exceeded maximum size.");
        }
        body.append(reinterpret_cast<const char*>(chunk.data()), static_cast<std::size_t>(n));
    }
    if (head.has_content_length && body.size() > head.content_length) {
        body.resize(static_cast<std::size_t>(head.content_length));
    }
    return ParseLanRomCatalogJson(body, host.name, host.address, host.rom_port);
}

Status DownloadLanRomFile(const LanRomHostEndpoint& host,
                          std::string_view portable_path,
                          const std::filesystem::path& dest_part,
                          const std::atomic<bool>* cancel,
                          const std::function<void(double done, double total)>& on_progress,
                          int timeout_ms) {
    if (cancel && cancel->load()) {
        return Status::Fail("cancelled");
    }
    if (host.address.empty() || host.rom_port == 0 || portable_path.empty()) {
        return Status::Fail("Invalid LAN ROM transfer parameters.");
    }

    std::error_code ec;
    if (dest_part.has_parent_path()) {
        std::filesystem::create_directories(dest_part.parent_path(), ec);
    }
    std::uint64_t resume_offset = 0;
    if (std::filesystem::is_regular_file(dest_part, ec)) {
        resume_offset = std::filesystem::file_size(dest_part, ec);
        if (ec) {
            resume_offset = 0;
        }
    }

    auto sock_res = pal::net::ConnectTcp(host.address, host.rom_port, timeout_ms);
    if (!sock_res) {
        return sock_res.status();
    }
    auto sock = sock_res.take();
    sock->SetTimeoutMs(std::max(timeout_ms, 5000));

    std::string req = std::format(
        "GET /emuden/roms/file?path={} HTTP/1.1\r\n"
        "Host: {}:{}\r\n"
        "Connection: close\r\n",
        UrlEncode(portable_path), host.address, host.rom_port);
    if (resume_offset > 0) {
        req += std::format("Range: bytes={}-\r\n", resume_offset);
    }
    req += "\r\n";

    if (!sock->SendText(req)) {
        return Status::Fail("Failed sending LAN ROM download request.");
    }

    std::vector<std::uint8_t> buf;
    HttpHead head;
    if (!ReceiveHeaders(*sock, buf, head, cancel)) {
        if (cancel && cancel->load()) {
            return Status::Fail("cancelled");
        }
        return Status::Fail("Host closed connection while reading LAN ROM response headers.");
    }
    if (head.status_code == 416) {
        // Range past end or stale partial file: retry from byte 0 once.
        std::filesystem::remove(dest_part, ec);
        return DownloadLanRomFile(host, portable_path, dest_part, cancel, on_progress, timeout_ms);
    }
    if (head.status_code != 200 && head.status_code != 206) {
        return Status::Fail(std::format("LAN ROM transfer failed (HTTP {}).", head.status_code));
    }

    const bool resuming = (head.status_code == 206 && resume_offset > 0);
    std::uint64_t written_total = resuming ? resume_offset : 0;
    const std::uint64_t expected_total =
        head.total_size > 0 ? head.total_size : (written_total + head.content_length);

    std::ios::openmode mode = std::ios::binary | std::ios::out;
    mode |= resuming ? std::ios::app : std::ios::trunc;
    std::ofstream out(dest_part, mode);
    if (!out.is_open()) {
        return Status::Fail("Could not open local temporary file for LAN ROM transfer.");
    }

    auto write_span = [&](const std::uint8_t* ptr, std::size_t len) -> bool {
        if (len == 0) {
            return true;
        }
        out.write(reinterpret_cast<const char*>(ptr), static_cast<std::streamsize>(len));
        return out.good();
    };

    const std::size_t buffered_body = buf.size() - head.header_bytes;
    std::uint64_t body_received = 0;
    if (buffered_body > 0) {
        std::size_t take = buffered_body;
        if (head.has_content_length && take > head.content_length) {
            take = static_cast<std::size_t>(head.content_length);
        }
        if (!write_span(buf.data() + head.header_bytes, take)) {
            return Status::Fail("Disk write failed during LAN ROM transfer.");
        }
        body_received += take;
        written_total += take;
    }

    auto last_report = std::chrono::steady_clock::now();
    if (on_progress && expected_total > 0) {
        on_progress(static_cast<double>(written_total), static_cast<double>(expected_total));
    }

    std::vector<std::uint8_t> chunk(256u * 1024u);
    while (!head.has_content_length || body_received < head.content_length) {
        if (cancel && cancel->load()) {
            out.close();
            return Status::Fail("cancelled");
        }
        const long n = sock->Receive(chunk);
        if (n < 0) {
            break;
        }
        if (n == 0) {
            // Timeout on read: keep looping only if not cancelled? No, 5s idle timeout means stalled.
            out.close();
            return Status::Fail("LAN ROM transfer timed out.");
        }
        std::size_t take = static_cast<std::size_t>(n);
        if (head.has_content_length && body_received + take > head.content_length) {
            take = static_cast<std::size_t>(head.content_length - body_received);
        }
        if (!write_span(chunk.data(), take)) {
            return Status::Fail("Disk write failed during LAN ROM transfer.");
        }
        body_received += take;
        written_total += take;
        const auto now = std::chrono::steady_clock::now();
        if (on_progress && now - last_report >= std::chrono::milliseconds(50)) {
            on_progress(static_cast<double>(written_total), static_cast<double>(expected_total));
            last_report = now;
        }
    }

    out.flush();
    if (!out.good()) {
        return Status::Fail("Failed flushing LAN ROM file to disk.");
    }
    out.close();

    if (head.has_content_length && body_received < head.content_length) {
        return Status::Fail("Incomplete LAN ROM transfer from host PC.");
    }
    if (on_progress && expected_total > 0) {
        on_progress(static_cast<double>(written_total), static_cast<double>(expected_total));
    }
    return {};
}

} // namespace den::streaming
