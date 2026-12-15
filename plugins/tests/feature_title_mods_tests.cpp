// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Per-title Switch 2 / Switch mod management (den.mods): archive inspection, path-traversal
// rejection, selective bundle install, enable/disable, "Change mods" re-selection, and uninstall.

#include <algorithm>
#include <catch2/catch_test_macros.hpp>

#include "den/base/json.h"
#include "den/base/zip.h"
#include "den/plugins/title_mods.h"
#include "feature/mods.h"
#include "feature/runner.h"
#include "feature_test_util.h"

using namespace den;
using namespace den::plugins;
using namespace den::plugins::feature;
using namespace den::plugins::testing;

namespace {

using ScriptRunner = den::plugins::feature::Runner;

std::string Slurp(const fs::path& file) {
    return ReadTextFile(file).value_or("<missing>");
}

std::vector<Ask> AnswerAll(ScriptRunner& runner, bool yes) {
    std::vector<Ask> asked;
    for (int i = 0; i < 4; ++i) {
        runner.Settle();
        for (Ask& ask : runner.TakeAsks()) {
            if (ask.kind == AskKind::Confirm) {
                runner.Answer(ask.id, yes, {});
                asked.push_back(ask);
            }
        }
    }
    runner.Settle();
    return asked;
}

bool Logged(const ScriptRunner& runner, const std::string& line) {
    const auto log = runner.Log();
    return std::find(log.begin(), log.end(), line) != log.end();
}

const char* const LUA_SCRIPT = R"(
    local plugin = { actions = {} }
    local TID = "switch2:0400486024dec000"

    function plugin.open()
      local ok, why = den.mods.install_archive{
        system = "switch2", title_id = TID, mod_id = "gb-100", name = "Pack",
        archive_path = "downloads/pack.zip", selected_submods = { "60fps" },
      }
      den.log("open install " .. tostring(ok) .. " " .. tostring(why))
      local ok2, why2 = den.mods.set_enabled{ system = "switch2", title_id = TID, mod_id = "gb-100", enabled = false }
      den.log("open enable " .. tostring(ok2) .. " " .. tostring(why2))
    end

    function plugin.actions.inspect(path)
      local info, why = den.mods.inspect_archive(path)
      if not info then return den.log("inspect err " .. tostring(why)) end
      local ids = {}
      for i, s in ipairs(info.submods) do ids[i] = s.id end
      den.log("inspect " .. info.format .. " " .. info.detected_title_id .. " " .. table.concat(ids, ","))
    end

    function plugin.actions.install(sub)
      local res, why = den.mods.install_archive{
        system = "switch2", title_id = TID, mod_id = "gb-100", name = "OoT Pack", version = "1.2",
        source = "https://gamebanana.com/mods/100", archive_path = "downloads/pack.zip",
        selected_submods = { sub },
      }
      if not res then return den.log("install err " .. tostring(why)) end
      den.log("install ok " .. res.title_id .. " " .. res.files_extracted .. " " .. table.concat(res.selected_submods, ","))
    end

    function plugin.actions.list()
      local items, why = den.mods.list_installed("switch2", TID)
      if not items then return den.log("list err " .. tostring(why)) end
      if #items == 0 then return den.log("list empty") end
      local m = items[1]
      den.log("list " .. #items .. " " .. m.mod_id .. " " .. tostring(m.enabled) .. " " ..
              tostring(m.can_change_mods) .. " " .. table.concat(m.selected_submods, ","))
    end

    function plugin.actions.toggle(on)
      local ok, why = den.mods.set_enabled{ system = "switch2", title_id = TID, mod_id = "gb-100", enabled = on }
      den.log("toggle " .. tostring(ok) .. " " .. tostring(why))
    end

    function plugin.actions.change(sub)
      local res, why = den.mods.update_selection{
        system = "switch2", title_id = TID, mod_id = "gb-100", selected_submods = { sub },
      }
      if not res then return den.log("change err " .. tostring(why)) end
      den.log("change ok " .. res.files_extracted .. " " .. tostring(res.enabled) .. " " ..
              table.concat(res.selected_submods, ","))
    end

    function plugin.actions.uninstall()
      local ok, why = den.mods.uninstall{ system = "switch2", title_id = TID, mod_id = "gb-100" }
      den.log("uninstall " .. tostring(ok) .. " " .. tostring(why))
    end

    return plugin
)";

} // namespace

TEST_CASE("title mod archive inspection detects Atmosphere wrappers, multi-variant bundles, and rejects traversal") {
    ScratchDir scratch;

    // 1. Atmosphere wrapper archive with title ID detection and mixed case folder names.
    scratch.Write("atmo.zip", StoredZipOf({
        {"atmosphere/contents/0400486024dec000/RomFS/ui/hud.bin", "HUD"},
        {"atmosphere/contents/0400486024dec000/ExeFS/1234ABCD.ips", "IPS"},
        {"__MACOSX/._junk", "JUNK"},
    }));
    const auto atmo = mods::InspectModArchive(scratch.dir / "atmo.zip");
    REQUIRE(atmo.ok());
    CHECK(atmo.value().format == "zip");
    CHECK(atmo.value().detected_title_id == "0400486024DEC000");
    REQUIRE(atmo.value().submods.size() == 1);
    CHECK(atmo.value().submods[0].id == "default");
    CHECK(atmo.value().submods[0].has_romfs);
    CHECK(atmo.value().submods[0].has_exefs);
    CHECK(atmo.value().submods[0].file_count == 2);

    // 2. Multi-variant bundle inside a shared pack wrapper folder.
    scratch.Write("bundle.zip", StoredZipOf({
        {"OoT_Pack/60fps/exefs/ABCD1234.ips", "FPS60"},
        {"OoT_Pack/60fps/romfs/cfg.ini", "CFG60"},
        {"OoT_Pack/Xbox_Buttons/romfs/ui/buttons.bflyt", "XBOX"},
        {"OoT_Pack/Skip_Intro/patches/skip.pchtxt", "SKIP"},
    }));
    const auto bundle = mods::InspectModArchive(scratch.dir / "bundle.zip");
    REQUIRE(bundle.ok());
    REQUIRE(bundle.value().submods.size() == 3);
    CHECK(bundle.value().submods[0].id == "60fps");
    CHECK(bundle.value().submods[1].id == "Skip_Intro");
    CHECK(bundle.value().submods[2].id == "Xbox_Buttons");
    CHECK(bundle.value().submods[2].name == "Xbox Buttons");

    // 3. Path-traversal and absolute paths must be rejected outright.
    for (const std::string& evil : {"../escape.txt", "romfs/../../escape.bin", "/etc/passwd", "C:/Windows/evil.dll"}) {
        scratch.Write("evil.zip", StoredZipOf({
            {"romfs/ok.bin", "OK"},
            {evil, "EVIL"},
        }));
        INFO(evil);
        const auto bad = mods::InspectModArchive(scratch.dir / "evil.zip");
        CHECK_FALSE(bad.ok());
    }

    // 4. RAR archive gets a clear unsupported message.
    scratch.Write("mod.rar", std::string("Rar!\x1a\x07\x00" "payload", 14));
    const auto rar = mods::InspectModArchive(scratch.dir / "mod.rar");
    CHECK_FALSE(rar.ok());
    CHECK(rar.error().find("RAR") != std::string::npos);

    // 5. Archive with no Switch mod files is rejected.
    scratch.Write("readme_only.zip", StoredZipOf({{"README.txt", "just text"}}));
    CHECK_FALSE(mods::InspectModArchive(scratch.dir / "readme_only.zip").ok());

    // 6. Atmosphere exefs_patches/<variant>/<build_id>.ips flattens into patches/<build_id>.ips
    // so emuden-switch2's non-recursive patch loader finds it, and cheats/*.txt is preserved.
    scratch.Write("exefs_patches.zip", StoredZipOf({
        {"sdmc/atmosphere/exefs_patches/60fps/1234ABCD.ips", "IPS60"},
        {"sdmc/atmosphere/exefs_patches/NoBloom/5678EF01.pchtxt", "NOBLOOM"},
        {"sdmc/atmosphere/contents/0400486024DEC000/cheats/1234ABCD.txt", "[Inf Health]\n04000000 00001234 00000064\n"},
    }));
    const auto exefs_p = mods::InspectModArchive(scratch.dir / "exefs_patches.zip");
    INFO(exefs_p.error());
    REQUIRE(exefs_p.ok());
    CHECK(exefs_p.value().detected_title_id == "0400486024DEC000");
    bool saw_60fps = false, saw_nobloom = false, saw_cheats = false;
    for (const auto& sub : exefs_p.value().submods) {
        if (sub.id == "60fps") {
            saw_60fps = true;
            REQUIRE(sub.entries.size() == 1);
            CHECK(sub.entries[0].dest_path == "patches/1234ABCD.ips");
        } else if (sub.id == "NoBloom") {
            saw_nobloom = true;
            REQUIRE(sub.entries.size() == 1);
            CHECK(sub.entries[0].dest_path == "patches/5678EF01.pchtxt");
        } else if (sub.id == "default") {
            saw_cheats = true;
            REQUIRE(sub.entries.size() == 1);
            CHECK(sub.entries[0].dest_path == "cheats/1234ABCD.txt");
        }
    }
    CHECK(saw_60fps);
    CHECK(saw_nobloom);
    CHECK(saw_cheats);
}

TEST_CASE("TitleModStore handles selective bundle install, enable/disable, Change mods, and uninstall") {
    ScratchDir scratch;
    scratch.Write("pack.zip", StoredZipOf({
        {"Pack/60fps/exefs/main.ips", "IPS60"},
        {"Pack/60fps/romfs/perf.ini", "PERF60"},
        {"Pack/Xbox_HUD/romfs/ui/buttons.bin", "XBOX"},
        {"Pack/No_Fog/patches/nofog.pchtxt", "NOFOG"},
    }));

    mods::TitleModStore store(scratch.dir / "mods");
    mods::TitleModInstallOrder order;
    order.system = "switch2";
    order.title_id = "switch2:0400486024dec000";
    order.mod_id = "gb-512345";
    order.name = "OoT Ultimate Pack";
    order.version = "2.0";
    order.source = "https://gamebanana.com/mods/512345";
    order.archive_path = scratch.dir / "pack.zip";
    order.selected_submods = {"60fps", "Xbox_HUD"};
    order.time = 1794528000;

    const auto installed = store.InstallArchive(order);
    INFO(installed.error());
    REQUIRE(installed.ok());
    CHECK(installed.value().title_id == "0400486024DEC000");
    CHECK(installed.value().files_extracted == 3);
    CHECK(installed.value().selected_submods == std::vector<std::string>{"60fps", "Xbox_HUD"});
    CHECK(installed.value().available_submods == std::vector<std::string>{"60fps", "No_Fog", "Xbox_HUD"});

    const fs::path title_dir = scratch.dir / "mods" / "switch2" / "0400486024DEC000";
    const fs::path mod_dir = title_dir / "gb-512345";
    CHECK(Slurp(mod_dir / "exefs" / "main.ips") == "IPS60");
    CHECK(Slurp(mod_dir / "romfs" / "perf.ini") == "PERF60");
    CHECK(Slurp(mod_dir / "romfs" / "ui" / "buttons.bin") == "XBOX");
    CHECK_FALSE(fs::exists(mod_dir / "patches" / "nofog.pchtxt"));
    CHECK(fs::is_regular_file(title_dir / ".archives" / "gb-512345.zip"));
    CHECK_FALSE(fs::exists(mod_dir / ".disabled"));

    // Verify enabled.json matches coordinated schema with emuden-switch2.
    const auto enabled_json = ParseJson(Slurp(title_dir / "enabled.json"));
    REQUIRE(enabled_json);
    CHECK(enabled_json->String("title_id") == "0400486024DEC000");
    REQUIRE(enabled_json->Find("enabled") != nullptr);
    REQUIRE(enabled_json->Find("enabled")->items.size() == 1);
    CHECK(enabled_json->Find("enabled")->items[0].string == "gb-512345");

    // Disable mod -> enabled list becomes empty and .disabled marker appears.
    REQUIRE(store.SetEnabled("switch2", "0400486024DEC000", "gb-512345", false).ok);
    CHECK(fs::is_regular_file(mod_dir / ".disabled"));
    const auto after_disable = ParseJson(Slurp(title_dir / "enabled.json"));
    REQUIRE(after_disable);
    CHECK(after_disable->Find("enabled")->items.empty());
    CHECK_FALSE(after_disable->Find("mods")->Find("gb-512345")->Find("enabled")->boolean);

    // "Change mods" while disabled: switches to ONLY No_Fog, preserves disabled state!
    const auto changed = store.UpdateSelection("switch2", "0400486024DEC000", "gb-512345", {"No_Fog"});
    INFO(changed.error());
    REQUIRE(changed.ok());
    CHECK_FALSE(changed.value().enabled);
    CHECK(changed.value().files_extracted == 1);
    CHECK(changed.value().selected_submods == std::vector<std::string>{"No_Fog"});
    CHECK(Slurp(mod_dir / "patches" / "nofog.pchtxt") == "NOFOG");
    CHECK_FALSE(fs::exists(mod_dir / "exefs" / "main.ips"));
    CHECK_FALSE(fs::exists(mod_dir / "romfs" / "ui" / "buttons.bin"));
    CHECK(fs::is_regular_file(mod_dir / ".disabled"));

    // Re-enable mod.
    REQUIRE(store.SetEnabled("switch2", "0400486024DEC000", "gb-512345", true).ok);
    CHECK_FALSE(fs::exists(mod_dir / ".disabled"));
    const auto listed = store.ListInstalled("switch2", "0400486024DEC000");
    REQUIRE(listed.ok());
    REQUIRE(listed.value().size() == 1);
    CHECK(listed.value()[0].enabled);
    CHECK(listed.value()[0].can_change_mods);
    CHECK(listed.value()[0].selected_submods == std::vector<std::string>{"No_Fog"});

    // Uninstall removes extracted files, cached archive, and clears enabled.json.
    REQUIRE(store.Uninstall("switch2", "0400486024DEC000", "gb-512345").ok);
    CHECK_FALSE(fs::exists(mod_dir));
    CHECK_FALSE(fs::exists(title_dir / ".archives" / "gb-512345.zip"));
    CHECK_FALSE(fs::exists(title_dir / "enabled.json"));
    const auto after_uninstall = store.ListInstalled("switch2", "0400486024DEC000");
    REQUIRE(after_uninstall.ok());
    CHECK(after_uninstall.value().empty());
}

TEST_CASE("den.mods title mod Lua API enforces permissions, user confirmation, and full lifecycle") {
    ScratchDir scratch;
    scratch.Write("package/main.lua", LUA_SCRIPT);
    scratch.Write("data/downloads/pack.zip", StoredZipOf({
        {"60fps/atmosphere/contents/0400486024DEC000/exefs/main.ips", "IPS60"},
        {"HUD/atmosphere/contents/0400486024DEC000/romfs/ui/hud.bin", "HUD"},
    }));
    scratch.Write("data/downloads/bad.zip", StoredZipOf({
        {"romfs/ok.bin", "OK"},
        {"../escape.bin", "NO"},
    }));

    RunnerConfig config;
    config.manifest = ParseFeatureManifest(
                          R"({"id":"emuden.switch2.mods","name":"Switch 2 Mod Browser","version":"1.0.0",
              "kind":"feature","api":1,"needs":["kind.feature","feature.lua.1","feature.mods.1"],
              "feature":{"entry":"main.lua","permissions":["game.files","library.read"],
              "systems":["switch2","switch"]}})")
                          .take();
    config.package_dir = scratch.dir / "package";
    config.data_dir = scratch.dir / "data";
    config.mods_dir = scratch.dir / "mods" / "emuden.switch2.mods";
    config.title_mods_dir = scratch.dir / "mods";
    config.app_version = "1.2.3";
    config.platform = "windows";
    config.now = [] { return std::int64_t{1794528000}; };

    ScriptRunner runner(std::move(config));
    runner.Settle();

    // open() is not user-triggered: changing calls must be refused.
    runner.Call({"open"}, {});
    CHECK(AnswerAll(runner, true).empty());
    CHECK(Logged(runner, "open install nil games are changed only when the user asks for it"));
    CHECK(Logged(runner, "open enable nil games are changed only when the user asks for it"));

    // Inspect good archive and reject path-traversal archive.
    runner.Call({"actions", "inspect"}, {JsonString("downloads/pack.zip")});
    runner.Call({"actions", "inspect"}, {JsonString("downloads/bad.zip")});
    runner.Settle();
    CHECK(Logged(runner, "inspect zip 0400486024DEC000 60fps,HUD"));
    CHECK(Logged(runner, "inspect err archive contains an unsafe path: ../escape.bin"));

    // Declining confirmation cancels install cleanly.
    runner.Call({"actions", "install"}, {JsonString("60fps")});
    const auto declined = AnswerAll(runner, false);
    REQUIRE(declined.size() == 1);
    CHECK(declined[0].title == "Install OoT Pack?");
    CHECK(Logged(runner, "install err cancelled"));

    // Accepting confirmation installs selected sub-mod.
    runner.Call({"actions", "install"}, {JsonString("60fps")});
    REQUIRE(AnswerAll(runner, true).size() == 1);
    CHECK(Logged(runner, "install ok 0400486024DEC000 1 60fps"));

    runner.Call({"actions", "list"}, {});
    runner.Settle();
    CHECK(Logged(runner, "list 1 gb-100 true true 60fps"));

    // Toggle off & "Change mods" to HUD.
    runner.Call({"actions", "toggle"}, {JsonBool(false)});
    runner.Settle();
    runner.Call({"actions", "change"}, {JsonString("HUD")});
    runner.Settle();
    runner.Call({"actions", "list"}, {});
    runner.Settle();
    CHECK(Logged(runner, "toggle true nil"));
    CHECK(Logged(runner, "change ok 1 false HUD"));
    CHECK(Logged(runner, "list 1 gb-100 false true HUD"));

    // Uninstall after confirmation.
    runner.Call({"actions", "uninstall"}, {});
    REQUIRE(AnswerAll(runner, true).size() == 1);
    CHECK(Logged(runner, "uninstall true nil"));
    runner.Call({"actions", "list"}, {});
    runner.Settle();
    CHECK(Logged(runner, "list empty"));
}

TEST_CASE("StageActiveSwitch2ModsZip stages only enabled mods with switch2/<TID>/ prefix and cleans stale zips") {
    ScratchDir scratch;
    const fs::path data_dir = scratch.dir / "data";
    const fs::path cache_dir = scratch.dir / "cache";
    const std::string tid = "0400486024DEC000";

    CHECK(ExtractTitleIdHex("switch2:0400486024dec000") == tid);
    CHECK(ExtractTitleIdHex("Game [0400486024dec000] (USA)") == tid);
    CHECK(ExtractTitleIdHex("not-a-title-id").empty());

    // No mods installed -> returns empty path and removes any stale staged zip.
    scratch.Write("cache/active_mods_0400486024DEC000.zip", "stale");
    const auto empty_res = StageActiveSwitch2ModsZip(data_dir, cache_dir, "switch2:" + tid);
    REQUIRE(empty_res.ok());
    CHECK(empty_res.value().empty());
    CHECK_FALSE(fs::exists(cache_dir / "active_mods_0400486024DEC000.zip"));
    CHECK(ActiveTitleModCount(data_dir, "switch2", tid) == 0);

    // Install two mods, disable the second one.
    scratch.Write("mod_a.zip", StoredZipOf({
        {"romfs/Banc/field.byml", "FIELD_A"},
        {"patches/1234.ips", "IPS_A"},
    }));
    scratch.Write("mod_b.zip", StoredZipOf({
        {"romfs/ui/hud.bin", "HUD_B"},
    }));

    mods::TitleModStore store(data_dir / "mods");
    mods::TitleModInstallOrder order_a;
    order_a.system = "switch2";
    order_a.title_id = tid;
    order_a.mod_id = "gb-101";
    order_a.name = "Mod A";
    order_a.archive_path = scratch.dir / "mod_a.zip";
    REQUIRE(store.InstallArchive(order_a).ok());

    mods::TitleModInstallOrder order_b;
    order_b.system = "switch2";
    order_b.title_id = tid;
    order_b.mod_id = "gb-202";
    order_b.name = "Mod B";
    order_b.archive_path = scratch.dir / "mod_b.zip";
    REQUIRE(store.InstallArchive(order_b).ok());
    REQUIRE(store.SetEnabled("switch2", tid, "gb-202", false).ok);

    CHECK(ActiveTitleModCount(data_dir, "switch2", tid) == 1);

    const auto staged = StageActiveSwitch2ModsZip(data_dir, cache_dir, "switch2:0400486024dec000");
    INFO(staged.error());
    REQUIRE(staged.ok());
    REQUIRE_FALSE(staged.value().empty());
    CHECK(staged.value() == cache_dir / "active_mods_0400486024DEC000.zip");
    CHECK(fs::is_regular_file(staged.value()));

    const auto entries = ListZip(staged.value());
    REQUIRE(entries.has_value());
    std::map<std::string, ZipEntry> by_name;
    for (const ZipEntry& entry : *entries) {
        by_name[entry.name] = entry;
    }
    CHECK(by_name.contains("switch2/0400486024DEC000/enabled.json"));
    CHECK(by_name.contains("switch2/0400486024DEC000/gb-101/romfs/Banc/field.byml"));
    CHECK(by_name.contains("switch2/0400486024DEC000/gb-101/patches/1234.ips"));
    // Disabled mod and cached .archives must NOT be staged.
    CHECK_FALSE(by_name.contains("switch2/0400486024DEC000/gb-202/romfs/ui/hud.bin"));
    for (const auto& [name, unused] : by_name) {
        CHECK(name.find(".archives") == std::string::npos);
        CHECK(name.find(".disabled") == std::string::npos);
    }

    // Extract & verify CRC/content of staged files.
    const fs::path out_dir = scratch.dir / "extracted";
    fs::create_directories(out_dir);
    REQUIRE(ExtractZipEntry(staged.value(), by_name["switch2/0400486024DEC000/gb-101/romfs/Banc/field.byml"],
                            out_dir / "field.byml")
                .ok);
    CHECK(Slurp(out_dir / "field.byml") == "FIELD_A");

    REQUIRE(ExtractZipEntry(staged.value(), by_name["switch2/0400486024DEC000/enabled.json"],
                            out_dir / "enabled.json")
                .ok);
    const auto staged_json = ParseJson(Slurp(out_dir / "enabled.json"));
    REQUIRE(staged_json);
    REQUIRE(staged_json->Find("enabled") != nullptr);
    REQUIRE(staged_json->Find("enabled")->items.size() == 1);
    CHECK(staged_json->Find("enabled")->items[0].string == "gb-101");

    // Disabling the last enabled mod removes the staged zip and returns empty path.
    REQUIRE(store.SetEnabled("switch2", tid, "gb-101", false).ok);
    const auto cleared = StageActiveSwitch2ModsZip(data_dir, cache_dir, tid);
    REQUIRE(cleared.ok());
    CHECK(cleared.value().empty());
    CHECK_FALSE(fs::exists(cache_dir / "active_mods_0400486024DEC000.zip"));
}

TEST_CASE("ParseAtmosphereCheats and ScanModCheats parse Switch/Switch 2 Atmosphere cheat files") {
    const std::string txt =
        "\xEF\xBB\xBF# Comment line\n"
        "{Master Code}\n"
        "04000000 00112233 d503201f\n"
        "\n"
        "[Infinite Hearts]\n"
        "04000000 01234567 00000140\n"
        "04000000 0123456b 00000140\n"
        "\n"
        "[Moon Jump]\n"
        "80000002\n"
        "04000000 02345678 40800000\n"
        "20000000\n";

    const auto parsed = ParseAtmosphereCheats(txt);
    INFO(parsed.error());
    REQUIRE(parsed.ok());
    REQUIRE(parsed.value().size() == 3);
    CHECK(parsed.value()[0].name == "Master Code");
    CHECK(parsed.value()[0].code == "04000000 00112233 D503201F");
    CHECK(parsed.value()[0].enabled);
    CHECK(parsed.value()[1].name == "Infinite Hearts");
    CHECK(parsed.value()[1].code == "04000000 01234567 00000140+04000000 0123456B 00000140");
    CHECK_FALSE(parsed.value()[1].enabled);
    CHECK(parsed.value()[2].name == "Moon Jump");
    CHECK(parsed.value()[2].code == "80000002+04000000 02345678 40800000+20000000");

    CHECK_FALSE(ParseAtmosphereCheats("just plain text without brackets").ok());

    ScratchDir scratch;
    scratch.Write("data/mods/switch2/0400486024DEC000/gb-700/cheats/1234ABCD.txt", txt);
    const auto scanned = ScanModCheats(scratch.dir / "data", "switch2", "switch2:0400486024dec000");
    REQUIRE(scanned.size() == 3);
    CHECK(scanned[1].name == "Infinite Hearts");
}
