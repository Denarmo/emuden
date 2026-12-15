// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "library_online.h"

using namespace den::app;

TEST_CASE("OnlineEntryId and IsOnlineEntryId round-trip") {
    const std::string id = OnlineEntryId("switch2", "Mario Tennis Fever");
    CHECK(id == "online:switch2/Mario Tennis Fever");
    CHECK(IsOnlineEntryId(id));
    CHECK_FALSE(IsOnlineEntryId("switch2:0400D4201C6EA000"));
    CHECK_FALSE(IsOnlineEntryId(""));
}

TEST_CASE("OnlineGamesSyncEnabled requires an active provider with games category") {
    CHECK(OnlineGamesSyncEnabled("emuden.sync.gdrive", {"saves", "games"}));
    CHECK_FALSE(OnlineGamesSyncEnabled("", {"saves", "games"}));
    CHECK_FALSE(OnlineGamesSyncEnabled("emuden.sync.gdrive", {"saves", "states", "config"}));
}

TEST_CASE("FilterMissingOnlineGames removes local matches and duplicates while keeping cloud-only titles") {
    const std::vector<LocalGameIdentity> locals = {
        {"gba", "Pokemon Emerald", "Pokemon - Emerald Version (U)", "Pokemon - Emerald Version (U)"},
        {"nds", "HeartGold", "", "4780 - Pokemon HeartGold (U)(Xenophobia)"},
    };
    const std::vector<OnlineGameSummary> remotes = {
        {"gba", "Pokemon - Emerald Version (U)", 16'777'216, false},
        {"nds", "4780 - Pokemon HeartGold (U)(Xenophobia)", 134'217'728, false},
        {"switch2", "Donkey Kong Bananza", 9'288'386'019ULL, true},
        {"switch2", "Mario Tennis Fever", 15'816'259'058ULL, false},
        {"SWITCH2", "mario tennis fever", 15'816'259'058ULL, false},
        {"gba", "Golden Sun", 8'388'608, false},
    };

    const std::vector<OnlineGameSummary> out = FilterMissingOnlineGames(locals, remotes);
    REQUIRE(out.size() == 2);
    CHECK(out[0].system == "switch2");
    CHECK(out[0].name == "Mario Tennis Fever");
    CHECK(out[0].size == 15'816'259'058ULL);
    CHECK(out[1].system == "gba");
    CHECK(out[1].name == "Golden Sun");
}

TEST_CASE("ParseOnlineEntryId, FindMatchingRemoteGameIndex, and CanDeleteLocalGame") {
    std::string sys;
    std::string raw;
    CHECK(ParseOnlineEntryId("online:switch2/Mario Tennis Fever", sys, raw));
    CHECK(sys == "switch2");
    CHECK(raw == "Mario Tennis Fever");
    CHECK_FALSE(ParseOnlineEntryId("online:", sys, raw));
    CHECK_FALSE(ParseOnlineEntryId("online:switch2/", sys, raw));
    CHECK_FALSE(ParseOnlineEntryId("switch2:0100", sys, raw));

    const std::vector<OnlineGameSummary> remotes = {
        {"switch2", "Mario Tennis Fever", 100, true},
        {"gba", "Golden Sun", 200, false},
    };
    const auto hit = FindMatchingRemoteGameIndex(
        {"SWITCH2", "Mario Tennis Fever", "Mario Tennis Fever", "Mario Tennis Fever"}, remotes);
    REQUIRE(hit.has_value());
    CHECK(*hit == 0);
    CHECK_FALSE(FindMatchingRemoteGameIndex({"gba", "Minish Cap", "", ""}, remotes).has_value());

    CHECK(CanDeleteLocalGame("gba", "C:/games/Golden Sun.gba"));
    CHECK(CanDeleteLocalGame("switch2", "/storage/emulated/0/Games/Fever.nup"));
    CHECK_FALSE(CanDeleteLocalGame("gba", ""));
    CHECK_FALSE(CanDeleteLocalGame("steam", "C:/steam/app.steam"));
    CHECK_FALSE(CanDeleteLocalGame("pcstream", "desktop"));
}
