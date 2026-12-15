// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// PC Streaming (Artemis) screen: discover Apollo / Sunshine PCs on the LAN, add a host by IP,
// run the real 5-stage Moonlight/Sunshine/Apollo cryptographic PIN pairing handshake, probe
// network quality, and jump to each paired PC's dedicated tab next to the user's games.

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "den/app/app.h"
#include "den/app/frame.h"
#include "den/app/games.h"
#include "den/app/pages.h"
#include "den/app/registry.h"
#include "den/app/strings.h"
#include "den/base/files.h"
#include "den/platform/pal.h"
#include "den/streaming/moonlight_protocol.h"
#include "den/streaming/network_quality.h"
#include "den/streaming/types.h"

namespace den::app {

namespace artemis {
std::filesystem::path StreamingDir();
std::filesystem::path HostStorePath();
streaming::ClientCapabilities LocalClientCaps();
streaming::StreamSettings ReadConsoleStreamSettings();
void ApplyRecommendedSettings(const streaming::ResolvedStreamProfile& profile);
std::vector<streaming::HostProfile> LoadSavedHosts();
void UpsertSavedHost(const streaming::HostProfile& host);
void RemoveSavedHostByAddress(const std::string& address);
void StartNetworkProbeForHost(const streaming::HostProfile& host, bool apply_settings);
void RefreshPairedHostApps(const streaming::HostProfile& host);
void UnpairSavedHost(const streaming::HostProfile& host, std::function<void()> on_done);
} // namespace artemis

namespace {

struct ArtemisUiState {
    std::mutex mutex;
    std::vector<streaming::DiscoveredHost> discovered;
    streaming::NetworkMetrics last_probe;
    streaming::ResolvedStreamProfile last_profile;
    std::string last_probe_host;
    std::string active_pin;
    std::string active_pin_host;
    std::string pairing_status;
    std::string last_pair_error;
    bool pairing_in_progress = false;
    bool has_probe = false;
    std::uint64_t revision = 0;
};

ArtemisUiState& UiState() {
    static ArtemisUiState state;
    return state;
}

void BumpUiRevision() {
    std::lock_guard lock(UiState().mutex);
    ++UiState().revision;
}

void StartDiscoverJob() {
    auto found = std::make_shared<std::vector<streaming::DiscoveredHost>>();
    Svc().stage->Toast("Scanning LAN for Apollo / Sunshine PCs...", 2.0f);
    Svc().jobs->Run(
        "artemis.discover",
        [found](Job&) {
            *found = streaming::DiscoverLanHosts(1100);
            return Status{};
        },
        [found](Job&) {
            {
                std::lock_guard lock(UiState().mutex);
                UiState().discovered = *found;
                ++UiState().revision;
            }
            if (found->empty()) {
                Svc().stage->Toast("No PCs found via mDNS. Use Add PC by IP address.", 3.0f);
            } else {
                Svc().stage->Toast(std::format("Found {} streaming PC(s) on LAN.", found->size()), 2.5f);
            }
            RebuildTop();
        });
}

void StartPairAndAddHost(const std::string& address_input, const std::string& known_name = {}) {
    const std::string address = Trim(address_input);
    if (address.empty()) {
        return;
    }
    {
        std::lock_guard lock(UiState().mutex);
        if (UiState().pairing_in_progress) {
            Svc().stage->Toast("Pairing is already in progress for " + UiState().active_pin_host + ".", 2.5f);
            return;
        }
    }

    const std::string pin = streaming::GeneratePairingPin();
    streaming::HostProfile draft;
    draft.address = address;
    draft.name = known_name.empty() ? address : known_name;
    draft.id = std::format("{:016x}", Fnv1a(FNV_OFFSET, address.data(), address.size()));
    for (const streaming::HostProfile& existing : artemis::LoadSavedHosts()) {
        if (existing.address == address) {
            draft = existing;
            break;
        }
    }

    {
        std::lock_guard lock(UiState().mutex);
        UiState().active_pin = pin;
        UiState().active_pin_host = draft.name;
        UiState().pairing_status = "Stage 1/5: Waiting for PIN entry in Apollo / Sunshine Web UI...";
        UiState().last_pair_error.clear();
        UiState().pairing_in_progress = true;
        ++UiState().revision;
    }
    Svc().stage->Toast("Pairing PIN " + pin + " — enter on Apollo/Sunshine Web UI for " + draft.name, 8.0f);
    RebuildTop();

    const std::filesystem::path streaming_dir = artemis::StreamingDir();
    auto pair_result = std::make_shared<std::optional<Result<streaming::PairResult>>>();

    Svc().jobs->Run(
        "artemis.pair",
        [draft, pin, streaming_dir, pair_result](Job&) {
            auto identity = streaming::LoadOrCreateClientIdentity(streaming_dir);
            if (!identity) {
                *pair_result = Status::Fail("Client certificate setup failed: " + identity.error());
                return Status{};
            }
            auto progress = [](int stage, std::string_view text) {
                std::lock_guard lock(UiState().mutex);
                if (stage >= 1 && stage <= 5) {
                    UiState().pairing_status = std::format("Stage {}/5: {}", stage, text);
                } else {
                    UiState().pairing_status = std::string(text);
                }
                ++UiState().revision;
            };
            *pair_result = streaming::PairWithHost(draft, *identity, pin, progress);
            return Status{};
        },
        [draft, pair_result](Job&) {
            {
                std::lock_guard lock(UiState().mutex);
                UiState().pairing_in_progress = false;
                UiState().active_pin.clear();
                UiState().active_pin_host.clear();
                UiState().pairing_status.clear();
                if (!pair_result->has_value() || !(*pair_result)->ok()) {
                    UiState().last_pair_error =
                        pair_result->has_value() ? (*pair_result)->error() : "Pairing did not complete.";
                } else {
                    UiState().last_pair_error.clear();
                }
                ++UiState().revision;
            }

            if (!pair_result->has_value() || !(*pair_result)->ok()) {
                // Save unpaired draft so the user can retry pairing in one tap.
                streaming::HostProfile unpaired = draft;
                unpaired.paired = false;
                artemis::UpsertSavedHost(unpaired);
                const std::string err =
                    pair_result->has_value() ? (*pair_result)->error() : "Pairing failed.";
                Svc().stage->Toast("Pairing failed: " + err, 6.0f);
                RebuildTop();
                return;
            }

            streaming::PairResult res = (*pair_result)->take();
            artemis::UpsertSavedHost(res.host);
            if (res.already_paired) {
                Svc().stage->Toast(
                    std::format("Connected to paired PC {} ({} app{}).", res.host.name, res.apps.size(),
                                res.apps.size() == 1 ? "" : "s"),
                    4.0f);
            } else {
                Svc().stage->Toast(
                    std::format("Paired with {} ({} app{}) — now on its own tab next to your games!",
                                res.host.name, res.apps.size(), res.apps.size() == 1 ? "" : "s"),
                    5.0f);
            }
            artemis::StartNetworkProbeForHost(res.host, artemis::ReadConsoleStreamSettings().auto_quality);
            RebuildTop();
        });
}

class ArtemisScreen final : public ui::Page {
public:
    void Build() override {
        Services& svc = Svc();
        {
            std::lock_guard lock(UiState().mutex);
            revision_ = UiState().revision;
        }
        games_revision_ = GamesRevision();

        ui::Node* content = BuildRailFrame(*this, Tr("artemis.title"));
        content->pad_right = svc.theme->margin;
        ui::Node* list = content->Add(ui::MakeList(8));
        list->id = "artemis.list";
        list->pad_bottom = 24;

        // Primary actions: Discover, Add by IP, Settings.
        std::vector<ui::RowSpec> top_rows;
        top_rows.push_back(ActionRow(
            "artemis.discover", Tr("artemis.discover_lan"), StartDiscoverJob,
            "Scans your local network (_nvstream._tcp.local) for Apollo, Sunshine and GeForce PCs"));
        top_rows.push_back(ActionRow(
            "artemis.add_ip", Tr("artemis.add_ip"),
            [] {
                ui::TextRequest req;
                req.title = "Enter PC IP address or hostname";
                req.placeholder = "192.168.1.50";
                req.max_length = 64;
                Svc().stage->AskText(std::move(req), [](const std::string& text) { StartPairAndAddHost(text); });
            },
            "Pairs a PC with a real 4-digit Moonlight/Sunshine/Apollo PIN handshake (touch defaults to trackpad mode)"));
        top_rows.push_back(ActionRow(
            "artemis.settings", Tr("artemis.stream_settings"),
            [] { Svc().stage->Push("console", {{"system", "pcstream"}}); },
            "Configure automatic quality, codec (AV1/HEVC/H.264), Warp frame pacing, HDR, trackpad mode and Apollo virtual display"));

        ui::RowSpec apollo_note = ValueRow(
            "artemis.apollo_display_setup", "Apollo virtual display setup",
            [] { return std::string("Host isolation & restore"); });
        apollo_note.description =
            "One-time Apollo host setting: set Audio/Video > Display Device Configuration to 'Deactivate other displays and activate only the specified display' (or run tools/configure_apollo_virtual_display.ps1) to auto-blank & restore physical monitors.";
        top_rows.push_back(std::move(apollo_note));

        {
            std::lock_guard lock(UiState().mutex);
            if (!UiState().active_pin.empty()) {
                ui::RowSpec pin_row = ValueRow(
                    "artemis.pin", "Pairing PIN (" + UiState().active_pin_host + ")",
                    [pin = UiState().active_pin] { return pin; });
                pin_row.description = UiState().pairing_status.empty()
                                          ? "Enter this 4-digit PIN in Apollo or Sunshine Web UI to authorize EmuDEN"
                                          : UiState().pairing_status;
                top_rows.push_back(std::move(pin_row));
            } else if (!UiState().last_pair_error.empty()) {
                ui::RowSpec err_row = ValueRow(
                    "artemis.pair_error", "Last pairing error",
                    [] { return std::string("Failed"); });
                err_row.description = UiState().last_pair_error;
                top_rows.push_back(std::move(err_row));
            }
        }
        AddRows(list, std::move(top_rows));

        const std::vector<streaming::HostProfile> hosts = artemis::LoadSavedHosts();
        std::vector<streaming::HostProfile> paired_hosts;
        std::vector<streaming::HostProfile> unpaired_hosts;
        for (const streaming::HostProfile& host : hosts) {
            if (host.paired) {
                paired_hosts.push_back(host);
            } else {
                unpaired_hosts.push_back(host);
            }
        }

        // Paired PCs section (also exposed as dedicated tabs next to Games on Home & Library).
        auto paired_heading = ui::MakeHeading(Tr("artemis.paired_pcs"));
        paired_heading->pad_top = 14;
        paired_heading->pad_bottom = 4;
        list->Add(std::move(paired_heading));

        std::vector<ui::RowSpec> paired_rows;
        if (paired_hosts.empty()) {
            paired_rows.push_back(ValueRow("artemis.no_paired", "No paired PCs yet",
                                           [] { return std::string("Use Discover or Add PC above"); }));
        } else {
            for (const streaming::HostProfile& host : paired_hosts) {
                std::string status = host.address;
                if (host.last_rtt_ms > 0.0) {
                    status += std::format(" · {:.1f} ms", host.last_rtt_ms);
                }
                status += std::format(" · {} app{}", host.apps.size(), host.apps.size() == 1 ? "" : "s");
                if (host.supports_apollo_virtual_display) {
                    status += " · Apollo VD";
                }
                ui::RowSpec row = ValueRow(
                    "artemis.host." + host.id, host.name, [status] { return status; },
                    [id = host.id] { Svc().stage->Push("paired_pc", {{"host", id}}); });
                row.description = "Paired — open its dedicated games & apps tab";
                paired_rows.push_back(std::move(row));

                paired_rows.push_back(ActionRow(
                    "artemis.refresh." + host.id, "Refresh apps from " + host.name,
                    [host] { artemis::RefreshPairedHostApps(host); },
                    "Fetches the latest games and apps list from this PC over encrypted mutual-TLS"));

                paired_rows.push_back(ActionRow(
                    "artemis.tune." + host.id, "Auto-tune quality for " + host.name,
                    [host] { artemis::StartNetworkProbeForHost(host, true); },
                    "Measures RTT, jitter and packet loss and applies the optimal streaming preset"));

                paired_rows.push_back(ActionRow(
                    "artemis.unpair." + host.id, "Unpair " + host.name,
                    [host] { artemis::UnpairSavedHost(host, BumpUiRevision); }));
            }
        }
        AddRows(list, std::move(paired_rows));

        // Unpaired PCs stay in PC Streaming setup until paired.
        if (!unpaired_hosts.empty()) {
            auto unpaired_heading = ui::MakeHeading(Tr("artemis.unpaired_pcs"));
            unpaired_heading->pad_top = 14;
            unpaired_heading->pad_bottom = 4;
            list->Add(std::move(unpaired_heading));
            std::vector<ui::RowSpec> unpaired_rows;
            for (const streaming::HostProfile& host : unpaired_hosts) {
                ui::RowSpec row = ValueRow(
                    "artemis.unpaired." + host.id, host.name, [addr = host.address] { return addr + " · Not paired"; },
                    [addr = host.address, name = host.name] { StartPairAndAddHost(addr, name); });
                row.description = "Select to start the 4-digit PIN pairing handshake with Apollo / Sunshine";
                unpaired_rows.push_back(std::move(row));

                unpaired_rows.push_back(ActionRow(
                    "artemis.remove." + host.id, "Remove " + host.name,
                    [host] {
                        Svc().stage->Confirm("Remove " + host.name + "?",
                                             "Removes this unpaired PC from your list.", "Remove",
                                             [addr = host.address] {
                                                 artemis::RemoveSavedHostByAddress(addr);
                                                 BumpUiRevision();
                                                 RebuildTop();
                                             });
                    }));
            }
            AddRows(list, std::move(unpaired_rows));
        }

        // Discovered LAN hosts section.
        std::vector<streaming::DiscoveredHost> discovered;
        {
            std::lock_guard lock(UiState().mutex);
            discovered = UiState().discovered;
        }
        if (!discovered.empty()) {
            auto disc_heading = ui::MakeHeading(Tr("artemis.discovered_pcs"));
            disc_heading->pad_top = 14;
            disc_heading->pad_bottom = 4;
            list->Add(std::move(disc_heading));
            std::vector<ui::RowSpec> disc_rows;
            for (const streaming::DiscoveredHost& d : discovered) {
                const std::string tag = d.is_apollo ? (d.address + " · Apollo") : d.address;
                ui::RowSpec row = ValueRow(
                    "artemis.found." + d.address, d.name, [tag] { return tag; },
                    [addr = d.address, name = d.name] { StartPairAndAddHost(addr, name); });
                row.description = "Select to pair with a 4-digit PIN and add as its own tab";
                disc_rows.push_back(std::move(row));
            }
            AddRows(list, std::move(disc_rows));
        }
    }

    void OnShow() override {
        std::uint64_t rev = 0;
        {
            std::lock_guard lock(UiState().mutex);
            rev = UiState().revision;
        }
        if (rev != revision_ || GamesRevision() != games_revision_) {
            Rebuild();
        }
    }

    void Update(ui::Context&) override {
        std::uint64_t rev = 0;
        {
            std::lock_guard lock(UiState().mutex);
            rev = UiState().revision;
        }
        if (rev != revision_ || GamesRevision() != games_revision_) {
            Rebuild();
        }
    }

    bool OnNav(input::Nav nav) override {
        if (nav != input::Nav::Back) {
            return false;
        }
        if (GetStage().Depth() > 1) {
            GetStage().Pop();
        } else {
            GetStage().Replace("home");
        }
        return true;
    }

    std::vector<ui::Hint> Hints() const override {
        return {{input::Nav::Confirm, Tr("hint.select")}, {input::Nav::Back, Tr("common.back")}};
    }

private:
    std::uint64_t revision_ = 0;
    std::uint64_t games_revision_ = 0;
};

} // namespace

DEN_REGISTER_SCREEN("artemis", ArtemisScreen);
DEN_REGISTER_RAIL(45, "PC Streaming", "artemis");

} // namespace den::app
