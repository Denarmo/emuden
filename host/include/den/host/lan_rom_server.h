// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "den/base/result.h"

namespace den::host {

struct LocalRomRecord {
    std::string system;
    std::string name;
    std::string filename;
    std::string portable_path; // "games/<system>/<filename>"
    std::filesystem::path local_path;
    std::uint64_t size = 0;
    std::int64_t mtime = 0;
};

/// Indexes shareable ROMs from `<user_data_dir>/cache.json` and `<user_data_dir>/library.json`
/// (strictly excluding PC/Steam games).
std::vector<LocalRomRecord> IndexLocalRoms(const std::filesystem::path& user_data_dir);

/// HTTP/1.1 range-capable server exposing `/emuden/roms/catalog` and `/emuden/roms/file`.
class LanRomServer {
public:
    LanRomServer(std::filesystem::path user_data_dir,
                 std::string host_name,
                 std::string unique_id);
    ~LanRomServer();

    LanRomServer(const LanRomServer&) = delete;
    LanRomServer& operator=(const LanRomServer&) = delete;

    Status Start(std::uint16_t listen_port);
    void Stop();

    bool Running() const {
        return running_.load();
    }
    std::uint16_t Port() const {
        return bound_port_.load();
    }

    void RefreshCatalog();
    std::size_t CatalogCount() const;
    std::vector<LocalRomRecord> CatalogSnapshot() const;

private:
    void AcceptLoop();
    void HandleClient(std::intptr_t client_sock);
    std::string BuildCatalogJson() const;

    std::filesystem::path user_data_dir_;
    std::string host_name_;
    std::string unique_id_;

    std::atomic<bool> running_{false};
    std::atomic<bool> stop_requested_{false};
    std::atomic<std::uint16_t> bound_port_{0};
    std::intptr_t listen_sock_ = -1;
    std::thread accept_thread_;

    mutable std::mutex catalog_mutex_;
    std::vector<LocalRomRecord> records_;
    std::map<std::string, LocalRomRecord> by_path_lower_;
};

} // namespace den::host
