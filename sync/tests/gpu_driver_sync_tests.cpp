// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <filesystem>

#include <catch2/catch_test_macros.hpp>

#include "den/base/json.h"
#include "den/library/library.h"
#include "den/store/settings.h"
#include "den/sync/names.h"
#include "den/sync/plan.h"
#include "den/system/gpu_drivers.h"
#include "den/system/settings.h"

using namespace den;
using namespace den::sync;
using system::GPU_DRIVER_KEY;
using system::Scope;
namespace fs = std::filesystem;

namespace {

fs::path FreshDir() {
    const auto dir = fs::temp_directory_path() / "emuden-gpu-driver-sync-test";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    return dir;
}

const LocalItem* FindItem(const std::vector<LocalItem>& items, std::string_view path) {
    for (const LocalItem& item : items) {
        if (item.path == path) {
            return &item;
        }
    }
    return nullptr;
}

} // namespace

TEST_CASE("gpu.driver is device-only at global, console, and game scopes") {
    CHECK(IsDeviceOnlySetting("gpu.driver"));

    const fs::path root = FreshDir();
    store::Settings global(root / "settings.json");
    system::SettingsStore layers(&global, root / "settings-overrides.json");
    auto files = CreateSettingsFiles(&global, &layers, root / "settings.json", {});

    library::Entry game_entry;
    game_entry.id = "g1";
    game_entry.system = "switch2";
    game_entry.name = "Zelda";
    game_entry.path = (root / "Zelda.nup").string();
    const GameIndex index({game_entry}, {});

    const Scope console = Scope::Console("switch2");
    const Scope game = Scope::Game("switch2", "g1");

    global.SetNumber("audio.volume", 65);
    layers.Set(GPU_DRIVER_KEY, std::string("turnip-local"));
    layers.Set(GPU_DRIVER_KEY, std::string("turnip-console"), console);
    layers.Set(GPU_DRIVER_KEY, std::string("turnip-game"), game);
    layers.SetJson("graphics.upscale", JsonNumber(2), console);
    layers.SetJson("graphics.vsync", JsonBool(true), game);

    const std::vector<LocalItem> exported = files->Export(index);
    const LocalItem* exp_global = FindItem(exported, "config/settings.json");
    REQUIRE(exp_global);
    CHECK(exp_global->text.find("gpu.driver") == std::string::npos);

    const LocalItem* exp_console = FindItem(exported, "config/settings-overrides.json");
    REQUIRE(exp_console);
    CHECK(exp_console->text.find("gpu.driver") == std::string::npos);

    const LocalItem* exp_game = FindItem(exported, "config/games/switch2/Zelda.json");
    REQUIRE(exp_game);
    CHECK(exp_game->text.find("gpu.driver") == std::string::npos);

    REQUIRE(files->Import("config/settings.json",
                          R"({"audio.volume":80,"gpu.driver":"remote-bad"})", index)
                .ok);
    REQUIRE(files->Import("config/settings-overrides.json",
                          R"({"consoles":{"switch2":{"graphics.upscale":3,"gpu.driver":"remote-bad"}}})",
                          index)
                .ok);
    REQUIRE(files->Import("config/games/switch2/Zelda.json",
                          R"({"graphics.vsync":false,"gpu.driver":"remote-bad"})", index)
                .ok);

    CHECK(layers.Get(GPU_DRIVER_KEY) == "turnip-local");
    CHECK(layers.Get(GPU_DRIVER_KEY, console) == "turnip-console");
    CHECK(layers.Get(GPU_DRIVER_KEY, game) == "turnip-game");
    CHECK(global.GetNumber("audio.volume") == 80);
}
