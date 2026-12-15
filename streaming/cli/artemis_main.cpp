// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Standalone EmuDEN Artemis PC Streaming engine executable (ECP Level 2 + CLI diagnostics).
// Supports:
//   emuden-artemis --ecp stdio
//   emuden-artemis --ecp-schema
//   emuden-artemis --probe <ip>
//   emuden-artemis --discover

#include <cstdio>
#include <cstring>
#include <iostream>
#include <string>
#include <string_view>

#include "den/base/json.h"
#include "den/platform/stream.h"
#include "den/streaming/artemis_ecp.h"
#include "den/streaming/moonlight_protocol.h"
#include "den/streaming/network_quality.h"

namespace {

class StdioStream final : public den::pal::Stream {
public:
    bool Read(void* data, std::size_t size) override {
        return !closed_ && std::fread(data, 1, size, stdin) == size;
    }
    bool Write(const void* data, std::size_t size) override {
        if (closed_) {
            return false;
        }
        const bool ok = std::fwrite(data, 1, size, stdout) == size;
        std::fflush(stdout);
        return ok;
    }
    void Close() override {
        closed_ = true;
    }

private:
    bool closed_ = false;
};

} // namespace

int main(int argc, char** argv) {
    using namespace den::streaming;

    bool ecp_stdio = false;
    bool print_schema = false;
    bool discover = false;
    std::string probe_ip;

    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "--ecp" && i + 1 < argc && std::string_view(argv[i + 1]) == "stdio") {
            ecp_stdio = true;
            ++i;
        } else if (arg == "--ecp-schema" || arg == "schema") {
            print_schema = true;
        } else if (arg == "--discover") {
            discover = true;
        } else if (arg == "--probe" && i + 1 < argc) {
            probe_ip = argv[++i];
        }
    }

    if (print_schema) {
        ArtemisEcpSession session;
        const den::JsonValue root = den::JsonObject({{"settings", session.BuildSchemaArray()}});
        std::cout << den::WriteJson(root) << "\n";
        return 0;
    }

    if (discover) {
        const std::vector<DiscoveredHost> hosts = DiscoverLanHosts(1200);
        std::vector<den::JsonValue> items;
        for (const DiscoveredHost& h : hosts) {
            items.push_back(den::JsonObject({
                {"name", den::JsonString(h.name)},
                {"address", den::JsonString(h.address)},
                {"http_port", den::JsonNumber(h.http_port)},
                {"is_apollo", den::JsonBool(h.is_apollo)},
            }));
        }
        std::cout << den::WriteJson(den::JsonObject({{"hosts", den::JsonArray(std::move(items))}})) << "\n";
        return 0;
    }

    if (!probe_ip.empty()) {
        ProbeConfig cfg;
        cfg.host_address = probe_ip;
        const NetworkMetrics metrics = ProbeHostNetwork(cfg);
        const ResolvedStreamProfile profile = SelectOptimalProfile(metrics, ClientCapabilities{}, StreamSettings{});
        const den::JsonValue out = den::JsonObject({
            {"probe_succeeded", den::JsonBool(metrics.probe_succeeded)},
            {"min_rtt_ms", den::JsonNumber(metrics.min_rtt_ms)},
            {"avg_rtt_ms", den::JsonNumber(metrics.avg_rtt_ms)},
            {"jitter_ms", den::JsonNumber(metrics.jitter_ms)},
            {"packet_loss_pct", den::JsonNumber(metrics.packet_loss_pct)},
            {"estimated_mbps", den::JsonNumber(metrics.estimated_mbps)},
            {"tier", den::JsonString(ToString(profile.tier))},
            {"profile", den::JsonString(profile.summary)},
            {"bitrate_kbps", den::JsonNumber(profile.bitrate_kbps)},
            {"codec", den::JsonString(ToString(profile.codec))},
            {"fec_pct", den::JsonNumber(profile.fec_percentage)},
            {"pacing", den::JsonString(ToString(profile.frame_pacing))},
        });
        std::cout << den::WriteJson(out) << "\n";
        return 0;
    }

    if (ecp_stdio) {
        StdioStream stream;
        ArtemisEcpSession session;
        return session.RunLoop(stream);
    }

    std::cerr << "Usage: emuden-artemis [--ecp stdio | --ecp-schema | --discover | --probe <ip>]\n";
    return 0;
}
