// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Pre-launch Engine Settings for a console: lets the user change ECP engine settings
// (stored in engine_options.<core_id>) or cached libretro core options before opening a game.
// Route "engine_settings", param "system".

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <format>

#include "den/app/app.h"
#include "den/app/engine_setup.h"
#include "den/app/frame.h"
#include "den/app/game_prefs.h"
#include "den/app/pages.h"
#include "den/app/registry.h"
#include "den/base/json.h"
#include "den/platform/pal.h"
#include "den/player/session.h"
#include "den/system/settings.h"

namespace den::app {

namespace {

std::string ResolveEngineCoreId(const plugins::Console& console) {
    Services& svc = Svc();
    if (const auto chosen = svc.plugins->CoreFor(console.id)) {
        if (chosen->runner == plugins::Runner::Engine) {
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

ui::RowSpec EngineSettingRow(const std::string& core_id, const engine::SettingDef& setting) {
    const std::string row_id = "engine_opt." + setting.key;
    const std::string label = setting.label.empty() ? setting.key : setting.label;
    const auto get = [core_id, key = setting.key, fallback = setting.default_value] {
        return player::GetEngineOption(*Svc().settings, core_id, key).value_or(fallback);
    };
    const auto set = [core_id, key = setting.key, applies = setting.applies](const std::string& value) {
        Services& svc = Svc();
        player::SetEngineOption(*svc.settings, core_id, key, value);
        if (svc.engine && svc.engine->Running()) {
            const engine::LaunchRequest* current = svc.engine->Current();
            const std::string running_core =
                current && current->install && !current->install->core_id.empty()
                    ? current->install->core_id
                    : (current ? current->system : std::string());
            if (running_core == core_id) {
                if (engine::Control* control = svc.engine->Control(); control && control->Has("settings")) {
                    const Result<std::string> res = control->SetSetting(key, value);
                    if (!res) {
                        svc.stage->Toast(res.error().empty() ? "Setting could not be applied" : res.error(), 4.0f);
                    } else if (res.value() == "restart" || applies == "restart") {
                        svc.stage->Toast("Takes effect on restart");
                    } else {
                        svc.stage->Toast("Applied");
                    }
                }
            }
        }
    };

    ui::RowSpec row;
    if (setting.type == "toggle") {
        row = ToggleRow(
            row_id, label,
            [get] {
                const std::string v = get();
                return v == "true" || v == "1" || v == "on";
            },
            [set](bool on) { set(on ? "true" : "false"); });
    } else if (setting.type == "choice" && !setting.choices.empty()) {
        std::vector<std::string> labels;
        labels.reserve(setting.choices.size());
        for (const auto& [value, text] : setting.choices) {
            labels.push_back(text.empty() ? value : text);
        }
        row = ChoiceRow(
            row_id, label, std::move(labels),
            [get, choices = setting.choices] {
                const std::string current = get();
                for (std::size_t i = 0; i < choices.size(); ++i) {
                    if (choices[i].first == current) {
                        return static_cast<int>(i);
                    }
                }
                return 0;
            },
            [set, choices = setting.choices](int index) {
                if (index >= 0 && static_cast<std::size_t>(index) < choices.size()) {
                    set(choices[static_cast<std::size_t>(index)].first);
                }
            });
    } else if (setting.type == "range" && setting.max > setting.min && setting.step > 0) {
        const bool whole = setting.step == std::floor(setting.step);
        const auto fmt = [whole](float value) {
            return whole ? std::format("{}", static_cast<long long>(std::lround(value)))
                         : std::format("{:.2f}", value);
        };
        row = SliderRow(
            row_id, label, static_cast<float>(setting.min), static_cast<float>(setting.max),
            static_cast<float>(setting.step),
            [get] { return static_cast<float>(std::strtod(get().c_str(), nullptr)); },
            [set, whole](float value) {
                set(whole ? std::format("{}", static_cast<long long>(std::lround(value)))
                          : std::format("{}", value));
            },
            fmt);
    } else {
        row = ValueRow(row_id, label, get);
    }

    if (!setting.help.empty()) {
        row.description = setting.help;
    } else if (setting.applies == "restart") {
        row.description = "Applies on next game launch";
    }
    return row;
}

class EngineSettingsScreen final : public ui::Page {
public:
    void Build() override {
        Services& svc = Svc();
        const std::string system = Param("system");
        const std::string core_param = Param("core");
        const auto console = svc.plugins->FindConsole(system);
        std::optional<plugins::CoreInfo> explicit_core;
        if (!core_param.empty()) {
            for (const plugins::CoreInfo& candidate : svc.plugins->CoresFor(system)) {
                if (candidate.id == core_param) {
                    explicit_core = candidate;
                    break;
                }
            }
        }
        std::string title = console ? console->name + " — Engine Settings" : "Engine Settings";
        if (explicit_core) {
            const std::string cname = explicit_core->name.empty() ? explicit_core->id : explicit_core->name;
            title = cname + " — Engine Settings";
        }
        ui::Node* content = BuildLevelFrame(*this, title);
        ui::Node* list = content->Add(ui::MakeList(8));
        list->id = "engine_settings.list";
        list->pad_bottom = 24;
        if (!console) {
            list->Emplace<ui::Label>("This console is not known any more.")->tone = ui::Tone::Dim;
            return;
        }

        if (explicit_core) {
            if (explicit_core->runner == plugins::Runner::Engine) {
                BuildEngineOptions(list, *console, explicit_core->id);
            } else {
                BuildCoreOptions(list, *console, *explicit_core);
            }
            return;
        }
        const std::string engine_core_id = ResolveEngineCoreId(*console);
        if (!engine_core_id.empty()) {
            BuildEngineOptions(list, *console, engine_core_id);
            return;
        }
        if (const auto chosen = svc.plugins->CoreFor(system)) {
            BuildCoreOptions(list, *console, *chosen);
            return;
        }
        list->Emplace<ui::Label>("No engine or core is configured for this console yet.")->tone = ui::Tone::Dim;
    }

private:
    static void BuildEngineOptions(ui::Node* list, const plugins::Console& console, const std::string& core_id) {
        Services& svc = Svc();
        const auto cached = player::LoadEngineSchema(svc.data_dir, core_id);
        const auto manifest = player::LoadManifestEngineSettings(svc.data_dir, pal::AssetsDir(), console.id);
        const auto schema = player::MergeEngineSchemas(cached, manifest);

        if (schema.empty()) {
            list->Emplace<ui::Label>(
                    "No engine settings are cached yet. Open a game once so the engine can report its settings.")
                ->tone = ui::Tone::Dim;
            return;
        }

        std::vector<std::string> groups;
        for (const engine::SettingDef& setting : schema) {
            const std::string group = setting.group.empty() ? "Engine Settings" : setting.group;
            if (std::find(groups.begin(), groups.end(), group) == groups.end()) {
                groups.push_back(group);
            }
        }
        for (const std::string& group : groups) {
            auto heading = ui::MakeHeading(group);
            heading->pad_top = 14;
            heading->pad_bottom = 4;
            list->Add(std::move(heading));
            std::vector<ui::RowSpec> rows;
            for (const engine::SettingDef& setting : schema) {
                const std::string setting_group = setting.group.empty() ? "Engine Settings" : setting.group;
                if (setting_group == group) {
                    rows.push_back(EngineSettingRow(core_id, setting));
                }
            }
            AddRows(list, std::move(rows));
        }

        std::vector<ui::RowSpec> actions;
        actions.push_back(ActionRow(
            "engine_settings.reset", "Reset engine settings",
            [core_id, name = console.name] {
                Svc().stage->Confirm("Reset engine settings?",
                                     "Restores all engine settings for " + name + " back to their defaults.",
                                     "Reset", [core_id] {
                                         player::ClearAllEngineOptions(*Svc().settings, core_id);
                                         Svc().stage->Toast("Engine settings reset to defaults");
                                         RebuildTop();
                                     });
            },
            "Restores all engine settings for this console to defaults"));
        AddRows(list, std::move(actions));
    }

    static void BuildCoreOptions(ui::Node* list, const plugins::Console& console, const plugins::CoreInfo& core) {
        const std::vector<KnownOption> options = KnownOptionsFor(core);
        if (options.empty()) {
            list->Emplace<ui::Label>(
                    "No core options are cached yet. Open a game once so the core can report its options.")
                ->tone = ui::Tone::Dim;
            return;
        }

        const std::string default_group = (core.name.empty() ? core.id : core.name) + " Options";
        const std::string core_options_name = core.options_name.empty() ? core.id : core.options_name;
        const system::Scope scope = system::Scope::Console(console.id);

        std::vector<std::string> groups;
        for (const KnownOption& option : options) {
            const std::string g = option.category.empty() ? default_group : option.category;
            if (std::find(groups.begin(), groups.end(), g) == groups.end()) {
                groups.push_back(g);
            }
        }

        for (const std::string& group : groups) {
            auto heading = ui::MakeHeading(group);
            heading->pad_top = 14;
            heading->pad_bottom = 4;
            list->Add(std::move(heading));

            std::vector<ui::RowSpec> rows;
            for (const KnownOption& option : options) {
                const std::string g = option.category.empty() ? default_group : option.category;
                if (g != group || option.values.empty()) {
                    continue;
                }
                const std::string global_key = GlobalOptionKey(core_options_name, option.key);
                const std::string layer_key = OptionKey(core.id, option.key);
                const std::vector<std::string>& display =
                    option.value_labels.size() == option.values.size() ? option.value_labels : option.values;
                ui::RowSpec row = ChoiceRow(
                    "core_opt." + option.key, option.label.empty() ? option.key : option.label, display,
                    [global_key, layer_key, scope, option] {
                        std::string current = option.fallback;
                        if (system::HasStore() && system::Store().IsSet(layer_key, scope)) {
                            const JsonValue resolved = system::Store().Resolve(layer_key, scope);
                            if (resolved.kind == JsonValue::Kind::String && !resolved.string.empty()) {
                                current = resolved.string;
                            }
                        } else if (Svc().settings->Has(global_key)) {
                            current = Svc().settings->GetString(global_key, option.fallback);
                        }
                        const auto it = std::find(option.values.begin(), option.values.end(), current);
                        return it == option.values.end() ? 0 : static_cast<int>(it - option.values.begin());
                    },
                    [global_key, layer_key, scope, values = option.values](int index) {
                        if (index < 0 || static_cast<std::size_t>(index) >= values.size()) {
                            return;
                        }
                        const std::string& chosen_val = values[static_cast<std::size_t>(index)];
                        Svc().settings->SetString(global_key, chosen_val);
                        if (system::HasStore()) {
                            system::Store().SetJson(layer_key, JsonString(chosen_val), scope);
                        }
                    });
                if (!option.help.empty()) {
                    row.description = option.help;
                }
                rows.push_back(std::move(row));
            }
            AddRows(list, std::move(rows));
        }

        std::vector<ui::RowSpec> actions;
        actions.push_back(ActionRow(
            "engine_settings.reset", "Reset core options",
            [core, core_options_name, scope, options] {
                Svc().stage->Confirm("Reset core options?",
                                     "Restores all core options for this console back to their defaults.", "Reset",
                                     [core, core_options_name, scope, options] {
                                         for (const KnownOption& option : options) {
                                             Svc().settings->Remove(GlobalOptionKey(core_options_name, option.key));
                                             if (system::HasStore()) {
                                                 system::Store().Clear(OptionKey(core.id, option.key), scope);
                                             }
                                         }
                                         Svc().stage->Toast("Core options reset to defaults");
                                         RebuildTop();
                                     });
            },
            "Restores all core options for this console to defaults"));
        AddRows(list, std::move(actions));
    }
};

} // namespace

DEN_REGISTER_SCREEN("engine_settings", EngineSettingsScreen);

} // namespace den::app
