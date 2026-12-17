// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <windows.h>

#include <cstdio>
#include <filesystem>
#include <format>
#include <string>
#include <string_view>

#include "den/base/files.h"
#include "den/base/json.h"
#include "den/host/service_win.h"

namespace {

std::filesystem::path ExePath() {
    wchar_t buf[MAX_PATH]{};
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    return std::filesystem::path(buf);
}

} // namespace

int main(int argc, char** argv) {
    if (!SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)) {
        SetProcessDPIAware();
    }
    bool as_service = false;
    bool as_worker = false;
    bool install_service = false;
    bool uninstall_service = false;
    bool restart_host = false;
    bool query_status = false;
    bool optimize = false;
    std::string pin;
    std::filesystem::path user_data_dir;

    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--service") {
            as_service = true;
        } else if (arg == "--worker" || arg == "--daemon") {
            as_worker = true;
        } else if (arg == "--install-service") {
            install_service = true;
        } else if (arg == "--uninstall-service") {
            uninstall_service = true;
        } else if (arg == "--restart") {
            restart_host = true;
        } else if (arg == "--status") {
            query_status = true;
        } else if (arg == "--optimize") {
            optimize = true;
        } else if (arg == "--pin" && i + 1 < argc) {
            pin = argv[++i];
        } else if (arg == "--user-data" && i + 1 < argc) {
            user_data_dir = den::PathFromUtf8(argv[++i]);
        }
    }

    if (as_service) {
        return den::host::RunServiceSupervisor();
    }
    if (install_service) {
        std::string mode;
        const den::Status st = den::host::InstallAndStartHostService(ExePath(), user_data_dir, mode);
        const std::string out = den::WriteJson(den::JsonObject({
            {"ok", den::JsonBool(st.ok)},
            {"mode", den::JsonString(mode)},
            {"error", den::JsonString(st.error)},
        }));
        std::fwrite(out.data(), 1, out.size(), stdout);
        std::fputc('\n', stdout);
        return st.ok ? 0 : 1;
    }
    if (uninstall_service) {
        const den::Status st = den::host::UninstallHostService();
        const std::string out = den::WriteJson(den::JsonObject({
            {"ok", den::JsonBool(st.ok)},
            {"error", den::JsonString(st.error)},
        }));
        std::fwrite(out.data(), 1, out.size(), stdout);
        std::fputc('\n', stdout);
        return st.ok ? 0 : 1;
    }
    if (restart_host) {
        const den::Status st = den::host::RestartHostService(user_data_dir);
        const std::string out = den::WriteJson(den::JsonObject({
            {"ok", den::JsonBool(st.ok)},
            {"error", den::JsonString(st.error)},
        }));
        std::fwrite(out.data(), 1, out.size(), stdout);
        std::fputc('\n', stdout);
        return st.ok ? 0 : 1;
    }
    if (!pin.empty()) {
        const den::Status st = den::host::SendPinToRunningHost(user_data_dir, pin);
        const std::string out = den::WriteJson(den::JsonObject({
            {"ok", den::JsonBool(st.ok)},
            {"error", den::JsonString(st.error)},
        }));
        std::fwrite(out.data(), 1, out.size(), stdout);
        std::fputc('\n', stdout);
        return st.ok ? 0 : 1;
    }
    if (optimize) {
        const den::Status st = den::host::TriggerAutoOptimize(user_data_dir);
        const std::string out = den::WriteJson(den::JsonObject({
            {"ok", den::JsonBool(st.ok)},
            {"error", den::JsonString(st.error)},
        }));
        std::fwrite(out.data(), 1, out.size(), stdout);
        std::fputc('\n', stdout);
        return st.ok ? 0 : 1;
    }
    if (query_status) {
        const std::string json = den::host::QueryHostStatusJson(user_data_dir);
        std::fwrite(json.data(), 1, json.size(), stdout);
        return 0;
    }

    // Default or --worker / --daemon: run background server until stopped.
    if (as_worker) {
        FreeConsole();
    }
    return den::host::RunHostWorker(user_data_dir);
}
