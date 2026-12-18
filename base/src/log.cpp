// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <atomic>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <mutex>
#include <system_error>

#include "den/base/log.h"

namespace den::log {

namespace {
std::mutex g_mutex;
std::ofstream g_file;
std::filesystem::path g_path;
std::atomic<int> g_minimum{static_cast<int>(Level::Info)};
const auto g_start = std::chrono::steady_clock::now();
} // namespace

void SetFile(const std::filesystem::path& file) {
    std::lock_guard lock(g_mutex);
    g_file.close();
    std::error_code ec;
    if (std::filesystem::is_regular_file(file, ec) && std::filesystem::file_size(file, ec) > 0) {
        std::filesystem::path prev = file;
        prev.replace_filename("log.prev.txt");
        std::filesystem::remove(prev, ec);
        std::filesystem::rename(file, prev, ec);
    }
    g_path = file;
    g_file.open(file, std::ios::binary | std::ios::trunc);
}

std::filesystem::path CurrentFile() {
    std::lock_guard lock(g_mutex);
    return g_path;
}

void SetMinimumLevel(Level level) {
    g_minimum.store(static_cast<int>(level), std::memory_order_release);
}

Level MinimumLevel() {
    return static_cast<Level>(g_minimum.load(std::memory_order_acquire));
}

void Write(Level level, std::string_view tag, std::string_view text) {
    if (static_cast<int>(level) < g_minimum.load(std::memory_order_acquire)) {
        return;
    }
    static constexpr const char* NAMES[] = {"debug", "info", "warn", "error"};
    const double seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - g_start).count();
    const std::string line =
        std::format("[{:9.3f}] {} {}: {}\n", seconds, NAMES[static_cast<int>(level)], tag, text);
    std::lock_guard lock(g_mutex);
    std::fwrite(line.data(), 1, line.size(), stderr);
    if (g_file.is_open()) {
        g_file << line;
        g_file.flush();
    }
}

} // namespace den::log
