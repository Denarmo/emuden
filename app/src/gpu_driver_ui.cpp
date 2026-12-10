// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <filesystem>
#include <format>
#include <system_error>

#include "den/app/app.h"
#include "den/app/gpu_driver_ui.h"
#include "den/app/pages.h"
#include "den/app/registry.h"
#include "den/platform/engine_apps.h"

namespace den::app {

namespace {

std::string DriverLabelById(const std::vector<system::GpuDriverInfo>& drivers,
                            const std::string& id) {
    if (id.empty() || id == system::SYSTEM_GPU_DRIVER_ID) {
        return "System default";
    }
    for (const system::GpuDriverInfo& info : drivers) {
        if (info.id == id) {
            return DriverOptionLabel(info);
        }
    }
    return "System default";
}

void PollPickedGpuDriverZip() {
    const auto picked = pal::engine_apps::TakePickedGpuDriverZip();
    if (!picked) {
        return;
    }
    Result<system::GpuDriverInfo> imported =
        system::ImportDriverZip(Svc().data_dir, *picked);
    std::error_code ec;
    std::filesystem::remove(*picked, ec);
    if (!imported.ok()) {
        Svc().stage->Toast(imported.error(), 6.0f);
        return;
    }
    Svc().stage->Toast("Imported GPU driver: " + DriverOptionLabel(*imported));
    RebuildTop();
}

} // namespace

std::string DriverOptionLabel(const system::GpuDriverInfo& info) {
    return info.driver_version.empty()
               ? info.name
               : std::format("{} ({})", info.name, info.driver_version);
}

std::vector<ui::RowSpec> GlobalGpuDriverRows() {
    std::vector<ui::RowSpec> rows;
    if (!pal::engine_apps::Available()) {
        return rows;
    }

    const std::vector<system::GpuDriverInfo> drivers =
        system::ListInstalledDrivers(Svc().data_dir);
    std::vector<std::string> options{"System default"};
    std::vector<std::string> ids{system::SYSTEM_GPU_DRIVER_ID};
    for (const system::GpuDriverInfo& info : drivers) {
        options.push_back(DriverOptionLabel(info));
        ids.push_back(info.id);
    }

    ui::RowSpec drv = ChoiceRow(
        "device.gpu_driver", "Default GPU driver", std::move(options),
        [ids] {
            const std::string chosen = system::Store().Get(system::GPU_DRIVER_KEY);
            for (int i = 0; i < static_cast<int>(ids.size()); ++i) {
                if (ids[i] == chosen) {
                    return i;
                }
            }
            return 0;
        },
        [ids](int index) {
            if (index >= 0 && index < static_cast<int>(ids.size())) {
                system::Store().Set(system::GPU_DRIVER_KEY, ids[index]);
            }
        });
    drv.description = "On this device only";
    rows.push_back(std::move(drv));

    if (pal::engine_apps::CanPickGpuDriverZip()) {
        rows.push_back(ActionRow(
            "device.gpu_driver_import", "Import GPU driver (.zip)",
            [] {
                if (!pal::engine_apps::PickGpuDriverZip()) {
                    Svc().stage->Toast("Could not open GPU driver picker");
                }
            },
            "AdrenoTools driver archive for Vulkan engines"));
    }

    for (const system::GpuDriverInfo& info : drivers) {
        if (info.source != "imported") {
            continue;
        }
        const std::string title = DriverOptionLabel(info);
        rows.push_back(ActionRow(
            "device.gpu_driver.remove." + info.id, "Remove GPU driver: " + title,
            [id = info.id, title] {
                Svc().stage->Confirm(
                    "Remove GPU driver?",
                    "Delete " + title + " from this device?", "Remove",
                    [id, title] {
                        const Status removed =
                            system::RemoveImportedDriver(Svc().data_dir, id);
                        if (!removed.ok) {
                            Svc().stage->Toast(removed.error, 5.0f);
                            return;
                        }
                        if (system::Store().Get(system::GPU_DRIVER_KEY) == id) {
                            system::Store().Set(
                                system::GPU_DRIVER_KEY,
                                std::string(system::SYSTEM_GPU_DRIVER_ID));
                        }
                        Svc().stage->Toast("Removed " + title);
                        RebuildTop();
                    });
            },
            info.library_name));
    }
    return rows;
}

std::optional<ui::RowSpec> ScopedGpuDriverRow(const std::string& id, const system::Scope& scope) {
    if (!pal::engine_apps::Available()) {
        return std::nullopt;
    }

    const system::Scope parent =
        scope.layer() == system::Layer::Game
            ? system::Scope::Console(scope.system)
            : system::Scope::Global();
    const std::vector<system::GpuDriverInfo> drivers =
        system::ListInstalledDrivers(Svc().data_dir);
    const std::string inherited =
        DriverLabelById(drivers, system::Store().Get(system::GPU_DRIVER_KEY, parent));

    std::vector<std::string> options{"Inherit (" + inherited + ")", "System default"};
    std::vector<std::string> ids{"", system::SYSTEM_GPU_DRIVER_ID};
    for (const system::GpuDriverInfo& info : drivers) {
        options.push_back(DriverOptionLabel(info));
        ids.push_back(info.id);
    }

    ui::RowSpec row = ChoiceRow(
        id, "GPU driver", std::move(options),
        [ids, scope] {
            if (!system::Store().IsSet(system::GPU_DRIVER_KEY.name(), scope)) {
                return 0;
            }
            const std::string chosen = system::Store().Get(system::GPU_DRIVER_KEY, scope);
            for (int i = 1; i < static_cast<int>(ids.size()); ++i) {
                if (ids[i] == chosen) {
                    return i;
                }
            }
            return 1;
        },
        [ids, scope](int index) {
            if (index <= 0) {
                system::Store().Clear(system::GPU_DRIVER_KEY.name(), scope);
            } else if (index < static_cast<int>(ids.size())) {
                system::Store().Set(system::GPU_DRIVER_KEY, ids[index], scope);
            }
        });
    row.description = "On this device only";
    return row;
}

DEN_REGISTER_FRAME(PollPickedGpuDriverZip);

} // namespace den::app
