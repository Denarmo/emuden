// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// One console: install, repair or remove what plays it, choose its core, and the settings
// its plugin manifest declares.

#include <algorithm>
#include <cstdlib>
#include <format>

#include "den/app/game_prefs.h"
#include "den/app/black_frames.h"
#include "den/app/strings.h"
#include "den/app/bios_import.h"
#include "den/app/console_state.h"
#include "den/app/app.h"
#include "den/app/downloads.h"
#include "den/app/engine_setup.h"
#include "den/app/gpu_driver_ui.h"
#include "den/app/frame.h"
#include "den/app/pages.h"
#include "den/app/registry.h"
#include "delta_skin.h"
#include "den/base/files.h"
#include "den/platform/pal.h"
#include "den/player/session.h"
#include "den/streaming/types.h"

namespace den::app {

namespace {

std::string SettingKey(const std::string& system, const std::string& key) {
    return "console." + system + "." + key;
}

std::string SettingValue(const std::string& system, const plugins::SettingSpec& spec) {
    return Svc().settings->GetString(SettingKey(system, spec.key), spec.default_value);
}

// A row for one setting of the manifest's schema. The value is kept as text.
ui::RowSpec SettingRow(const std::string& system, const plugins::SettingSpec& spec) {
    const std::string key = SettingKey(system, spec.key);
    const auto get = [system, spec] { return SettingValue(system, spec); };
    const auto set = [system, key](const std::string& value) {
        if (system == "pcstream") {
            // Mark migration complete so editing auto-managed keys before the first stream sticks.
            Svc().settings->SetBool("console.pcstream.defaults_v2", true);
        }
        Svc().settings->SetString(key, value);
    };
    ui::RowSpec row;
    if (spec.type == "toggle") {
        row = ToggleRow(key, spec.label, [get] { return get() == "true"; },
                        [set](bool on) { set(on ? "true" : "false"); });
    } else if (spec.type == "choice" && !spec.choices.empty()) {
        std::vector<std::pair<std::string, std::string>> choices = spec.choices;
        if (system == "pcstream" && spec.key == "codec") {
            const bool has_denwave = std::any_of(
                choices.begin(), choices.end(), [](const auto& c) { return c.first == "denwave"; });
            if (!has_denwave) {
                choices.emplace_back("denwave", "DenWave (4:4:4 Wavelet)");
            }
        } else if (system == "pcstream" && spec.key == "resolution") {
            const bool has_540p = std::any_of(
                choices.begin(), choices.end(), [](const auto& c) { return c.first == "540p"; });
            if (!has_540p) {
                choices.emplace_back("540p", "540p (Wi-Fi + Upscaler)");
            }
            const bool has_480p = std::any_of(
                choices.begin(), choices.end(), [](const auto& c) { return c.first == "480p"; });
            if (!has_480p) {
                choices.emplace_back("480p", "480p (Low BW + Upscaler)");
            }
        }
        std::vector<std::string> labels;
        for (const auto& [value, label] : choices) {
            labels.push_back(label.empty() ? value : label);
        }
        row = ChoiceRow(
            key, spec.label, std::move(labels),
            [get, choices] {
                const std::string value = get();
                for (std::size_t i = 0; i < choices.size(); ++i) {
                    if (choices[i].first == value) {
                        return static_cast<int>(i);
                    }
                }
                return 0;
            },
            [set, choices](int index) { set(choices[static_cast<std::size_t>(index)].first); });
    } else if (spec.type == "range" && spec.max > spec.min) {
        const bool whole = spec.step == static_cast<double>(static_cast<long long>(spec.step));
        const bool auto_zero = system == "pcstream" && spec.key == "bitrate";
        const auto text = [whole, auto_zero, suffix = spec.suffix](float value) {
            if (auto_zero && value <= 0.0f) {
                return std::string("Auto");
            }
            return (whole ? std::format("{}", static_cast<long long>(value + (value < 0 ? -0.5f : 0.5f)))
                          : std::format("{:.2f}", value)) +
                   suffix;
        };
        row = SliderRow(
            key, spec.label, static_cast<float>(spec.min), static_cast<float>(spec.max),
            static_cast<float>(spec.step > 0 ? spec.step : 1.0),
            [get] { return static_cast<float>(std::strtod(get().c_str(), nullptr)); },
            [set, whole](float value) {
                set(whole ? std::format("{}", static_cast<long long>(value + (value < 0 ? -0.5f : 0.5f)))
                          : std::format("{}", value));
            },
            text);
    } else if (spec.type == "path") {
        row = ValueRow(key, spec.label, [get] { return get().empty() ? std::string("Not set") : get(); },
                       [get, set, label = spec.label] {
                           PickOptions options;
                           options.title = label;
                           options.start = get();
                           Pick(std::move(options), [set](const std::string& path) {
                               set(path);
                               RebuildTop();
                           });
                       });
    } else {
        row = ValueRow(key, spec.label, get);
    }
    row.description = spec.help;
    return row;
}

class ConsoleScreen final : public ui::Page {
public:
    void Build() override {
        Services& svc = Svc();
        revision_ = svc.plugins->Revision();
        downloads_revision_ = DownloadsRevision();
        bios_imports_ = BiosImports();
        const std::string system = Param("system");
        const auto console = svc.plugins->FindConsole(system);
        ui::Node* content = BuildLevelFrame(*this, console ? console->name : "Console");
        ui::Node* list = content->Add(ui::MakeList(8));
        list->id = "console.list";
        list->pad_bottom = 24;
        if (!console) {
            list->Emplace<ui::Label>("This console is not known any more.");
            return;
        }
        const bool is_pcstream = console->id == "pcstream";
        std::vector<ui::RowSpec> rows;
        if (!is_pcstream) {
            rows.push_back(ValueRow("console.state", "State", [system] {
                const auto found = Svc().plugins->FindConsole(system);
                return found ? StateText(*found) : std::string();
            }));
        }
        if (!console->source.empty()) {
            rows.push_back(ValueRow("console.source", Tr("source.label"), [source = console->source] { return source; },
                                    [] { Svc().stage->Push("settings", {{"section", "Consoles & Plugins"}}); }));
            rows.back().description = TrF("source.from_added", console->source);
        }
        if (console->developer) {
            rows.push_back(ValueRow("console.source", Tr("source.label"), [] { return std::string("Developer folder"); },
                                    [] { Svc().stage->Push("settings", {{"section", "Consoles & Plugins"}}); }));
            rows.back().description = "Developer, unsigned";
        }
        if (!is_pcstream) {
            if (console->runner == plugins::Runner::Engine) {
                EngineRows(*console, rows);
            } else {
                CoreRows(*console, rows);
            }
            AppendEngineSettingsRow(*console, rows);
            if (auto gpu_row = ScopedGpuDriverRow(
                    "console.gpu_driver." + console->id, system::Scope::Console(console->id))) {
                rows.push_back(std::move(*gpu_row));
            }
            {
                const std::string sys_id = console->id;
                ui::RowSpec skin_row = ValueRow(
                    "console.touch_skin." + sys_id, "Touch controller skin",
                    [sys_id] {
                        const std::string cur = Svc().settings->GetString(TouchSkinSettingKey(sys_id), "auto");
                        if (cur == "procedural") {
                            return std::string("Classic procedural");
                        }
                        if (const auto active = ResolveActiveDeltaSkin(Svc().data_dir, sys_id, cur)) {
                            return active->name;
                        }
                        return std::string("Classic procedural");
                    },
                    [sys_id] { Svc().stage->Push("touch_skins", {{"system", sys_id}}); });
                skin_row.description = "Choose a .deltaskin overlay, import a file, or browse online providers";
                rows.push_back(std::move(skin_row));
            }
        }
        if (!rows.empty()) {
            AddRows(list, std::move(rows));
        }

        const bool has_engine_settings =
            !is_pcstream && console->runner == plugins::Runner::Engine && !ResolveEngineCoreId(*console).empty();
        if (has_engine_settings) {
            return;
        }
        const std::vector<plugins::SettingSpec> settings = svc.plugins->SettingsFor(system);
        // One heading per section, in the order the manifest first names them.
        std::vector<std::string> sections;
        for (const plugins::SettingSpec& spec : settings) {
            if (std::find(sections.begin(), sections.end(), spec.section) == sections.end()) {
                sections.push_back(spec.section);
            }
        }
        for (const std::string& section : sections) {
            auto heading = ui::MakeHeading(section.empty() ? "Settings" : section);
            heading->pad_top = 14;
            heading->pad_bottom = 4;
            list->Add(std::move(heading));
            std::vector<ui::RowSpec> setting_rows;
            for (const plugins::SettingSpec& spec : settings) {
                if (spec.section == section) {
                    setting_rows.push_back(SettingRow(system, spec));
                    if (is_pcstream && spec.key == "resolution") {
                        static const std::vector<std::pair<std::string, std::string>> kUpscalerChoices = {
                            {"auto", "Auto (FSR 1 when scaled)"},
                            {"fsr1_sharp", "FSR 1 (Sharp)"},
                            {"fsr1_smooth", "FSR 1 (Smooth)"},
                            {"neural", "Neural CNN (FSRCNNX + RCAS)"},
                            {"off", "Off (Bilinear)"},
                        };
                        std::vector<std::string> up_labels;
                        up_labels.reserve(kUpscalerChoices.size());
                        for (const auto& [val, label] : kUpscalerChoices) {
                            up_labels.push_back(label);
                        }
                        ui::RowSpec up_row = ChoiceRow(
                            "console.pcstream.upscaler", "Guest upscaler", std::move(up_labels),
                            [] {
                                const std::string cur =
                                    Svc().settings->GetString("console.pcstream.upscaler", "auto");
                                for (std::size_t i = 0; i < kUpscalerChoices.size(); ++i) {
                                    if (kUpscalerChoices[i].first == cur) {
                                        return static_cast<int>(i);
                                    }
                                }
                                return 0;
                            },
                            [](int idx) {
                                Svc().settings->SetString(
                                    "console.pcstream.upscaler",
                                    kUpscalerChoices[static_cast<std::size_t>(idx)].first);
                            });
                        up_row.description =
                            "Upscales lower-resolution streams (720p, 540p, 480p) on this device's GPU";
                        setting_rows.push_back(std::move(up_row));

                        ui::RowSpec sharp_row = SliderRow(
                            "console.pcstream.sharpness", "Sharpening", 0.0f, 100.0f, 5.0f,
                            [] {
                                const std::string raw =
                                    Svc().settings->GetString("console.pcstream.sharpness", "");
                                if (!raw.empty()) {
                                    const int val = static_cast<int>(std::strtol(raw.c_str(), nullptr, 10));
                                    if (val >= 0) {
                                        return static_cast<float>(std::clamp(val, 0, 100));
                                    }
                                }
                                const std::string up =
                                    Svc().settings->GetString("console.pcstream.upscaler", "auto");
                                if (up == "fsr1_sharp") return 70.0f;
                                if (up == "fsr1_smooth") return 45.0f;
                                if (up == "neural") return 55.0f;
                                return 0.0f;
                            },
                            [](float val) {
                                const int pct = std::clamp(static_cast<int>(std::lround(val)), 0, 100);
                                Svc().settings->SetString("console.pcstream.sharpness",
                                                          std::to_string(pct));
                            },
                            [](float val) {
                                const int pct = std::clamp(static_cast<int>(std::lround(val)), 0, 100);
                                return pct <= 0 ? std::string("Off") : std::format("{}%", pct);
                            });
                        sharp_row.description = "Adjusts RCAS sharpening strength (0% = Off)";
                        setting_rows.push_back(std::move(sharp_row));
                    }
                }
            }
            AddRows(list, std::move(setting_rows));
        }
        if (is_pcstream) {
            auto overlay_heading = ui::MakeHeading("Overlay");
            overlay_heading->pad_top = 14;
            overlay_heading->pad_bottom = 4;
            list->Add(std::move(overlay_heading));

            std::vector<ui::RowSpec> overlay_rows;
            ui::RowSpec perf_row = ToggleRow(
                "console.pcstream.show_perf_hud", "Performance HUD",
                [] { return Svc().settings->GetBool("console.pcstream.show_perf_hud", false); },
                [](bool on) { Svc().settings->SetBool("console.pcstream.show_perf_hud", on); });
            perf_row.description = "Shows FPS, bitrate, decode time, and packet loss during a stream";
            overlay_rows.push_back(std::move(perf_row));
            AddRows(list, std::move(overlay_rows));

            std::vector<std::string> preset_keys;
            const std::vector<streaming::HostProfile> hosts =
                streaming::LoadHostStore(svc.data_dir / "streaming" / "hosts.json");
            for (const streaming::HostProfile& host : hosts) {
                const std::string pkey = "streaming.host." + host.id + ".preset";
                if (host.paired && !host.id.empty() && svc.settings->Has(pkey)) {
                    preset_keys.push_back(pkey);
                }
            }
            if (!preset_keys.empty()) {
                auto override_heading = ui::MakeHeading("Per-PC overrides");
                override_heading->pad_top = 14;
                override_heading->pad_bottom = 4;
                list->Add(std::move(override_heading));

                std::vector<ui::RowSpec> override_rows;
                const std::size_t count = preset_keys.size();
                ui::RowSpec clear_row = ValueRow(
                    "console.pcstream.clear_presets", "Clear per-PC presets",
                    [count] { return count == 1 ? std::string("1 PC") : std::format("{} PCs", count); },
                    [preset_keys] {
                        for (const std::string& pkey : preset_keys) {
                            Svc().settings->Remove(pkey);
                        }
                        Svc().stage->Toast("Cleared per-PC presets", 2.5f);
                        RebuildTop();
                    });
                clear_row.description = "Per-PC presets override quality, pacing, and bitrate above";
                override_rows.push_back(std::move(clear_row));
                AddRows(list, std::move(override_rows));
            }

            auto reset_heading = ui::MakeHeading("Reset");
            reset_heading->pad_top = 14;
            reset_heading->pad_bottom = 4;
            list->Add(std::move(reset_heading));

            std::vector<std::string> keys_to_reset;
            for (const plugins::SettingSpec& spec : settings) {
                keys_to_reset.push_back(SettingKey(system, spec.key));
            }
            std::vector<ui::RowSpec> reset_rows;
            reset_rows.push_back(ActionRow(
                "console.pcstream.reset", "Reset stream settings",
                [keys_to_reset] {
                    Svc().stage->Confirm("Reset stream settings?",
                                         "Restores PC Streaming defaults.", "Reset", [keys_to_reset] {
                                             for (const std::string& k : keys_to_reset) {
                                                 Svc().settings->Remove(k);
                                             }
                                             Svc().settings->Remove("console.pcstream.upscaler");
                                             Svc().settings->Remove("console.pcstream.sharpness");
                                             Svc().settings->Remove("console.pcstream.show_perf_hud");
                                             Svc().settings->SetBool("console.pcstream.defaults_v2", true);
                                             Svc().stage->Toast("Stream settings reset");
                                             RebuildTop();
                                         });
                },
                "Restores default stream quality, latency, and overlay settings"));
            AddRows(list, std::move(reset_rows));
        }
    }

    void Update(ui::Context&) override {
        if (Svc().plugins->Revision() != revision_ || DownloadsRevision() != downloads_revision_ ||
            BiosImports() != bios_imports_) {
            Rebuild();
        }
    }

private:
    static void Start(const plugins::Console& console, const char* done) {
        if (ConsoleJob(console.id)) {
            return;
        }
        const bool is_update = std::string_view(done) == "updated";
        const auto install = [id = console.id, name = console.name, done, is_update] {
            EnqueueConsoleDownload(id, name, done, is_update);
        };
        // A core from an added source is a program EmuDEN did not check: asked before the first install.
        if (!console.source.empty() && !console.installed) {
            Svc().stage->Confirm(TrF("source.install_title", console.name),
                                 TrF("source.from_added", console.source) + ". " +
                                     TrF("source.core_warning", console.source),
                                 Tr("source.install"), install);
            return;
        }
        install();
    }

    static void CoreRows(const plugins::Console& console, std::vector<ui::RowSpec>& rows) {
        Services& svc = Svc();
        const std::string system = console.id;
        if (const JobPtr job = ConsoleJob(system)) {
            rows.push_back(ActionRow("console.downloads", "View in Downloads", [] {
                Svc().stage->PopToRoot();
                Svc().stage->Replace("downloads");
            }));
            rows.push_back(ActionRow("console.cancel", "Cancel", [job] { job->Cancel(); }));
        } else if (!console.installed && !console.available) {
            rows.push_back(ValueRow("console.unavailable", "Core", [] {
                return std::string("No download for this device");
            }));
        } else if (!console.installed) {
            rows.push_back(ActionRow("console.install", "Install", [console] { Start(console, "installed"); },
                                     "Downloads the core that plays these games"));
        } else {
            if (console.update_available) {
                rows.push_back(ActionRow("console.update", "Update", [console] { Start(console, "updated"); }));
            }
            rows.push_back(ActionRow("console.repair", "Repair", [console] { Start(console, "repaired"); }));
            rows.push_back(ActionRow("console.remove", "Remove", [console] {
                Svc().stage->Confirm(TrF("Remove {}?", console.name),
                                     "Deletes this core. Games, saves, and states stay.", "Remove", [console] {
                                         TrackConsoleJob(console.id, console.name, "removed",
                                                         Svc().plugins->Remove(console.id));
                                     });
            }));
        }

        const std::vector<plugins::CoreInfo> cores = svc.plugins->CoresFor(system);
        const auto chosen = svc.plugins->CoreFor(system);
        const auto name = [](const plugins::CoreInfo& core) { return core.name.empty() ? core.id : core.name; };
        if (cores.size() > 1) {
            std::vector<std::string> names;
            for (const plugins::CoreInfo& core : cores) {
                names.push_back(name(core));
            }
            ui::RowSpec row = ChoiceRow(
                "console.core", "Core", std::move(names),
                [system, cores] {
                    const auto current = Svc().plugins->CoreFor(system);
                    for (std::size_t i = 0; current && i < cores.size(); ++i) {
                        if (cores[i].id == current->id) {
                            return static_cast<int>(i);
                        }
                    }
                    return 0;
                },
                [system, cores](int index) {
                    Svc().plugins->SelectCore(system, cores[static_cast<std::size_t>(index)].id);
                    RebuildTop();
                });
            rows.push_back(std::move(row));
        } else if (chosen) {
            rows.push_back(ValueRow("console.core", "Core", [text = name(*chosen)] { return text; }));
        }
        rows.push_back(BfiConsoleRow(system));
        if (chosen) {
            for (const std::string& file : chosen->missing_bios) {
                ui::RowSpec bios = ValueRow("console.bios." + file, file, [] { return std::string("Missing"); });
                bios.description = "Missing from BIOS folder";
                rows.push_back(std::move(bios));
            }
            if (!chosen->system_dir.empty()) {
                rows.push_back(ValueRow("console.bios_dir", "BIOS folder",
                                        [dir = PathToUtf8(chosen->system_dir)] { return dir; }));
                const bool needs_bios = std::any_of(console.bios.begin(), console.bios.end(), [&](const auto& set) {
                    return set.cores.empty() ||
                           std::find(set.cores.begin(), set.cores.end(), chosen->id) != set.cores.end();
                });
                if (needs_bios) {
                    rows.push_back(ActionRow(
                        "console.bios_import", "Add BIOS files",
                        [console, dir = chosen->system_dir] { ImportBios(console, dir); },
                        "Copy from a folder"));
                }
            }
        }
        std::string extensions;
        for (const std::string& extension : console.extensions) {
            extensions += (extensions.empty() ? "" : ", ") + extension;
        }
        if (!extensions.empty()) {
            rows.push_back(ValueRow("console.files", "Game files", [extensions] { return extensions; }));
        }
    }

    static void EngineRows(const plugins::Console& console, std::vector<ui::RowSpec>& rows) {
        const std::string system = console.id;
        const auto app = Svc().plugins->CoreFor(system);
        const bool is_android_app =
            app && app->runner == plugins::Runner::Engine && !app->engine.package.empty();
        if (const JobPtr job = ConsoleJob(system)) {
            rows.push_back(ActionRow("console.downloads", "View in Downloads", [] {
                Svc().stage->PopToRoot();
                Svc().stage->Replace("downloads");
            }));
            rows.push_back(ActionRow("console.cancel", "Cancel", [job] { job->Cancel(); }));
        } else if (console.engine_download && !console.engine_downloaded) {
            if (console.update_available) {
                rows.push_back(ActionRow("console.update", "Update", [console] { Start(console, "updated"); },
                                         "Downloads the latest engine app"));
            } else {
                rows.push_back(ActionRow("console.install", "Install", [console] { Start(console, "installed"); },
                                         "Downloads the engine that plays these games"));
            }
        } else if (console.engine_download) {
            if (console.update_available) {
                rows.push_back(ActionRow("console.update", "Update", [console] { Start(console, "updated"); }));
            }
            if (!is_android_app) {
                rows.push_back(ActionRow("console.repair", "Repair", [console] { Start(console, "repaired"); }));
                rows.push_back(ActionRow("console.remove", "Remove", [console] {
                    Svc().stage->Confirm(TrF("Remove {}?", console.name),
                                         "Deletes this core. Games, saves, and states stay.", "Remove", [console] {
                                             TrackConsoleJob(console.id, console.name, "removed",
                                                             Svc().plugins->Remove(console.id));
                                         });
                }));
            }
        }
        const std::string core_label =
            !console.engine_name.empty() ? console.engine_name
                                         : (app && !app->name.empty() ? app->name : std::string("DenNX"));
        if (!is_android_app && console.engine_download) {
            rows.push_back(ValueRow("console.core", "Core", [core_label] { return core_label; }));
        }
        // The engine app draws the game on its own.
        rows.push_back(ValueRow("console.bfi", BFI_LABEL, [] { return std::string("Not with an engine"); }));
        auto append_extensions = [&] {
            std::string extensions;
            for (const std::string& extension : console.extensions) {
                extensions += (extensions.empty() ? "" : ", ") + extension;
            }
            if (!extensions.empty()) {
                rows.push_back(ValueRow("console.files", "Game files", [extensions] { return extensions; }));
            }
        };
        // On Android the engine is an app of its own (DenNX), installed and started by EmuDEN.
        if (is_android_app) {
            ui::RowSpec row = ValueRow("console.engine", "Engine app", [system] {
                const auto found = Svc().plugins->CoreFor(system);
                return found && found->installed ? (found->name.empty() ? found->id : found->name)
                                                 : std::string("Not installed");
            });
            row.description = "Runs in " + (app->name.empty() ? app->id : app->name) +
                              ", an external app started by EmuDEN";
            rows.push_back(std::move(row));
            append_extensions();
            if (!console.source.empty()) {
                RemoveRow(console, rows);
            }
            return;
        }
        append_extensions();
        ui::RowSpec engine = ValueRow(
            "console.engine", "Engine program",
            [system] {
                const auto install = Svc().engine->Find(system);
                return install ? PathToUtf8(install->executable) : std::string("Not found");
            },
            [system] { ChooseEnginePath(system); });
        const std::string reason = Svc().engine->UnavailableReason(system);
        engine.description = Svc().engine->Available(system) || reason.empty()
                                 ? "Runs in an external engine outside EmuDEN"
                                 : reason;
        rows.push_back(std::move(engine));
        if (!Svc().settings->GetString(engine::PathKey(system)).empty()) {
            rows.push_back(ActionRow(
                "console.engine_auto", "Find the engine automatically",
                [system] {
                    Svc().settings->Remove(engine::PathKey(system));
                    RebuildTop();
                }));
        }
        ui::RowSpec screen = ChoiceRow(
            "console.engine_screen", "Screen", {"Same as EmuDEN", "Full screen", "Window"},
            [system] {
                const std::string value = system::Store().Get(ENGINE_SCREEN_KEY, system::Scope::Console(system));
                return value == "fullscreen" ? 1 : value == "window" ? 2 : 0;
            },
            [system](int index) {
                system::Store().Set(ENGINE_SCREEN_KEY, std::string(index == 1 ? "fullscreen" : index == 2 ? "window" : "app"),
                                    system::Scope::Console(system));
            });
        screen.description = "Override per game";
        rows.push_back(std::move(screen));
        rows.push_back(ValueRow("console.engine_args", "Launch options", [system] {
            const std::vector<std::string> args = Svc().settings->GetList(engine::ArgsKey(system));
            std::string text;
            for (const std::string& arg : args) {
                text += (text.empty() ? "" : " ") + arg;
            }
            return text.empty() ? std::string("Default") : text;
        }));
        rows.back().description = "The list \"" + engine::ArgsKey(system) + "\" in settings.json replaces them";
        if (!console.engine_download) {
            ui::RowSpec note = ValueRow("console.engine_note", "About the engine",
                                        [] { return std::string("Installed emulator"); });
            note.description = "Launches the emulator installed on this device. "
                               "Saves and settings stay in that emulator";
            rows.push_back(std::move(note));
            RemoveRow(console, rows);
        }
    }

    static std::string ResolveEngineCoreId(const plugins::Console& console) {
        Services& svc = Svc();
        if (const auto chosen = svc.plugins->CoreFor(console.id)) {
            if (chosen->runner == plugins::Runner::Engine && chosen->engine.level >= 1) {
                return chosen->id;
            }
        }
        if (console.runner == plugins::Runner::Engine) {
            if (const auto found = FoundEngineCore(console.id)) {
                return found->id;
            }
            return player::FindManifestEngineCoreId(svc.data_dir, pal::AssetsDir(), console.id,
                                                    pal::GetCaps().platform_key);
        }
        return {};
    }

    static void AppendEngineSettingsRow(const plugins::Console& console, std::vector<ui::RowSpec>& rows) {
        Services& svc = Svc();
        const std::string system = console.id;
        const std::string engine_core_id = ResolveEngineCoreId(console);
        if (!engine_core_id.empty()) {
            ui::RowSpec row = ValueRow(
                "console.engine_settings", "Engine Settings",
                [engine_core_id] {
                    const std::size_t count = player::ReadEngineOptions(*Svc().settings, engine_core_id).size();
                    if (count == 0) {
                        return std::string("Default");
                    }
                    return count == 1 ? std::string("1 customized") : std::format("{} customized", count);
                },
                [system] { Svc().stage->Push("engine_settings", {{"system", system}}); });
            row.description = "Resolution, FSR, HDR, and other engine options";
            rows.push_back(std::move(row));
            return;
        }
        if (const auto chosen = svc.plugins->CoreFor(system)) {
            const std::vector<KnownOption> opts = KnownOptionsFor(*chosen);
            if (!opts.empty()) {
                const std::size_t total = opts.size();
                ui::RowSpec row = ValueRow(
                    "console.engine_settings", "Engine Settings",
                    [total] { return total == 1 ? std::string("1 option") : std::format("{} options", total); },
                    [system] { Svc().stage->Push("engine_settings", {{"system", system}}); });
                row.description = "Core options for this console";
                rows.push_back(std::move(row));
            }
        }
        // Installed specialized cores (e.g. Pokemon FullDex, GBA DS) also get direct Engine Settings rows.
        const auto default_core = svc.plugins->CoreFor(system);
        for (const plugins::CoreInfo& other : svc.plugins->CoresFor(system)) {
            if ((default_core && other.id == default_core->id) || !other.Ready() ||
                other.runner != plugins::Runner::Core) {
                continue;
            }
            const std::vector<KnownOption> opts = KnownOptionsFor(other);
            if (opts.empty()) {
                continue;
            }
            const std::string cname = other.name.empty() ? other.id : other.name;
            const std::size_t total = opts.size();
            ui::RowSpec row = ValueRow(
                "console.engine_settings." + other.id, cname + " Settings",
                [total] { return total == 1 ? std::string("1 option") : std::format("{} options", total); },
                [system, cid = other.id] {
                    Svc().stage->Push("engine_settings", {{"system", system}, {"core", cid}});
                });
            row.description = cname + " options";
            rows.push_back(std::move(row));
        }
    }

    static void RemoveRow(const plugins::Console& console, std::vector<ui::RowSpec>& rows) {
        rows.push_back(ActionRow("console.remove", "Remove", [console] {
            Svc().stage->Confirm(TrF("Remove {}?", console.name),
                                 "Removes this plugin. Reinstall from a file to bring it back. Games, saves, "
                                 "and the engine stay.",
                                 "Remove", [console] {
                                     TrackConsoleJob(console.id, console.name, "removed",
                                                     Svc().plugins->Remove(console.id));
                                 });
        }));
    }

    std::uint64_t revision_ = 0;
    std::uint64_t downloads_revision_ = 0;
    int bios_imports_ = 0;
};

} // namespace

DEN_REGISTER_SCREEN("console", ConsoleScreen);

} // namespace den::app
