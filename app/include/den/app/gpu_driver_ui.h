// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <optional>
#include <string>
#include <vector>

#include "den/system/gpu_drivers.h"
#include "den/ui/widgets.h"

namespace den::app {

std::string DriverOptionLabel(const system::GpuDriverInfo& info);
std::vector<ui::RowSpec> GlobalGpuDriverRows();
std::optional<ui::RowSpec> ScopedGpuDriverRow(const std::string& id, const system::Scope& scope);

} // namespace den::app
