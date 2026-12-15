// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "library_online.h"

#include <algorithm>
#include <set>

#include "den/base/files.h"

namespace den::app {

std::string OnlineEntryId(std::string_view system, std::string_view raw_name) {
    return std::string(ONLINE_ID_PREFIX) + std::string(system) + "/" + std::string(raw_name);
}

bool IsOnlineEntryId(std::string_view id) {
    return id.starts_with(ONLINE_ID_PREFIX);
}

bool ParseOnlineEntryId(std::string_view id, std::string& system, std::string& raw_name) {
    if (!IsOnlineEntryId(id)) {
        return false;
    }
    const std::size_t slash = id.find('/', ONLINE_ID_PREFIX.size());
    if (slash == std::string_view::npos || slash == ONLINE_ID_PREFIX.size() || slash + 1 >= id.size()) {
        return false;
    }
    system = std::string(id.substr(ONLINE_ID_PREFIX.size(), slash - ONLINE_ID_PREFIX.size()));
    raw_name = std::string(id.substr(slash + 1));
    return true;
}

bool OnlineGamesSyncEnabled(std::string_view active_provider, const std::vector<std::string>& categories) {
    if (active_provider.empty()) {
        return false;
    }
    return std::find(categories.begin(), categories.end(), "games") != categories.end();
}

std::vector<OnlineGameSummary> FilterMissingOnlineGames(const std::vector<LocalGameIdentity>& locals,
                                                        const std::vector<OnlineGameSummary>& remotes) {
    std::set<std::string> local_keys;
    for (const LocalGameIdentity& local : locals) {
        const std::string sys = ToLower(local.system);
        if (sys.empty()) {
            continue;
        }
        for (const std::string_view cand :
             {std::string_view(local.original_name), std::string_view(local.stem), std::string_view(local.name)}) {
            if (!cand.empty()) {
                local_keys.insert(sys + "\n" + ToLower(cand));
            }
        }
    }

    std::vector<OnlineGameSummary> out;
    std::set<std::string> seen_remote;
    for (const OnlineGameSummary& remote : remotes) {
        if (remote.present || remote.system.empty() || remote.name.empty()) {
            continue;
        }
        const std::string key = ToLower(remote.system) + "\n" + ToLower(remote.name);
        if (local_keys.contains(key) || !seen_remote.insert(key).second) {
            continue;
        }
        out.push_back(remote);
    }
    return out;
}

std::optional<std::size_t> FindMatchingRemoteGameIndex(const LocalGameIdentity& local,
                                                       const std::vector<OnlineGameSummary>& remotes) {
    const std::string sys = ToLower(local.system);
    if (sys.empty()) {
        return std::nullopt;
    }
    std::set<std::string> candidates;
    for (const std::string_view cand :
         {std::string_view(local.original_name), std::string_view(local.stem), std::string_view(local.name)}) {
        if (!cand.empty()) {
            candidates.insert(ToLower(cand));
        }
    }
    if (candidates.empty()) {
        return std::nullopt;
    }
    for (std::size_t i = 0; i < remotes.size(); ++i) {
        if (ToLower(remotes[i].system) == sys && candidates.contains(ToLower(remotes[i].name))) {
            return i;
        }
    }
    return std::nullopt;
}

bool CanDeleteLocalGame(std::string_view system, std::string_view path) {
    if (path.empty()) {
        return false;
    }
    const std::string sys = ToLower(system);
    for (const char* blocked : {"steam", "pc", "windows", "linux", "macos", "gog", "epic", "heroic",
                                "lutris", "itch", "droiddeck", "pcstream", "psremote", "android"}) {
        if (sys == blocked) {
            return false;
        }
    }
    return true;
}

} // namespace den::app
