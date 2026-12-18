// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <filesystem>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "den/store/settings.h"

using den::store::Settings;

TEST_CASE("settings survive a reload") {
    const auto file = std::filesystem::temp_directory_path() / "emuden-store-test" / "settings.json";
    std::filesystem::remove_all(file.parent_path());
    {
        Settings settings(file);
        CHECK(settings.GetString("ui.theme", "Light") == "Light");
        settings.SetString("ui.theme", "Dark");
        settings.SetBool("window.fullscreen", true);
        settings.SetNumber("audio.volume", 0.5);
        settings.SetList("library.folders", {"D:/ROMS/GB", "D:/ROMS/GBA"});
        CHECK(settings.LastWriteOk());
    }
    Settings again(file);
    CHECK(again.GetString("ui.theme") == "Dark");
    CHECK(again.GetBool("window.fullscreen"));
    CHECK(again.GetNumber("audio.volume") == 0.5);
    CHECK(again.GetList("library.folders").size() == 2);
    again.Remove("ui.theme");
    CHECK_FALSE(again.Has("ui.theme"));
    std::filesystem::remove_all(file.parent_path());
}

TEST_CASE("defaults, Stored, SetValues, BatchGuard and concurrent writes") {
    const auto file = std::filesystem::temp_directory_path() / "emuden-store-test-ext" / "settings.json";
    std::filesystem::remove_all(file.parent_path());
    {
        Settings settings(file);
        settings.SetDefaults({{"ui.theme", den::JsonString("DefaultTheme")},
                              {"audio.mute", den::JsonBool(true)}});
        CHECK(settings.Has("ui.theme"));
        CHECK_FALSE(settings.Stored("ui.theme"));
        CHECK(settings.GetString("ui.theme") == "DefaultTheme");
        settings.SetString("ui.theme", "Custom");
        CHECK(settings.Stored("ui.theme"));
        CHECK(settings.GetString("ui.theme") == "Custom");
        settings.Remove("ui.theme");
        CHECK_FALSE(settings.Stored("ui.theme"));
        CHECK(settings.GetString("ui.theme") == "DefaultTheme");

        settings.SetValues({{"batch.a", den::JsonNumber(1)}, {"batch.b", den::JsonString("ok")}});
        const auto stored = settings.StoredValues();
        CHECK(stored.Find("batch.a") != nullptr);
        CHECK(stored.Find("batch.b") != nullptr);
        CHECK(stored.Find("audio.mute") == nullptr);

        {
            Settings::BatchGuard guard(settings);
            settings.SetNumber("g.1", 10);
            settings.SetNumber("g.2", 20);
        }
        CHECK(settings.GetNumber("g.1") == 10);
        CHECK(settings.GetNumber("g.2") == 20);

        std::vector<std::thread> threads;
        for (int t = 0; t < 4; ++t) {
            threads.emplace_back([&settings, t] {
                for (int i = 0; i < 10; ++i) {
                    settings.SetNumber("t." + std::to_string(t) + "." + std::to_string(i), i);
                }
            });
        }
        for (auto& th : threads) {
            th.join();
        }
        CHECK(settings.LastWriteOk());
    }
    Settings reloaded(file);
    CHECK(reloaded.GetNumber("t.3.9") == 9);
    std::filesystem::remove_all(file.parent_path());
}
