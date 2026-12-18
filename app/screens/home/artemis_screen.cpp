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
#include "den/base/json.h"
#include "den/platform/pal.h"
#include "den/streaming/moonlight_protocol.h"
#include "den/streaming/network_quality.h"
#include "den/streaming/reverse_bridge.h"
#include "den/streaming/types.h"

#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
#include "den/host/service_win.h"
#endif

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
    bool auto_discover_done = false;
    bool has_probe = false;
    std::string local_host_status_json;
    std::uint64_t revision = 0;
};

#ifdef _WIN32
struct LocalHostSummary {
    bool running = false;
    bool service_installed = false;
    std::string host_version;
    std::string gpu_name;
    std::string optimal_summary;
    std::uint16_t http_port = 47989;
    std::uint16_t rom_port = 47970;
    int steam_games = 0;
    int lan_roms = 0;
    bool pending_pair = false;
    std::string pending_client;
};

LocalHostSummary ParseLocalHostStatus(std::string_view json_text) {
    LocalHostSummary s;
    const auto parsed = ParseJson(json_text);
    if (!parsed || parsed->kind != JsonValue::Kind::Object) {
        return s;
    }
    auto bval = [](const JsonValue& o, std::string_view k) {
        const JsonValue* v = o.Find(k);
        return v && v->kind == JsonValue::Kind::Bool && v->boolean;
    };
    auto nval = [](const JsonValue& o, std::string_view k, double fb) {
        const JsonValue* v = o.Find(k);
        return (v && v->kind == JsonValue::Kind::Number) ? v->number : fb;
    };
    s.running = bval(*parsed, "running");
    s.service_installed = bval(*parsed, "service_installed");
    s.host_version = parsed->String("host_version");
    s.gpu_name = parsed->String("gpu_name");
    s.optimal_summary = parsed->String("optimal_summary");
    s.http_port = static_cast<std::uint16_t>(nval(*parsed, "http_port", 47989));
    s.rom_port = static_cast<std::uint16_t>(nval(*parsed, "rom_port", 47970));
    s.steam_games = static_cast<int>(nval(*parsed, "steam_games", 0));
    s.lan_roms = static_cast<int>(nval(*parsed, "lan_roms", 0));
    if (const JsonValue* p = parsed->Find("pending_pair"); p && p->kind == JsonValue::Kind::Object) {
        s.pending_pair = bval(*p, "active");
        s.pending_client = p->String("client_address");
    }
    return s;
}

std::filesystem::path FindHostExeSibling() {
    wchar_t buf[MAX_PATH]{};
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    return std::filesystem::path(buf).parent_path() / "emuden-host.exe";
}

ArtemisUiState& UiState();

void RefreshLocalHostStatusJob() {
    const std::filesystem::path data_dir = Svc().data_dir;
    auto out = std::make_shared<std::string>();
    Svc().jobs->Run(
        "artemis.host_status",
        [data_dir, out](Job&) {
            *out = den::host::QueryHostStatusJson(data_dir);
            return Status{};
        },
        [out](Job&) {
            std::lock_guard lock(UiState().mutex);
            UiState().local_host_status_json = *out;
            ++UiState().revision;
        });
}
#endif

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
    Svc().stage->Toast("Scanning LAN for EmuDEN Host, Apollo & Sunshine PCs...", 2.0f);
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
                Svc().stage->Toast("No PCs found on LAN. Use Add PC by IP address.", 3.0f);
            } else {
                Svc().stage->Toast(std::format("Found {} streaming PC(s) on LAN.", found->size()), 2.5f);
            }
            RebuildTop();
        });
}

void StartPairAndAddHost(const std::string& address_input,
                         const std::string& known_name = {},
                         std::uint16_t http_port = 47989,
                         std::uint16_t https_port = 47984,
                         std::uint16_t rom_port = 0,
                         bool is_emuden_host = false,
                         bool auto_pair_lan = false) {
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

    const bool direct_lan_auto = auto_pair_lan || is_emuden_host;
    const std::string pin = direct_lan_auto ? std::string("0000") : streaming::GeneratePairingPin();
    streaming::HostProfile draft;
    draft.address = address;
    draft.name = known_name.empty() ? address : known_name;
    draft.http_port = http_port != 0 ? http_port : 47989;
    draft.https_port = https_port != 0 ? https_port : 47984;
    draft.rom_port = rom_port;
    draft.is_emuden_host = is_emuden_host;
    draft.id = std::format("{:016x}", Fnv1a(FNV_OFFSET, address.data(), address.size()));
    for (const streaming::HostProfile& existing : artemis::LoadSavedHosts()) {
        if (existing.address == address) {
            draft = existing;
            if (http_port != 0) draft.http_port = http_port;
            if (https_port != 0) draft.https_port = https_port;
            if (rom_port != 0) draft.rom_port = rom_port;
            if (is_emuden_host) draft.is_emuden_host = true;
            break;
        }
    }

    {
        std::lock_guard lock(UiState().mutex);
        UiState().active_pin = direct_lan_auto ? std::string() : pin;
        UiState().active_pin_host = draft.name;
        UiState().pairing_status = direct_lan_auto
                                       ? "Pairing automatically on local network..."
                                       : "Stage 1/5: Waiting for PIN entry in Apollo / Sunshine Web UI...";
        UiState().last_pair_error.clear();
        UiState().pairing_in_progress = true;
        ++UiState().revision;
    }
    if (direct_lan_auto) {
        Svc().stage->Toast("Pairing with " + draft.name + " on local network...", 4.0f);
    } else {
        Svc().stage->Toast("Pairing PIN " + pin + " — enter on Apollo/Sunshine Web UI for " + draft.name, 8.0f);
    }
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
                if (text.find("no PIN required") != std::string_view::npos) {
                    UiState().active_pin.clear();
                }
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
            "Scans your local network for EmuDEN Host, Apollo, Sunshine and GeForce PCs"));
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

#ifdef _WIN32
        {
            std::string json_copy;
            {
                std::lock_guard lock(UiState().mutex);
                json_copy = UiState().local_host_status_json;
            }
            if (json_copy.empty() && !host_status_requested_) {
                host_status_requested_ = true;
                RefreshLocalHostStatusJob();
            }
            const LocalHostSummary hs = ParseLocalHostStatus(json_copy);
            auto host_heading = ui::MakeHeading("This PC — EmuDEN Streaming & LAN Host");
            host_heading->pad_top = 14;
            host_heading->pad_bottom = 4;
            list->Add(std::move(host_heading));

            std::vector<ui::RowSpec> host_rows;
            const std::string ver_suffix =
                hs.host_version.empty() ? std::string() : (" v" + hs.host_version);
            const std::string state_text =
                hs.running ? std::format("Running{} (HTTP {}, LAN ROM {})", ver_suffix, hs.http_port, hs.rom_port)
                           : (hs.service_installed ? "Service Installed (Starting...)" : "Stopped");
            ui::RowSpec status_row = ValueRow(
                "artemis.local_host.status", "Background Host Status",
                [state_text] { return state_text; },
                [] { RefreshLocalHostStatusJob(); });
            status_row.description =
                hs.optimal_summary.empty()
                    ? "Runs in the background on Windows startup to stream Steam Big Picture & share LAN ROMs."
                    : hs.optimal_summary;
            host_rows.push_back(std::move(status_row));

            host_rows.push_back(ValueRow(
                "artemis.local_host.catalog", "Shared on This PC",
                [sg = hs.steam_games, lr = hs.lan_roms] {
                    return std::format("{} Steam game{} · {} LAN ROM{}", sg, sg == 1 ? "" : "s", lr,
                                       lr == 1 ? "" : "s");
                }));

            if (hs.pending_pair) {
                const std::filesystem::path dir = Svc().data_dir;
                ui::RowSpec pin_btn = ActionRow(
                    "artemis.local_host.approve_pin",
                    "Approve Incoming Pairing Request (" + hs.pending_client + ")",
                    [dir] {
                        ui::TextRequest req;
                        req.title = "Enter the 4-digit PIN shown on the guest device";
                        req.placeholder = "0000";
                        req.max_length = 4;
                        Svc().stage->AskText(std::move(req), [dir](const std::string& pin) {
                            const Status st = den::host::SendPinToRunningHost(dir, pin);
                            Svc().stage->Toast(st.ok ? "Pairing PIN submitted." : ("PIN error: " + st.error), 3.0f);
                            RefreshLocalHostStatusJob();
                        });
                    },
                    "A nearby EmuDEN device is requesting to pair with this PC.");
                host_rows.push_back(std::move(pin_btn));
            }

            if (!hs.running) {
                const std::filesystem::path dir = Svc().data_dir;
                host_rows.push_back(ActionRow(
                    "artemis.local_host.install", "Install & Start Background Service",
                    [dir] {
                        const std::filesystem::path exe = FindHostExeSibling();
                        Svc().jobs->Run("artemis.host_install", [exe, dir](Job&) {
                            const std::wstring wargs =
                                std::format(L"--install-service --user-data \"{}\"", dir.wstring());
                            SHELLEXECUTEINFOW sei{};
                            sei.cbSize = sizeof(sei);
                            sei.fMask = SEE_MASK_NOCLOSEPROCESS;
                            sei.lpVerb = L"runas";
                            sei.lpFile = exe.c_str();
                            sei.lpParameters = wargs.c_str();
                            sei.nShow = SW_HIDE;
                            if (ShellExecuteExW(&sei) && sei.hProcess) {
                                WaitForSingleObject(sei.hProcess, 10000);
                                CloseHandle(sei.hProcess);
                            } else {
                                std::string mode;
                                (void)den::host::InstallAndStartHostService(exe, dir, mode);
                            }
                            return Status{};
                        }, [](Job&) {
                            Svc().stage->Toast("EmuDEN Host service started.", 3.0f);
                            RefreshLocalHostStatusJob();
                        });
                    },
                    "Registers emuden-host.exe to start automatically on Windows startup with lowest-lag defaults."));
            } else {
                const std::filesystem::path dir = Svc().data_dir;
#ifdef DEN_HOST_VERSION
                const bool host_outdated = !hs.host_version.empty() && hs.host_version != DEN_HOST_VERSION;
#else
                const bool host_outdated = false;
#endif
                if (host_outdated) {
                    host_rows.push_back(ActionRow(
                        "artemis.local_host.update", "Update Host Service",
                        [dir] {
                            const std::filesystem::path exe = FindHostExeSibling();
                            Svc().jobs->Run("artemis.host_update", [exe, dir](Job&) {
                                std::string mode;
                                (void)den::host::InstallAndStartHostService(exe, dir, mode);
                                return Status{};
                            }, [](Job&) {
                                Svc().stage->Toast("EmuDEN Host service updated and restarted.", 3.0f);
                                RefreshLocalHostStatusJob();
                            });
                        },
                        "Reinstalls and restarts the background host service with this build's emuden-host.exe."));
                }
                host_rows.push_back(ActionRow(
                    "artemis.local_host.optimize", "Auto-Optimize Host Settings",
                    [dir] {
                        (void)den::host::TriggerAutoOptimize(dir);
                        Svc().stage->Toast("Re-applied optimal GPU & network streaming profile.", 3.0f);
                        RefreshLocalHostStatusJob();
                    }));
                host_rows.push_back(ActionRow(
                    "artemis.local_host.uninstall", "Stop & Uninstall Background Service",
                    [dir] {
                        const std::filesystem::path exe = FindHostExeSibling();
                        const std::wstring wargs = L"--uninstall-service";
                        SHELLEXECUTEINFOW sei{};
                        sei.cbSize = sizeof(sei);
                        sei.fMask = SEE_MASK_NOCLOSEPROCESS;
                        sei.lpVerb = L"runas";
                        sei.lpFile = exe.c_str();
                        sei.lpParameters = wargs.c_str();
                        sei.nShow = SW_HIDE;
                        if (ShellExecuteExW(&sei) && sei.hProcess) {
                            WaitForSingleObject(sei.hProcess, 8000);
                            CloseHandle(sei.hProcess);
                        } else {
                            (void)den::host::UninstallHostService();
                        }
                        Svc().stage->Toast("EmuDEN Host service stopped.", 3.0f);
                        RefreshLocalHostStatusJob();
                    }));
            }
            AddRows(list, std::move(host_rows));
        }
#endif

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
                    [host] {
                        StartPairAndAddHost(host.address, host.name, host.http_port, host.https_port, host.rom_port,
                                            host.is_emuden_host, host.is_emuden_host);
                    });
                row.description = host.is_emuden_host
                                      ? "Select to pair automatically on your local network (no PIN required)"
                                      : "Select to start the 4-digit PIN pairing handshake with Apollo / Sunshine";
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
        bool trigger_auto_discover = false;
        {
            std::lock_guard lock(UiState().mutex);
            discovered = UiState().discovered;
            if (discovered.empty() && !UiState().auto_discover_done) {
                UiState().auto_discover_done = true;
                trigger_auto_discover = true;
            }
        }
        for (streaming::DiscoveredHost& bh : streaming::ReverseHostBridge::Global().ListDiscoveredHosts()) {
            const bool dup = std::any_of(discovered.begin(), discovered.end(), [&](const streaming::DiscoveredHost& h) {
                if (!bh.unique_id.empty() && !h.unique_id.empty() && h.unique_id == bh.unique_id) {
                    return true;
                }
                return h.address == bh.address && h.http_port == bh.http_port;
            });
            if (!dup) {
                discovered.push_back(std::move(bh));
            }
        }
        if (trigger_auto_discover) {
            StartDiscoverJob();
        }
        if (!discovered.empty()) {
            auto disc_heading = ui::MakeHeading(Tr("artemis.discovered_pcs"));
            disc_heading->pad_top = 14;
            disc_heading->pad_bottom = 4;
            list->Add(std::move(disc_heading));
            std::vector<ui::RowSpec> disc_rows;
            for (const streaming::DiscoveredHost& d : discovered) {
                std::string tag = d.address;
                if (d.is_emuden_host) {
                    tag += " · EmuDEN Host";
                } else if (d.is_apollo) {
                    tag += " · Apollo";
                }
                ui::RowSpec row = ValueRow(
                    "artemis.found." + d.address, d.name, [tag] { return tag; },
                    [d] {
                        StartPairAndAddHost(d.address, d.name, d.http_port, d.https_port, d.rom_port,
                                            d.is_emuden_host, d.auto_pair_lan);
                    });
                row.description = (d.auto_pair_lan || d.is_emuden_host)
                                      ? "Select to pair automatically on this network (no PIN required) and add as its own tab"
                                      : "Select to pair with a 4-digit PIN and add as its own tab";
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
#ifdef _WIN32
    bool host_status_requested_ = false;
#endif
};

} // namespace

DEN_REGISTER_SCREEN("artemis", ArtemisScreen);
DEN_REGISTER_RAIL(45, "PC Streaming", "artemis");
DEN_REGISTRAR([](Registry& r) {
    r.AddStartup([] {
        (void)streaming::ReverseHostBridge::Global().Start();
        streaming::ReverseHostBridge::Global().SetOnChange([] { BumpUiRevision(); });
    });
    r.AddShutdown([] {
        streaming::ReverseHostBridge::Global().SetOnChange({});
        streaming::ReverseHostBridge::Global().Stop();
    });
});

} // namespace den::app
