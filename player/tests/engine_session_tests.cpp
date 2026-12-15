// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// The player session over an engine app, against an engine in the test's own process.

#include <filesystem>
#include <fstream>

#include <catch2/catch_test_macros.hpp>

#include "den/base/files.h"
#include "den/engine/host.h"
#include "den/platform/pal.h"
#include "den/player/session.h"
#include "den/store/settings.h"
#include "fake_engine.h"

using namespace den;

namespace {

struct EngineFixture {
    std::filesystem::path dir = std::filesystem::temp_directory_path() / "emuden-engine-session-test";
    std::unique_ptr<store::Settings> settings;
    std::unique_ptr<engine::Host> host;
    std::unique_ptr<player::Session> session;
    test::FakeEngine fake;
    std::filesystem::path game;

    EngineFixture() {
        std::filesystem::remove_all(dir);
        std::filesystem::create_directories(dir);
        game = dir / "game.gba";
        std::ofstream(game) << "x";
        settings = std::make_unique<store::Settings>(dir / "settings.json");
        host = engine::CreateHost({dir, settings.get()});
        player::Config config;
        config.data_dir = dir;
        config.settings = settings.get();
        session = player::CreateRoutedSession(player::CreateSession(config),
                                              player::CreateEngineSession(config, *host));
    }
    ~EngineFixture() {
        session.reset();
        host.reset();
        settings.reset();
        std::filesystem::remove_all(dir);
    }

    player::OpenRequest Request() {
        player::OpenRequest request;
        request.content = game;
        request.game_id = "game-1";
        request.system = "gba";
        request.title = "Game";
        request.option_hints = {{"video.aspect", "16:9"}};
        engine::Install install;
        install.level = 2;
        install.core_id = "fake";
        install.attach = [this](int port, const std::string& token) { fake.Connect(port, token); };
        request.engine = install;
        return request;
    }

    // Advances the session until `done` holds or `seconds` passed.
    template <typename F>
    bool AdvanceUntil(F done, double seconds = 5) {
        const double until = pal::NowSeconds() + seconds;
        while (pal::NowSeconds() < until) {
            host->Pump();
            session->Advance(0.016);
            if (done()) {
                return true;
            }
            pal::SleepMs(5);
        }
        return false;
    }

    bool Ready() {
        return AdvanceUntil([&] { return session->GetSnapshot().can_save_states && fake.Got("list_states"); });
    }
};

} // namespace

TEST_CASE("an engine game is driven through the player session", "[player][engine]") {
    EngineFixture f;
    f.settings->SetList("engine_options.fake", {"video.internal_scale=2"});
    f.settings->SetList("engine_game_options.gba.game-1", {"video.internal_scale=4"});
    REQUIRE(f.session->Open(f.Request()));
    REQUIRE(f.Ready());

    // The launch carries the manifest's hints and the user's values, the game's last.
    const JsonValue launch = f.fake.Last("launch");
    const JsonValue* settings = launch.Find("settings");
    REQUIRE(settings != nullptr);
    REQUIRE(settings->Find("video.aspect") != nullptr);
    REQUIRE(settings->Find("video.internal_scale") != nullptr);
    CHECK(settings->Find("video.aspect")->string == "16:9");
    CHECK(settings->Find("video.internal_scale")->number == 4);

    player::Snapshot snapshot = f.session->GetSnapshot();
    CHECK(snapshot.state == player::State::Running);
    CHECK(snapshot.external);
    CHECK_FALSE(snapshot.can_picture);
    CHECK(snapshot.can_pause);
    CHECK(snapshot.can_fast_forward);
    CHECK(snapshot.can_reset);
    CHECK(snapshot.can_options);
    CHECK(snapshot.can_volume);
    CHECK_FALSE(snapshot.can_rewind);
    CHECK(snapshot.game_id == "game-1");
    CHECK(snapshot.can_cheats);

    // The whole cheat list goes in one set_cheats, and is kept for the game.
    REQUIRE(f.session->SetCheats({{"Lives", " 7E0DBF:09 ", true}, {"Jump", "8009C6E4 0063", false}}));
    REQUIRE(f.fake.WaitFor("set_cheats"));
    const JsonValue sent = f.fake.Last("set_cheats");
    const JsonValue* cheats = sent.Find("cheats");
    REQUIRE(cheats != nullptr);
    REQUIRE(cheats->items.size() == 2);
    CHECK(cheats->items[0].String("code") == "7E0DBF:09");
    CHECK(cheats->items[0].Find("enabled")->boolean);
    CHECK(cheats->items[1].String("description") == "Jump");
    CHECK(f.session->GetSnapshot().cheats_active == 1);
    CHECK(player::ReadCheats(player::CheatFile(f.dir, "gba", "game-1"))->size() == 2);

    // The engine's schema is the options page; toggles and ranges get their values.
    const auto options = f.session->Options();
    REQUIRE(options.size() == 3);
    CHECK(options[0].key == "video.internal_scale");
    CHECK(options[0].value == "4");
    CHECK(options[0].for_game);
    CHECK(options[0].values == std::vector<std::string>{"1", "2", "3", "4"});
    CHECK(options[1].values == std::vector<std::string>{"false", "true"});

    f.session->SetOption("video.internal_scale", "3", player::OptionScope::Console);
    REQUIRE(f.fake.WaitFor("set_setting"));
    CHECK(f.settings->GetList("engine_options.fake") == std::vector<std::string>{"video.internal_scale=3"});
    CHECK(f.settings->GetList("engine_game_options.gba.game-1").empty());

    // The menu: pause, a state in the player's first slot, load it, resume.
    f.session->Pause();
    REQUIRE(f.fake.WaitFor("pause"));
    CHECK(f.session->GetSnapshot().state == player::State::Paused);
    CHECK_FALSE(f.session->HasState(0));
    REQUIRE(f.session->SaveState(0));
    CHECK(f.fake.Last("save_state").Find("slot")->number == 1);
    CHECK(f.session->HasState(0));
    CHECK(IsRegularFile(f.session->StateThumbnail(0)));
    REQUIRE(f.session->LoadState(0));
    CHECK_FALSE(f.session->LoadState(5));
    f.session->SetFastForward(true);
    REQUIRE(f.fake.WaitFor("set_speed"));
    f.session->SetVolume(0.5f);
    REQUIRE(f.fake.WaitFor("set_volume"));
    CHECK(f.fake.Last("set_volume").Find("percent")->number == 50);
    f.session->Resume();
    REQUIRE(f.fake.WaitFor("resume"));
    CHECK(f.session->GetSnapshot().state == player::State::Running);

    // The engine hands its menu over: the player screen hears of it once.
    f.fake.SendEvent(JsonObject({{"type", JsonString("menu_request")},
                                 {"frame", JsonObject({{"png", JsonString(test::TINY_PNG)},
                                                       {"width", JsonNumber(1)},
                                                       {"height", JsonNumber(1)}})}}));
    REQUIRE(f.AdvanceUntil([&] { return f.session->TakeMenuRequest(); }));
    CHECK_FALSE(f.session->TakeMenuRequest());
    CHECK(f.session->GetSnapshot().state == player::State::Paused);

    // Closing writes the resume state (the engine's slot 0) and stops the engine.
    f.session->Close();
    CHECK(f.fake.Last("save_state").Find("slot")->number == 0);
    CHECK(f.session->GetSnapshot().state == player::State::Closed);
    REQUIRE(f.AdvanceUntil([&] { return !f.host->Running(); }));
    CHECK(f.fake.Got("stop"));
}

TEST_CASE("an engine that fails to launch fails the session", "[player][engine]") {
    EngineFixture f;
    f.fake.launch_error = "content_invalid";
    REQUIRE(f.session->Open(f.Request()));
    REQUIRE(f.AdvanceUntil([&] { return f.session->GetSnapshot().state == player::State::Failed; }));
    CHECK(f.session->GetSnapshot().error.starts_with("The engine cannot read this game. EmuDEN does not support encrypted games;"));
}

TEST_CASE("an engine session resumes from its resume state", "[player][engine]") {
    EngineFixture f;
    f.fake.Seed(0);
    REQUIRE(f.session->Open(f.Request()));
    REQUIRE(f.AdvanceUntil([&] { return f.session->GetSnapshot().resumed; }));
    CHECK(f.fake.Last("load_state").Find("slot")->number == 0);
    CHECK_FALSE(f.session->HasState(0)); // the resume slot is not one of the player's
    f.session->Close();
    REQUIRE(f.AdvanceUntil([&] { return !f.host->Running(); }));
}

TEST_CASE("an engine game started again does not hear the last session's app", "[player][engine]") {
    EngineFixture f;
    REQUIRE(f.session->Open(f.Request()));
    REQUIRE(f.Ready());
    f.fake.SendEvent(JsonObject({{"type", JsonString("menu_request")}}));
    for (int i = 0; i < 40; ++i) {
        f.host->Pump();
        pal::SleepMs(5);
    }
    // The player screen left: the app's last words and its exit reach the host, not the session.
    f.session->Close();
    const double until = pal::NowSeconds() + 5;
    while (f.host->Running() && pal::NowSeconds() < until) {
        f.host->Pump();
        pal::SleepMs(5);
    }
    REQUIRE_FALSE(f.host->Running());

    test::FakeEngine again;
    player::OpenRequest request = f.Request();
    request.engine->attach = [&again](int port, const std::string& token) { again.Connect(port, token); };
    REQUIRE(f.session->Open(request));
    REQUIRE(f.AdvanceUntil([&] { return f.session->GetSnapshot().can_save_states && again.Got("list_states"); }));
    CHECK(f.session->GetSnapshot().state == player::State::Running);
    CHECK_FALSE(f.session->TakeMenuRequest());
    f.session->Close();
    REQUIRE(f.AdvanceUntil([&] { return !f.host->Running(); }));
}

TEST_CASE("a console without states or fast-forward does not offer them", "[player][engine]") {
    EngineFixture f;
    f.fake.Seed(0);
    player::OpenRequest request = f.Request();
    request.allowed.save_states = false;
    request.allowed.fast_forward = false;
    REQUIRE(f.session->Open(request));
    REQUIRE(f.AdvanceUntil([&] { return f.fake.Got("list_states"); }));
    const player::Snapshot snapshot = f.session->GetSnapshot();
    CHECK_FALSE(snapshot.can_save_states);
    CHECK_FALSE(snapshot.can_fast_forward);
    CHECK_FALSE(snapshot.resumed); // the resume state is a state too
    CHECK_FALSE(f.session->SaveState(0));
    f.session->Close();
    CHECK_FALSE(f.fake.Got("save_state"));
    CHECK_FALSE(f.fake.Got("load_state"));
    REQUIRE(f.AdvanceUntil([&] { return !f.host->Running(); }));
}

TEST_CASE("engine session exposes live loading progress until first frame", "[player][engine][loading]") {
    EngineFixture f;
    f.fake.defer_first_frame = true;
    REQUIRE(f.session->Open(f.Request()));
    REQUIRE(f.fake.WaitFor("launch"));

    f.host->Pump();
    f.session->Advance(0.016);
    CHECK(f.session->GetSnapshot().engine_loading);

    f.fake.SendEvent(JsonObject({{"type", JsonString("loading")},
                                 {"stage", JsonString("compiling_shaders")},
                                 {"text", JsonString("Compiling shaders")},
                                 {"done", JsonNumber(12)},
                                 {"total", JsonNumber(40)},
                                 {"progress", JsonNumber(0.3)},
                                 {"indeterminate", JsonBool(false)},
                                 {"finished", JsonBool(false)}}));
    REQUIRE(f.AdvanceUntil([&] { return f.session->GetSnapshot().loading.stage == "compiling_shaders"; }));
    const player::Snapshot mid = f.session->GetSnapshot();
    CHECK(mid.engine_loading);
    CHECK(mid.loading.active);
    CHECK(mid.loading.text == "Compiling shaders");
    CHECK(mid.loading.done == 12);
    CHECK(mid.loading.total == 40);
    CHECK_FALSE(mid.loading.indeterminate);

    f.fake.SendEvent(JsonObject({{"type", JsonString("loading")},
                                 {"stage", JsonString("starting")},
                                 {"text", JsonString("Starting game")},
                                 {"indeterminate", JsonBool(true)},
                                 {"finished", JsonBool(true)}}));
    REQUIRE(f.AdvanceUntil([&] { return f.session->GetSnapshot().loading.finished; }));
    CHECK(f.session->GetSnapshot().engine_loading);
    CHECK(f.session->GetSnapshot().loading.indeterminate);

    f.fake.SendEvent(JsonObject({{"type", JsonString("first_frame")}}));
    REQUIRE(f.AdvanceUntil([&] { return !f.session->GetSnapshot().engine_loading; }));
    CHECK_FALSE(f.session->GetSnapshot().loading.active);

    f.session->Close();
    REQUIRE(f.AdvanceUntil([&] { return !f.host->Running(); }));
}

TEST_CASE("relaunching the same engine game immediately after Close ignores stale exit events",
          "[player][engine][loading]") {
    EngineFixture f;
    REQUIRE(f.session->Open(f.Request()));
    REQUIRE(f.Ready());

    // Close requests stop on the host, then immediately reopen the same game_id before pumping
    // the previous engine's exit (simulating a quick relaunch from Continue).
    f.session->Close();
    test::FakeEngine again;
    again.defer_first_frame = true;
    player::OpenRequest request = f.Request();
    request.engine->attach = [&again](int port, const std::string& token) { again.Connect(port, token); };
    REQUIRE(f.session->Open(request));
    REQUIRE(again.WaitFor("launch"));

    f.host->Pump();
    f.session->Advance(0.016);
    CHECK(f.session->GetSnapshot().state == player::State::Running);
    CHECK(f.session->GetSnapshot().engine_loading);

    again.SendEvent(JsonObject({{"type", JsonString("first_frame")}}));
    REQUIRE(f.AdvanceUntil([&] { return !f.session->GetSnapshot().engine_loading; }));
    CHECK(f.session->GetSnapshot().state == player::State::Running);

    f.session->Close();
    REQUIRE(f.AdvanceUntil([&] { return !f.host->Running(); }));
}

TEST_CASE("engine session caches ECP schema and applies pre-launch console options", "[player][engine][schema]") {
    EngineFixture f;
    // Set console engine options BEFORE opening any game (the same API Console Settings uses).
    player::SetEngineOption(*f.settings, "fake", "video.aspect", "16:9");
    player::SetEngineOption(*f.settings, "fake", "video.widescreen_patches", "true");
    player::SetEngineOption(*f.settings, "fake", "renderer.hdr", "true");
    player::SetEngineOption(*f.settings, "fake", "renderer.fsr_upscaling", "fsr4");
    // Updating an existing option replaces its value without duplicating the key.
    player::SetEngineOption(*f.settings, "fake", "renderer.fsr_upscaling", "auto");
    CHECK(player::GetEngineOption(*f.settings, "fake", "renderer.hdr") == "true");
    CHECK(player::GetEngineOption(*f.settings, "fake", "renderer.fsr_upscaling") == "auto");
    CHECK(player::ReadEngineOptions(*f.settings, "fake").size() == 4);

    // Launch with conflicting option_hints: user's engine_options.<core> must win.
    player::OpenRequest req = f.Request();
    req.option_hints = {{"video.aspect", "auto"}, {"video.widescreen_patches", "false"}};
    REQUIRE(f.session->Open(req));
    REQUIRE(f.Ready());

    const JsonValue launch = f.fake.Last("launch");
    const JsonValue* sent = launch.Find("settings");
    REQUIRE(sent != nullptr);
    REQUIRE(sent->Find("video.aspect") != nullptr);
    REQUIRE(sent->Find("video.widescreen_patches") != nullptr);
    CHECK(sent->Find("video.aspect")->string == "16:9");
    CHECK(sent->Find("video.widescreen_patches")->boolean == true);

    // EngineSession persists the engine's live ECP schema to <data>/engine_schemas/<core_id>.json.
    const std::filesystem::path schema_file = player::EngineSchemaPath(f.dir, "fake");
    REQUIRE(IsRegularFile(schema_file));
    const auto cached = player::LoadEngineSchema(f.dir, "fake");
    REQUIRE(cached.size() == 3);
    CHECK(cached[0].key == "video.internal_scale");
    CHECK(cached[0].type == "range");
    CHECK(cached[0].min == 1);
    CHECK(cached[0].max == 4);
    CHECK(cached[1].key == "video.widescreen_patches");
    CHECK(cached[1].type == "toggle");
    CHECK(cached[1].applies == "restart");
    CHECK(cached[2].key == "video.aspect");
    CHECK(cached[2].type == "choice");
    REQUIRE(cached[2].choices.size() == 2);
    CHECK(cached[2].choices[1].first == "16:9");

    // Clearing one or all console engine options removes them from engine_options.<core>.
    player::ClearEngineOption(*f.settings, "fake", "renderer.hdr");
    CHECK_FALSE(player::GetEngineOption(*f.settings, "fake", "renderer.hdr").has_value());
    CHECK(player::GetEngineOption(*f.settings, "fake", "renderer.fsr_upscaling") == "auto");
    player::ClearAllEngineOptions(*f.settings, "fake");
    CHECK(player::ReadEngineOptions(*f.settings, "fake").empty());

    f.session->Close();
    REQUIRE(f.AdvanceUntil([&] { return !f.host->Running(); }));
}

TEST_CASE("manifest native_setting fallback merges cleanly with cached ECP schema", "[player][engine][schema]") {
    const std::string manifest = R"({
      "id": "emuden.switch2",
      "systems": [{"id": "switch2", "name": "Nintendo Switch 2"}],
      "components": [{
        "id": "nx2",
        "type": "engine",
        "executable": {
          "windows-x86_64": "bin/emuden-switch2.exe",
          "linux-x86_64": "bin/emuden-switch2"
        }
      }],
      "settings": [
        {"key": "resolution", "section": "Graphics", "type": "choice", "apply": {"native_setting": "renderer.resolution_scale"}},
        {"key": "texture_quality", "section": "Graphics", "type": "choice", "apply": {"native_setting": "renderer.texture_quality"}},
        {"key": "fsr_upscaling", "section": "Graphics", "type": "choice", "apply": {"native_setting": "renderer.fsr_upscaling"}},
        {"key": "fsr_frame_gen", "section": "Graphics", "type": "toggle", "apply": {"native_setting": "renderer.fsr_frame_gen"}},
        {"key": "hdr", "section": "Graphics", "type": "toggle", "apply": {"native_setting": "renderer.hdr"}},
        {"key": "docked", "section": "System", "type": "toggle", "apply": {"native_setting": "use_docked_mode"}}
      ]
    })";

    // Before any game launches, manifest native_setting entries provide renderable choices & toggles.
    const auto from_manifest = player::ParseManifestEngineSettings(manifest, "switch2");
    REQUIRE(from_manifest.size() == 6);
    CHECK(from_manifest[0].key == "renderer.resolution_scale");
    CHECK(from_manifest[0].group == "Graphics");
    CHECK(from_manifest[0].default_value == "1x");
    CHECK(from_manifest[0].choices.size() == 5);
    CHECK(from_manifest[2].key == "renderer.fsr_upscaling");
    CHECK(from_manifest[2].default_value == "auto");
    CHECK(from_manifest[2].choices.size() == 5);
    CHECK(from_manifest[4].key == "renderer.hdr");
    CHECK(from_manifest[4].type == "toggle");
    CHECK(from_manifest[4].default_value == "false");

    // Simulate a live cached ECP schema (with custom choice label and extra hud.level setting).
    std::vector<engine::SettingDef> cached;
    {
        engine::SettingDef hdr;
        hdr.key = "renderer.hdr";
        hdr.label = "HDR Output";
        hdr.type = "toggle";
        hdr.default_value = "false";
        hdr.applies = "now";
        cached.push_back(hdr);

        engine::SettingDef hud;
        hud.key = "hud.level";
        hud.label = "HUD Detail";
        hud.type = "range";
        hud.min = 0;
        hud.max = 3;
        hud.step = 1;
        hud.default_value = "0";
        cached.push_back(hud);
    }

    // Merging keeps cached live metadata, inherits manifest section/group, and has no duplicates.
    const auto merged = player::MergeEngineSchemas(cached, from_manifest);
    REQUIRE(merged.size() == 7);
    CHECK(merged[0].key == "renderer.hdr");
    CHECK(merged[0].label == "HDR Output");
    CHECK(merged[0].group == "Graphics");
    CHECK(merged[1].key == "hud.level");
    int hdr_count = 0;
    for (const auto& def : merged) {
        if (def.key == "renderer.hdr") {
            ++hdr_count;
        }
    }
    CHECK(hdr_count == 1);

    // Disk scan finds manifest in <assets>/plugins and resolves platform-accurate engine core id.
    const std::filesystem::path root = std::filesystem::temp_directory_path() / "emuden-manifest-engine-test";
    std::filesystem::remove_all(root);
    const std::filesystem::path plugin_dir = root / "assets" / "plugins" / "emuden.switch2";
    std::filesystem::create_directories(plugin_dir);
    REQUIRE(WriteFileAtomic(plugin_dir / "plugin.json", manifest));
    CHECK(player::LoadManifestEngineSettings(root / "data", root / "assets", "switch2").size() == 6);
    CHECK(player::FindManifestEngineCoreId(root / "data", root / "assets", "switch2", "windows-x86_64") ==
          "emuden-switch2");
    CHECK(player::FindManifestEngineCoreId(root / "data", root / "assets", "switch2", "android-arm64") == "nx2");
    std::filesystem::remove_all(root);
}

TEST_CASE("unexpected engine exit fails the session with a clean error", "[player][engine]") {
    EngineFixture f;
    REQUIRE(f.session->Open(f.Request()));
    REQUIRE(f.Ready());

    // Simulate lmkd SIGKILL / crash without Session::Close().
    f.fake.Close();
    REQUIRE(f.AdvanceUntil([&] { return f.session->GetSnapshot().state == player::State::Failed; }));
    CHECK_FALSE(f.session->GetSnapshot().error.empty());
}

TEST_CASE("in-game engine ApplyOption sends typed live ECP updates and reports restart vs now",
          "[player][engine][settings]") {
    EngineFixture f;
    f.fake.extra_schema = {
        JsonObject({{"key", JsonString("renderer.hdr")}, {"label", JsonString("HDR")},
                    {"type", JsonString("toggle")}, {"default", JsonBool(false)}, {"applies", JsonString("now")}}),
        JsonObject({{"key", JsonString("renderer.fsr_upscaling")}, {"label", JsonString("AMD FSR Upscaling")},
                    {"type", JsonString("choice")}, {"default", JsonString("auto")},
                    {"choices", JsonArray({JsonArray({JsonString("auto"), JsonString("Auto (FSR 4)")}),
                                           JsonArray({JsonString("off"), JsonString("Off")}),
                                           JsonArray({JsonString("fsr4"), JsonString("FSR 4")}),
                                           JsonArray({JsonString("fsr3"), JsonString("FSR 3.1")}),
                                           JsonArray({JsonString("fsr1"), JsonString("FSR 1.0")})})},
                    {"applies", JsonString("now")}}),
        JsonObject({{"key", JsonString("renderer.resolution_scale")}, {"label", JsonString("Resolution Scale")},
                    {"type", JsonString("choice")}, {"default", JsonString("1x")},
                    {"choices", JsonArray({JsonArray({JsonString("0.5x"), JsonString("0.5x (50%)")}),
                                           JsonArray({JsonString("1x"), JsonString("1x (Native)")})})},
                    {"applies", JsonString("restart")}}),
        JsonObject({{"key", JsonString("renderer.texture_quality")}, {"label", JsonString("Texture Quality")},
                    {"type", JsonString("choice")}, {"default", JsonString("auto")},
                    {"choices", JsonArray({JsonArray({JsonString("auto"), JsonString("Auto")}),
                                           JsonArray({JsonString("high"), JsonString("High")})})},
                    {"applies", JsonString("restart")}}),
        JsonObject({{"key", JsonString("renderer.fsr_frame_gen")}, {"label", JsonString("AMD FSR Frame Generation")},
                    {"type", JsonString("toggle")}, {"default", JsonBool(false)}, {"applies", JsonString("now")}}),
        JsonObject({{"key", JsonString("hud.level")}, {"label", JsonString("HUD Detail")},
                    {"type", JsonString("range")}, {"min", JsonNumber(0)}, {"max", JsonNumber(3)},
                    {"step", JsonNumber(1)}, {"default", JsonNumber(0)}, {"applies", JsonString("now")}}),
    };
    f.fake.setting_applied["renderer.resolution_scale"] = "restart";
    f.fake.setting_applied["renderer.texture_quality"] = "restart";

    // Pre-launch console options for all 6 Switch 2 renderer/HUD keys.
    player::SetEngineOption(*f.settings, "fake", "renderer.hdr", "true");
    player::SetEngineOption(*f.settings, "fake", "renderer.fsr_upscaling", "fsr4");
    player::SetEngineOption(*f.settings, "fake", "renderer.resolution_scale", "0.5x");
    player::SetEngineOption(*f.settings, "fake", "renderer.texture_quality", "high");
    player::SetEngineOption(*f.settings, "fake", "renderer.fsr_frame_gen", "true");
    player::SetEngineOption(*f.settings, "fake", "hud.level", "2");

    REQUIRE(f.session->Open(f.Request()));
    REQUIRE(f.Ready());

    // All 6 pre-launch settings arrived in launch.settings with exact JSON types.
    const JsonValue launch = f.fake.Last("launch");
    const JsonValue* sent = launch.Find("settings");
    REQUIRE(sent != nullptr);
    REQUIRE(sent->Find("renderer.hdr") != nullptr);
    CHECK(sent->Find("renderer.hdr")->kind == JsonValue::Kind::Bool);
    CHECK(sent->Find("renderer.hdr")->boolean == true);
    REQUIRE(sent->Find("renderer.fsr_upscaling") != nullptr);
    CHECK(sent->Find("renderer.fsr_upscaling")->string == "fsr4");
    REQUIRE(sent->Find("renderer.resolution_scale") != nullptr);
    CHECK(sent->Find("renderer.resolution_scale")->string == "0.5x");
    REQUIRE(sent->Find("renderer.texture_quality") != nullptr);
    CHECK(sent->Find("renderer.texture_quality")->string == "high");
    REQUIRE(sent->Find("renderer.fsr_frame_gen") != nullptr);
    CHECK(sent->Find("renderer.fsr_frame_gen")->kind == JsonValue::Kind::Bool);
    CHECK(sent->Find("renderer.fsr_frame_gen")->boolean == true);
    REQUIRE(sent->Find("hud.level") != nullptr);
    CHECK(sent->Find("hud.level")->kind == JsonValue::Kind::Number);
    CHECK(sent->Find("hud.level")->number == 2);

    // Options() exposes type, applies, and human-readable labels.
    auto find_opt = [&](const std::string& k) -> std::optional<player::CoreOption> {
        for (const auto& opt : f.session->Options()) {
            if (opt.key == k) {
                return opt;
            }
        }
        return std::nullopt;
    };
    const auto hdr_opt = find_opt("renderer.hdr");
    REQUIRE(hdr_opt);
    CHECK(hdr_opt->type == "toggle");
    CHECK(hdr_opt->applies == "now");
    CHECK(hdr_opt->value == "true");
    CHECK(hdr_opt->value_labels == std::vector<std::string>{"Off", "On"});

    const auto scale_opt = find_opt("renderer.resolution_scale");
    REQUIRE(scale_opt);
    CHECK(scale_opt->type == "choice");
    CHECK(scale_opt->applies == "restart");
    CHECK(scale_opt->value == "0.5x");
    CHECK(scale_opt->value_labels == std::vector<std::string>{"0.5x (50%)", "1x (Native)"});

    // Live toggle in-game applies immediately ("now"), updates settings and live value.
    const auto applied_hdr = f.session->ApplyOption("renderer.hdr", "Off", player::OptionScope::Console);
    REQUIRE(applied_hdr);
    CHECK(applied_hdr.value() == "now");
    CHECK(f.fake.Last("set_setting").Find("value")->boolean == false);
    CHECK(player::GetEngineOption(*f.settings, "fake", "renderer.hdr") == "false");
    CHECK(find_opt("renderer.hdr")->value == "false");

    // Live restart-only change reports "restart" and saves for next launch.
    const auto applied_scale = f.session->ApplyOption("renderer.resolution_scale", "1x", player::OptionScope::Game);
    REQUIRE(applied_scale);
    CHECK(applied_scale.value() == "restart");
    CHECK(find_opt("renderer.resolution_scale")->value == "1x");
    CHECK(find_opt("renderer.resolution_scale")->for_game);

    // ClearGameOptions re-applies console value ("0.5x") live over ECP.
    f.session->ClearGameOptions();
    CHECK(find_opt("renderer.resolution_scale")->value == "0.5x");
    CHECK_FALSE(find_opt("renderer.resolution_scale")->for_game);

    f.session->Close();
    REQUIRE(f.AdvanceUntil([&] { return !f.host->Running(); }));
}
