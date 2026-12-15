// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Bundled and user-provided offline cheats database: loaded from <assets>/cheats/database.json
// plus optional .json / .cht files in <data>/cheats/db/, matched against a game's system,
// title or title ID, and browsed by console or search query.

#pragma once

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace den::player {

struct CheatDbEntry {
    std::string name;
    std::string code;
    std::string note;

    bool operator==(const CheatDbEntry&) const = default;
};

struct CheatDbGame {
    std::string system;
    std::string title;
    std::vector<std::string> aliases;
    std::string title_id;
    std::vector<CheatDbEntry> cheats;

    bool operator==(const CheatDbGame&) const = default;
};

struct CheatDatabase {
    int version = 1;
    std::vector<CheatDbGame> games;
};

/// Loads <assets_dir>/cheats/database.json and any extra .json or .cht files under
/// <data_dir>/cheats/db/ (sorted by path). Missing or unreadable files are skipped.
CheatDatabase LoadCheatDatabase(const std::filesystem::path& assets_dir,
                                const std::filesystem::path& data_dir = {});

/// Normalizes a game title for matching: strips parenthetical/bracketed region & revision tags
/// like "(USA)", "(Europe)", "(Rev 1)", "[!]", drops punctuation, and lowercases.
std::string NormalizeCheatDbTitle(std::string_view title);

/// Returns ranked matches for `game_name` (and optional `title_id`) on `system` (empty `system`
/// matches any system; "switch" and "switch2" are treated as compatible).
/// Scoring order: title_id match > exact normalized title/alias > token overlap.
std::vector<CheatDbGame> MatchCheatDbGames(const CheatDatabase& db, std::string_view system,
                                           std::string_view game_name, std::string_view title_id = "");

/// Filters `db` by optional `system_filter` (empty or "all" = every system) and optional
/// case-insensitive substring/word `query` across titles, aliases, systems, title IDs, and
/// cheat names.
std::vector<CheatDbGame> SearchCheatDbGames(const CheatDatabase& db, std::string_view system_filter,
                                            std::string_view query);

} // namespace den::player
