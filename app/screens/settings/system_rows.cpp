// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// System: version, folders, engines.

#include "den/app/app.h"
#include "den/app/pages.h"
#include "den/app/registry.h"
#include "den/base/files.h"
#include "den/base/log.h"
#include "den/platform/pal.h"
#include "den/system/diagnostics.h"
#include "den/system/info.h"
#include "keyboard.h"

namespace den::app {

namespace {

std::vector<ui::RowSpec> SystemRows() {
    std::vector<ui::RowSpec> rows;
    rows.push_back(ValueRow("system.version", "Version", [] { return system::Describe(); }));
    ui::RowSpec data = ValueRow("system.data", "Data folder", [] { return PathToUtf8(Svc().data_dir); });
    data.description = pal::IsPortable() ? "Portable: the \"user\" folder next to the program"
                                         : "Saves, states, covers and settings";
    rows.push_back(std::move(data));
    AddKeyboardRow(rows);

    if (pal::GetCaps().child_processes) {
        for (const plugins::Console& console : Svc().plugins->Consoles()) {
            if (console.runner != plugins::Runner::Engine) {
                continue;
            }
            ui::RowSpec engine = ValueRow(
                "system.engine." + console.id, console.name + " engine",
                [id = console.id] {
                    const auto install = Svc().engine->Find(id);
                    return install ? PathToUtf8(install->executable) : std::string("Not found");
                },
                [id = console.id] { ChooseEnginePath(id); });
            engine.description = "Choose the engine's program";
            rows.push_back(std::move(engine));
        }
    }

    rows.push_back(ToggleRow(
        "system.verbose_logging", "Verbose logging",
        [] { return log::MinimumLevel() == log::Level::Debug; },
        [](bool on) {
            log::SetMinimumLevel(on ? log::Level::Debug : log::Level::Info);
            Svc().settings->SetBool("system.verbose_logging", on);
        }));
    rows.push_back(ActionRow(
        "system.export_diagnostics", "Export diagnostics",
        [] {
            Svc().jobs->Run(
                "Export diagnostics",
                [](Job&) {
                    const auto res = system::ExportDiagnostics(Svc().data_dir, Svc().settings);
                    if (!res) {
                        return res.status();
                    }
                    log::Info("system", "exported diagnostics to {}", PathToUtf8(res.value()));
                    return Status{};
                },
                [](Job& job) {
                    Svc().stage->Toast(
                        job.State() == JobState::Done ? "Diagnostics zip saved under diagnostics/" : job.Error(),
                        4.0f);
                });
        },
        "Saves logs and redacted settings as a zip (no ROMs, saves, keys, or tokens)"));

    rows.push_back(ActionRow("system.quit", "Close EmuDEN", [] {
        Svc().stage->Confirm("Close EmuDEN?", "The app closes and returns to the system.", "Close",
                             [] { Svc().quit = true; });
    }));
    return rows;
}

} // namespace

DEN_REGISTER_SETTINGS(100, "System", SystemRows);

} // namespace den::app
