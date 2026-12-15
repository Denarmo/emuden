// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace den::app {

inline constexpr std::string_view ONLINE_ID_PREFIX = "online:";

struct LocalGameIdentity {
    std::string system;
    std::string name;
    std::string original_name;
    std::string stem;
};

struct OnlineGameSummary {
    std::string system;
    std::string name;
    std::uint64_t size = 0;
    bool present = false;
};

std::string OnlineEntryId(std::string_view system, std::string_view raw_name);
bool IsOnlineEntryId(std::string_view id);
bool ParseOnlineEntryId(std::string_view id, std::string& system, std::string& raw_name);
bool OnlineGamesSyncEnabled(std::string_view active_provider, const std::vector<std::string>& categories);
std::vector<OnlineGameSummary> FilterMissingOnlineGames(const std::vector<LocalGameIdentity>& locals,
                                                        const std::vector<OnlineGameSummary>& remotes);
std::optional<std::size_t> FindMatchingRemoteGameIndex(const LocalGameIdentity& local,
                                                       const std::vector<OnlineGameSummary>& remotes);
bool CanDeleteLocalGame(std::string_view system, std::string_view path);

} // namespace den::app
