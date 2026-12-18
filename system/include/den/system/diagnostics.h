// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// One-click diagnostics exporter: bundles system info, rotated logs, and redacted settings.
// Never includes ROMs, saves, save states, BIOS files, credentials, tokens, or API keys.

#pragma once

#include <filesystem>
#include <string>

#include "den/base/result.h"

namespace den::store {
class Settings;
}

namespace den::system {

/// Writes a redacted diagnostics .zip bundle to `output_zip` (or `<data_dir>/diagnostics/`
/// when empty) and returns its path.
Result<std::filesystem::path> ExportDiagnostics(const std::filesystem::path& data_dir,
                                                const store::Settings* settings,
                                                const std::filesystem::path& output_zip = {});

} // namespace den::system
