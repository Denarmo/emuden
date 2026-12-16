// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Streaming LAN ROM HTTP client: discovers EmuDEN host services on the LAN, fetches the
// local ROM catalog, and streams ROM files directly over the local network with resume and
// byte-accurate progress reporting.

#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "den/base/result.h"
#include "den/streaming/types.h"

namespace den::streaming {

inline constexpr std::uint16_t DEFAULT_LAN_ROM_PORT = 47970;

struct LanRomEntry {
    std::string system;
    std::string name;     // display/stem name
    std::string filename; // file basename
    std::string path;     // portable "games/<system>/<filename>"
    std::uint64_t size = 0;
    std::int64_t mtime = 0;
    std::string host_name;
    std::string host_address;
    std::uint16_t rom_port = 0;
};

struct LanRomHostEndpoint {
    std::string name;
    std::string address;
    std::uint16_t rom_port = DEFAULT_LAN_ROM_PORT;
};

/// Collects candidate LAN ROM endpoints from saved hosts and mDNS discovery (`_emuden-host._tcp.local`).
std::vector<LanRomHostEndpoint> DiscoverLanRomHosts(const std::vector<HostProfile>& saved_hosts,
                                                    int mdns_timeout_ms = 450);

/// Parses `/emuden/roms/catalog` JSON payload into normalized entries.
Result<std::vector<LanRomEntry>> ParseLanRomCatalogJson(std::string_view json_text,
                                                        std::string_view fallback_host_name = {},
                                                        std::string_view host_address = {},
                                                        std::uint16_t rom_port = DEFAULT_LAN_ROM_PORT);

/// Queries `GET /emuden/roms/catalog` from an EmuDEN LAN ROM host.
Result<std::vector<LanRomEntry>> FetchLanRomCatalog(const LanRomHostEndpoint& host, int timeout_ms = 1800);

/// Streams `GET /emuden/roms/file?path=...` in chunks directly to `dest_part` with Range resume and progress.
Status DownloadLanRomFile(const LanRomHostEndpoint& host,
                          std::string_view portable_path,
                          const std::filesystem::path& dest_part,
                          const std::atomic<bool>* cancel,
                          const std::function<void(double done, double total)>& on_progress,
                          int timeout_ms = 5000);

} // namespace den::streaming
