// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <filesystem>
#include <fstream>
#include <set>
#include <string>

#include <catch2/catch_test_macros.hpp>

#include "den/base/files.h"
#include "den/player/cheat_db.h"
#include "den/player/cheats.h"

using namespace den;
using namespace den::player;
namespace fs = std::filesystem;

namespace {

fs::path FreshDir(const char* name) {
    const fs::path dir = fs::temp_directory_path() / "den_player_tests" / name;
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    return dir;
}

void WriteText(const fs::path& file, const std::string& text) {
    std::error_code ec;
    fs::create_directories(file.parent_path(), ec);
    std::ofstream(file, std::ios::binary) << text;
}

} // namespace

TEST_CASE("bundled offline cheats database loads cleanly", "[player][cheat_db]") {
    const fs::path assets_dir = PathFromUtf8(DEN_ASSETS_DIR);
    const CheatDatabase db = LoadCheatDatabase(assets_dir);

    CHECK(db.version == 1);
    REQUIRE(db.games.size() >= 60);

    std::set<std::string> systems;
    for (const CheatDbGame& game : db.games) {
        INFO(game.title);
        CHECK_FALSE(game.system.empty());
        CHECK_FALSE(game.title.empty());
        REQUIRE_FALSE(game.cheats.empty());
        systems.insert(game.system);
        for (const CheatDbEntry& entry : game.cheats) {
            CHECK_FALSE(entry.name.empty());
            CHECK_FALSE(entry.code.empty());
            CHECK(CheatProblem(Cheat{entry.name, entry.code, false}).empty());
        }
    }
    CHECK(systems.size() >= 12);
}

TEST_CASE("offline cheats database merges user json and cht files", "[player][cheat_db]") {
    const fs::path assets_dir = PathFromUtf8(DEN_ASSETS_DIR);
    const fs::path data_dir = FreshDir("cheat_db_user");

    WriteText(data_dir / "cheats" / "db" / "custom.json", R"({
  "version": 1,
  "games": [
    {
      "system": "gba",
      "title": "Pokemon Emerald",
      "cheats": [
        { "name": "Custom Debug", "code": "11223344 55667788", "note": "User extension" }
      ]
    },
    {
      "system": "gba",
      "title": "Advance Wars",
      "cheats": [
        { "name": "Max Funds", "code": "82027000 9999", "note": "9999G" }
      ]
    }
  ]
})");

    WriteText(data_dir / "cheats" / "db" / "snes" / "F-Zero.cht",
              "cheats = 1\ncheat0_desc = \"Infinite Boost\"\ncheat0_code = \"7E00AA:09\"\ncheat0_enable = false\n");

    const CheatDatabase db = LoadCheatDatabase(assets_dir, data_dir);

    const auto emerald = MatchCheatDbGames(db, "gba", "Pokemon Emerald");
    REQUIRE_FALSE(emerald.empty());
    bool found_custom = false;
    for (const CheatDbEntry& entry : emerald.front().cheats) {
        if (entry.name == "Custom Debug") {
            found_custom = true;
            CHECK(entry.code == "11223344 55667788");
            CHECK(entry.note == "User extension");
        }
    }
    CHECK(found_custom);

    const auto aw = MatchCheatDbGames(db, "gba", "Advance Wars");
    REQUIRE_FALSE(aw.empty());
    CHECK(aw.front().title == "Advance Wars");

    const auto fzero = MatchCheatDbGames(db, "snes", "F-Zero (USA)");
    REQUIRE_FALSE(fzero.empty());
    CHECK(fzero.front().title == "F-Zero");
    REQUIRE(fzero.front().cheats.size() == 1);
    CHECK(fzero.front().cheats.front().name == "Infinite Boost");
}

TEST_CASE("offline cheats database matches normalized titles and title IDs", "[player][cheat_db]") {
    CHECK(NormalizeCheatDbTitle("Pokemon - Emerald Version (USA, Europe)") == "pokemon emerald version");
    CHECK(NormalizeCheatDbTitle("The Legend of Zelda - Ocarina of Time (USA) (Rev 2) [!]") ==
          "the legend of zelda ocarina of time");

    const CheatDatabase db = LoadCheatDatabase(PathFromUtf8(DEN_ASSETS_DIR));

    const auto emerald = MatchCheatDbGames(db, "gba", "Pokemon - Emerald Version (USA, Europe)");
    REQUIRE_FALSE(emerald.empty());
    CHECK(emerald.front().title == "Pokemon Emerald");

    const auto oot = MatchCheatDbGames(db, "n64", "The Legend of Zelda - Ocarina of Time (USA)");
    REQUIRE_FALSE(oot.empty());
    CHECK(oot.front().title == "The Legend of Zelda: Ocarina of Time");

    // Switch and Switch 2 are compatible and title_id takes precedence.
    const auto botw = MatchCheatDbGames(db, "switch2", "Unrelated Display Name", "switch2:01007EF00011E000");
    REQUIRE_FALSE(botw.empty());
    CHECK(botw.front().title == "The Legend of Zelda: Breath of the Wild");

    const auto unrelated = MatchCheatDbGames(db, "nes", "Completely Unknown Homebrew Game");
    CHECK(unrelated.empty());
}

TEST_CASE("offline cheats database search and merge deduplication work", "[player][cheat_db]") {
    const CheatDatabase db = LoadCheatDatabase(PathFromUtf8(DEN_ASSETS_DIR));

    const auto all_games = SearchCheatDbGames(db, "", "");
    CHECK(all_games.size() == db.games.size());

    const auto gba_games = SearchCheatDbGames(db, "gba", "");
    REQUIRE_FALSE(gba_games.empty());
    for (const CheatDbGame& game : gba_games) {
        CHECK(game.system == "gba");
    }

    const auto zelda_n64 = SearchCheatDbGames(db, "n64", "ocarina");
    REQUIRE(zelda_n64.size() == 1);
    CHECK(zelda_n64.front().title == "The Legend of Zelda: Ocarina of Time");

    // Adding cheats from a DB game via MergeCheats skips codes already present (even with extra spaces).
    const auto emerald = MatchCheatDbGames(db, "gba", "Pokemon Emerald");
    REQUIRE_FALSE(emerald.empty());
    REQUIRE(emerald.front().cheats.size() >= 2);

    std::vector<Cheat> imported;
    for (const CheatDbEntry& entry : emerald.front().cheats) {
        imported.push_back(Cheat{entry.name, entry.code, true});
    }

    std::vector<Cheat> existing = {
        {imported.front().name, "  " + imported.front().code + "  ", false},
    };
    const int added = MergeCheats(existing, imported);
    CHECK(added == static_cast<int>(imported.size()) - 1);
    CHECK(existing.size() == imported.size());
    CHECK(MergeCheats(existing, imported) == 0);
}
