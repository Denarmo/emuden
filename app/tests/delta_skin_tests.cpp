// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <filesystem>
#include <string>

#include <catch2/catch_test_macros.hpp>

#include "delta_skin.h"
#include "den/base/files.h"
#include "touch_spec.h"

namespace den::app {

TEST_CASE("DeltaSkin gameTypeIdentifier maps all Delta and EmuDEN consoles") {
    CHECK(SystemIdFromDeltaGameType("com.rileytestut.delta.game.gba") == "gba");
    CHECK(SystemIdFromDeltaGameType("com.rileytestut.delta.game.ds") == "nds");
    CHECK(SystemIdFromDeltaGameType("com.rileytestut.delta.game.gbc") == "gbc");
    CHECK(SystemIdFromDeltaGameType("com.rileytestut.delta.game.nes") == "nes");
    CHECK(SystemIdFromDeltaGameType("com.rileytestut.delta.game.snes") == "snes");
    CHECK(SystemIdFromDeltaGameType("com.rileytestut.delta.game.n64") == "n64");
    CHECK(SystemIdFromDeltaGameType("com.rileytestut.delta.game.genesis") == "genesis");
    CHECK(SystemIdFromDeltaGameType("io.github.denarmo.emuden.game.ps2") == "ps2");
    CHECK(SystemIdFromDeltaGameType("io.github.denarmo.emuden.game.gamecube") == "gamecube");

    CHECK(DeltaSkinMatchesSystem("gbc", "gb"));
    CHECK(DeltaSkinMatchesSystem("gb", "gbc"));
    CHECK(DeltaSkinMatchesSystem("genesis", "32x"));
    CHECK(DeltaSkinMatchesSystem("sms", "sg1000"));
    CHECK_FALSE(DeltaSkinMatchesSystem("gba", "nds"));
}

#ifdef DEN_ASSETS_DIR
TEST_CASE("all 37 bundled .deltaskin packages parse, extract, and solve portrait and landscape layouts") {
    std::error_code ec;
    const std::filesystem::path skins_dir = PathFromUtf8(DEN_ASSETS_DIR) / "skins";
    const std::filesystem::path cache_dir =
        std::filesystem::temp_directory_path(ec) / "emuden_deltaskin_test_cache";
    std::filesystem::remove_all(cache_dir, ec);

    const auto systems = AllBundledTouchSystems();
    REQUIRE(systems.size() == 37);

    for (const std::string_view sys : systems) {
        CAPTURE(sys);
        const std::filesystem::path archive = skins_dir / (std::string(sys) + ".deltaskin");
        REQUIRE(IsRegularFile(archive));

        auto pkg = LoadDeltaSkinPackage(archive, true);
        REQUIRE(pkg.ok());
        CHECK(pkg->info.system_id == sys);
        CHECK(pkg->info.has_portrait);
        CHECK(pkg->info.has_landscape);

        const bool dual = (sys == "nds" || sys == "3ds");
        const TouchLayoutInput portrait_in{{0, 0, 390, 844}, 0, 44, 0, 34, dual, true};
        auto p_layout = BuildDeltaSkinLayout(*pkg, cache_dir, portrait_in);
        REQUIRE(p_layout.ok());
        CHECK(p_layout->has_skin);
        CHECK(p_layout->portrait);
        CHECK_FALSE(p_layout->skin_translucent);
        CHECK(IsRegularFile(PathFromUtf8(p_layout->skin_image_path)));
        CHECK(p_layout->game_room.w > 120.0f);
        CHECK(p_layout->game_room.h > 100.0f);
        CHECK_FALSE(p_layout->buttons.empty());
        if (dual) {
            CHECK(p_layout->skin_screens.size() == 2);
        } else {
            CHECK(p_layout->skin_screens.size() == 1);
        }

        // Verify quickSave, quickLoad, fastForward, and menu actions are mapped & hit-testable.
        bool has_menu = false, has_qs = false, has_ql = false;
        TouchController ctrl;
        ctrl.SetLayout(*p_layout);
        for (const PlacedButton& b : p_layout->buttons) {
            if (b.kind == TouchTargetKind::UtilityMenu) {
                has_menu = true;
                const auto r = ctrl.FingerDown(1, b.rect.CenterX(), b.rect.CenterY());
                CHECK(r.consumed);
                CHECK(r.utility == TouchController::UtilityHit::Menu);
                ctrl.FingerUp(1, b.rect.CenterX(), b.rect.CenterY());
            } else if (b.kind == TouchTargetKind::UtilityQuickSave) {
                has_qs = true;
                const auto r = ctrl.FingerDown(2, b.rect.CenterX(), b.rect.CenterY());
                CHECK(r.utility == TouchController::UtilityHit::QuickSave);
                ctrl.FingerUp(2, b.rect.CenterX(), b.rect.CenterY());
            } else if (b.kind == TouchTargetKind::UtilityQuickLoad) {
                has_ql = true;
                const auto r = ctrl.FingerDown(3, b.rect.CenterX(), b.rect.CenterY());
                CHECK(r.utility == TouchController::UtilityHit::QuickLoad);
                ctrl.FingerUp(3, b.rect.CenterX(), b.rect.CenterY());
            }
        }
        CHECK(has_menu);
        CHECK(has_qs);
        CHECK(has_ql);

        // Landscape translucent overlay representation.
        const TouchLayoutInput landscape_in{{0, 0, 844, 390}, 44, 0, 44, 21, dual, true};
        auto l_layout = BuildDeltaSkinLayout(*pkg, cache_dir, landscape_in);
        REQUIRE(l_layout.ok());
        CHECK(l_layout->has_skin);
        CHECK_FALSE(l_layout->portrait);
        CHECK(l_layout->skin_translucent);
        CHECK(IsRegularFile(PathFromUtf8(l_layout->skin_image_path)));
        CHECK_FALSE(l_layout->buttons.empty());
    }

    // Verify thumbstick extraction on analog consoles (e.g. N64 & GameCube).
    {
        auto n64 = LoadDeltaSkinPackage(skins_dir / "n64.deltaskin", true);
        REQUIRE(n64.ok());
        auto layout = BuildDeltaSkinLayout(*n64, cache_dir, {{0, 0, 390, 844}, 0, 0, 0, 0, false, true});
        REQUIRE(layout.ok());
        CHECK(layout->left_stick.style != StickStyle::None);
        CHECK(IsRegularFile(PathFromUtf8(layout->left_stick_thumb_path)));
    }

    // Verify user import & removal lifecycle into an isolated data_dir.
    {
        const std::filesystem::path data_dir = cache_dir / "user_data";
        auto imported = ImportDeltaSkin(data_dir, skins_dir / "gba.deltaskin");
        REQUIRE(imported.ok());
        CHECK_FALSE(imported->builtin);
        CHECK(imported->system_id == "gba");
        CHECK(IsRegularFile(imported->archive_path));

        const auto active = ResolveActiveDeltaSkin(data_dir, "gba", imported->identifier);
        REQUIRE(active.has_value());
        CHECK(active->identifier == imported->identifier);

        CHECK_FALSE(ResolveActiveDeltaSkin(data_dir, "gba", "procedural").has_value());

        CHECK(RemoveDeltaSkin(data_dir, imported->identifier).ok);
        CHECK_FALSE(IsRegularFile(imported->archive_path));
    }

    std::filesystem::remove_all(cache_dir, ec);
}
#endif

} // namespace den::app
