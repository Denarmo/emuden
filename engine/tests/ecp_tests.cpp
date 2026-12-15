// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// The Emulator Control Protocol link, against an engine in the test's own process.

#include <filesystem>
#include <fstream>

#include <catch2/catch_test_macros.hpp>

#include "den/base/files.h"
#include "den/engine/host.h"
#include "den/platform/pal.h"
#include "den/store/settings.h"
#include "ecp/wire.h"
#include "fake_engine.h"

using namespace den;

namespace {

struct EcpFixture {
    std::filesystem::path dir = std::filesystem::temp_directory_path() / "emuden-ecp-test";
    std::unique_ptr<store::Settings> settings;
    std::unique_ptr<engine::Host> host;
    std::filesystem::path game;
    test::FakeEngine fake;
    std::vector<engine::Event> events;
    std::size_t checked = 0;

    EcpFixture() {
        std::filesystem::remove_all(dir);
        std::filesystem::create_directories(dir);
        game = dir / "game.gba";
        std::ofstream(game) << "x";
        settings = std::make_unique<store::Settings>(dir / "settings.json");
        host = engine::CreateHost({dir, settings.get()});
    }
    ~EcpFixture() {
        host.reset();
        settings.reset();
        std::filesystem::remove_all(dir);
    }

    engine::LaunchRequest Request() {
        engine::LaunchRequest request;
        request.system = "gba";
        request.game_id = "game-1";
        request.title = "Game";
        request.content = game;
        request.settings = {{"video.internal_scale", "3"}, {"video.widescreen_patches", "true"}, {"no.such", "1"}};
        engine::Install install;
        install.level = 2;
        install.core_id = "fake";
        install.source = "manifest";
        install.attach = [this](int port, const std::string& token) { fake.Connect(port, token); };
        request.install = install;
        return request;
    }

    // Pumps until an event of the type arrived (true), or `seconds` passed.
    bool PumpUntil(engine::Event::Type type, double seconds = 5) {
        const double until = pal::NowSeconds() + seconds;
        // Events seen on an earlier call count too, once.
        for (std::size_t i = checked; i < events.size(); ++i) {
            if (events[i].type == type) {
                checked = i + 1;
                return true;
            }
        }
        checked = events.size();
        while (pal::NowSeconds() < until) {
            bool found = false;
            for (engine::Event& event : host->PollEvents()) {
                if (!found && event.type == type) {
                    found = true;
                    checked = events.size() + 1;
                }
                events.push_back(std::move(event));
            }
            if (found) {
                return true;
            }
            pal::SleepMs(5);
        }
        checked = events.size();
        return false;
    }
};

} // namespace

TEST_CASE("ecp frames and codecs", "[engine][ecp]") {
    const std::string text = "any carnal pleasure.";
    const std::string encoded = engine::ecp::Base64Encode(text.data(), text.size());
    CHECK(encoded == "YW55IGNhcm5hbCBwbGVhc3VyZS4=");
    const auto decoded = engine::ecp::Base64Decode(encoded);
    REQUIRE(decoded);
    CHECK(std::string(decoded->begin(), decoded->end()) == text);
    CHECK_FALSE(engine::ecp::Base64Decode("a$bc"));

    CHECK(engine::ecp::NewToken().size() == 64);
    CHECK(engine::ecp::SameToken("abc", "abc"));
    CHECK_FALSE(engine::ecp::SameToken("abc", "abd"));
    CHECK_FALSE(engine::ecp::SameToken("abc", "abcd"));

    const JsonValue message = engine::ecp::Message("set_setting", 7, {{"key", JsonString("a\"b")}, {"value", JsonNumber(2.5)}});
    const std::string expected = "{\"type\":\"set_setting\",\"id\":7,\"key\":\"a\\\"b\",\"value\":2.5}";
    CHECK(engine::ecp::CompactJson(message) == expected);

    engine::SettingDef toggle;
    toggle.type = "toggle";
    CHECK(engine::ecp::TypedValue(&toggle, "true").kind == JsonValue::Kind::Bool);
    CHECK(engine::ecp::TypedValue(&toggle, "True").boolean);
    CHECK(engine::ecp::TypedValue(&toggle, "ON").boolean);
    CHECK(engine::ecp::TypedValue(&toggle, "1").boolean);
    CHECK_FALSE(engine::ecp::TypedValue(&toggle, "Off").boolean);
    CHECK_FALSE(engine::ecp::TypedValue(&toggle, "false").boolean);
    engine::SettingDef range;
    range.type = "range";
    CHECK(engine::ecp::TypedValue(&range, "3").number == 3);
    CHECK(engine::ecp::TypedValue(nullptr, "3").kind == JsonValue::Kind::String);
}

TEST_CASE("an ecp engine is launched, paused, saved and stopped", "[engine][ecp]") {
    EcpFixture f;
    REQUIRE(f.host->Start(f.Request()));
    REQUIRE(f.PumpUntil(engine::Event::Type::FirstFrame));
    engine::Control* control = f.host->Control();
    REQUIRE(control != nullptr);
    CHECK(control->Level() == 2);
    CHECK(control->Has("states"));
    CHECK(control->Has("menu"));
    CHECK(control->Has("cheats"));
    CHECK(control->Ready());
    CHECK(control->Playing());

    // The frontend's hello says what it uses; the launch carries the typed settings the
    // engine has, and EmuDEN's way into its menu.
    const JsonValue hello = f.fake.Last("hello");
    CHECK(hello.Find("level")->number == 2);
    const JsonValue launch = f.fake.Last("launch");
    CHECK(launch.String("game_id") == "game-1");
    CHECK(launch.String("content") == PathToUtf8(f.game));
    const JsonValue* settings = launch.Find("settings");
    REQUIRE(settings != nullptr);
    CHECK(settings->Find("video.internal_scale")->number == 3);
    CHECK(settings->Find("video.widescreen_patches")->boolean);
    CHECK(settings->Find("no.such") == nullptr);
    CHECK(launch.Find("menu_chord")->items.size() == 2);

    REQUIRE(control->Schema().size() == 3);
    CHECK(control->Schema()[0].key == "video.internal_scale");
    CHECK(control->Schema()[2].choices.size() == 2);

    // Perf arrived with the first frame.
    f.PumpUntil(engine::Event::Type::Exited, 0.1);
    CHECK(control->GetPerf().valid);
    CHECK(control->GetPerf().fps > 59);

    control->Pause();
    REQUIRE(f.PumpUntil(engine::Event::Type::Paused));
    CHECK(control->Paused());

    const auto saved = control->SaveState(3);
    REQUIRE(saved);
    CHECK(saved.value().slot == 3);
    CHECK(saved.value().time == 1700000000);
    CHECK_FALSE(saved.value().thumbnail.Empty());
    CHECK(control->LoadState(3));
    const Status empty = control->LoadState(4);
    CHECK_FALSE(empty);
    CHECK(empty.error == "That slot is empty.");
    const auto states = control->ListStates();
    REQUIRE(states);
    CHECK(states.value().size() == 1);

    const auto set_ok = control->SetSetting("video.internal_scale", "2");
    REQUIRE(set_ok);
    CHECK(set_ok.value() == "now");
    REQUIRE(f.fake.WaitFor("set_setting"));
    CHECK(f.fake.Last("set_setting").Find("value")->number == 2);
    control->SetSpeed(true, 3);
    REQUIRE(f.fake.WaitFor("set_speed"));
    CHECK(f.fake.Last("set_speed").Find("factor")->number == 3);

    // The engine hands the menu over with its paused frame.
    f.fake.SendEvent(JsonObject({{"type", JsonString("menu_request")},
                                 {"frame", JsonObject({{"png", JsonString(test::TINY_PNG)},
                                                       {"width", JsonNumber(1)},
                                                       {"height", JsonNumber(1)}})}}));
    REQUIRE(f.PumpUntil(engine::Event::Type::MenuRequested));
    const auto frame = control->TakeMenuRequest();
    REQUIRE(frame);
    CHECK(frame->width == 1);
    CHECK_FALSE(control->TakeMenuRequest());

    control->Resume();
    REQUIRE(f.PumpUntil(engine::Event::Type::Resumed));
    CHECK_FALSE(control->Paused());

    f.host->Stop();
    REQUIRE(f.PumpUntil(engine::Event::Type::Exited));
    CHECK(f.fake.Got("stop"));
    CHECK_FALSE(f.host->Running());
    CHECK(f.host->Control() == nullptr);
}

TEST_CASE("an ecp engine with the wrong token is turned away", "[engine][ecp]") {
    EcpFixture f;
    f.fake.token_override = std::string(64, '0');
    REQUIRE(f.host->Start(f.Request()));
    REQUIRE(f.PumpUntil(engine::Event::Type::Failed));
    REQUIRE(f.PumpUntil(engine::Event::Type::Exited));
    CHECK_FALSE(f.fake.Got("launch"));
}

TEST_CASE("an ecp launch failure is the engine's typed error", "[engine][ecp]") {
    EcpFixture f;
    f.fake.launch_error = "bios_missing";
    REQUIRE(f.host->Start(f.Request()));
    REQUIRE(f.PumpUntil(engine::Event::Type::Failed));
    CHECK(f.events[f.checked - 1].message == "The engine needs a BIOS that is not installed.");
    f.host->Stop();
    CHECK(f.PumpUntil(engine::Event::Type::Exited));
}

TEST_CASE("a level-1 ecp engine gets no level-2 requests", "[engine][ecp]") {
    EcpFixture f;
    f.fake.level = 1;
    REQUIRE(f.host->Start(f.Request()));
    REQUIRE(f.PumpUntil(engine::Event::Type::FirstFrame));
    engine::Control* control = f.host->Control();
    REQUIRE(control != nullptr);
    CHECK(control->Level() == 1);
    CHECK_FALSE(control->Has("pause"));
    CHECK(f.fake.Last("launch").Find("settings") == nullptr);
    CHECK_FALSE(f.fake.Got("get_schema"));
    control->Pause();
    CHECK_FALSE(control->SaveState(1));
    f.host->Stop();
    REQUIRE(f.PumpUntil(engine::Event::Type::Exited));
    CHECK_FALSE(f.fake.Got("pause"));
}

namespace {

class SpyWindow final : public pal::Window {
public:
    void PixelSize(int& width, int& height) const override {
        width = 1280;
        height = 720;
    }
    float DisplayScale() const override {
        return 1.0f;
    }
    void Swap() override {}
    void SetVsync(bool) override {}
    void SetFullscreen(bool) override {}
    bool Fullscreen() const override {
        return false;
    }
    void Show() override {
        ++shows;
        hidden = false;
    }
    void Hide() override {
        ++hides;
        hidden = true;
    }
    void SetTitle(const std::string&) override {}
    void MakeCurrent() override {}
    void* SdlWindow() const override {
        return nullptr;
    }

    int hides = 0;
    int shows = 0;
    bool hidden = false;
};

} // namespace

TEST_CASE("ecp loading events parse structured precompile progress and defer window hide until first_frame",
          "[engine][ecp][loading]") {
    EcpFixture f;
    f.fake.defer_first_frame = true;
    SpyWindow win;
    engine::Hooks hooks;
    hooks.window = &win;
    f.host->Attach(hooks);

    REQUIRE(f.host->Start(f.Request()));
    REQUIRE(f.fake.WaitFor("launch"));

    // 1. Indeterminate stage: loading_content
    f.fake.SendEvent(JsonObject({{"type", JsonString("loading")},
                                 {"stage", JsonString("loading_content")},
                                 {"text", JsonString("Loading game")},
                                 {"progress", JsonNumber(-1)},
                                 {"done", JsonNumber(0)},
                                 {"total", JsonNumber(0)},
                                 {"indeterminate", JsonBool(true)},
                                 {"finished", JsonBool(false)}}));
    REQUIRE(f.PumpUntil(engine::Event::Type::Loading));
    const engine::Event& e1 = f.events[f.checked - 1];
    CHECK(e1.stage == "loading_content");
    CHECK(e1.message == "Loading game");
    CHECK(e1.indeterminate);
    CHECK(e1.progress < 0.0);
    CHECK_FALSE(e1.finished);
    CHECK_FALSE(win.hidden);

    // Stray menu_request before first_frame is ignored.
    f.fake.SendEvent(JsonObject({{"type", JsonString("menu_request")}}));
    CHECK_FALSE(f.PumpUntil(engine::Event::Type::MenuRequested, 0.15));

    // 2. Determinate stage with clamping (done > total, progress > 1).
    f.fake.SendEvent(JsonObject({{"type", JsonString("loading")},
                                 {"stage", JsonString("compiling_shaders")},
                                 {"text", JsonString("Compiling shaders")},
                                 {"done", JsonNumber(150)},
                                 {"total", JsonNumber(100)},
                                 {"progress", JsonNumber(1.4)},
                                 {"indeterminate", JsonBool(false)},
                                 {"finished", JsonBool(false)}}));
    REQUIRE(f.PumpUntil(engine::Event::Type::Loading));
    const engine::Event& e2 = f.events[f.checked - 1];
    CHECK(e2.stage == "compiling_shaders");
    CHECK(e2.done == 100);
    CHECK(e2.total == 100);
    CHECK(e2.progress == 1.0);
    CHECK_FALSE(e2.indeterminate);

    engine::Control* control = f.host->Control();
    REQUIRE(control != nullptr);
    const engine::LoadingState state = control->GetLoading();
    CHECK(state.active);
    CHECK(state.stage == "compiling_shaders");
    CHECK(state.done == 100);
    CHECK(state.total == 100);
    CHECK_FALSE(state.indeterminate);

    // 3. Derived progress when progress field is omitted, plus indeterminate override.
    f.fake.SendEvent(JsonObject({{"type", JsonString("loading")},
                                 {"stage", JsonString("building_pipelines")},
                                 {"text", JsonString("Building pipelines")},
                                 {"done", JsonNumber(25)},
                                 {"total", JsonNumber(100)}}));
    REQUIRE(f.PumpUntil(engine::Event::Type::Loading));
    CHECK(f.events[f.checked - 1].progress == 0.25);
    CHECK_FALSE(f.events[f.checked - 1].indeterminate);

    f.fake.SendEvent(JsonObject({{"type", JsonString("loading")},
                                 {"stage", JsonString("starting")},
                                 {"text", JsonString("Starting game")},
                                 {"progress", JsonNumber(0.5)},
                                 {"indeterminate", JsonBool(true)},
                                 {"finished", JsonBool(true)}}));
    REQUIRE(f.PumpUntil(engine::Event::Type::Loading));
    CHECK(f.events[f.checked - 1].indeterminate);
    CHECK(f.events[f.checked - 1].progress < 0.0);
    CHECK(f.events[f.checked - 1].finished);
    CHECK_FALSE(win.hidden);

    // 4. first_frame hides the launcher window and clears loading.active.
    f.fake.SendEvent(JsonObject({{"type", JsonString("first_frame")}}));
    REQUIRE(f.PumpUntil(engine::Event::Type::FirstFrame));
    CHECK(win.hidden);
    CHECK(win.hides == 1);
    CHECK_FALSE(control->GetLoading().active);
    CHECK(control->Playing());

    f.host->Stop();
    REQUIRE(f.PumpUntil(engine::Event::Type::Exited));
    CHECK_FALSE(win.hidden);
}

TEST_CASE("relaunching after Stop finishes a lingering previous engine cleanly", "[engine][ecp][loading]") {
    EcpFixture f;
    REQUIRE(f.host->Start(f.Request()));
    REQUIRE(f.PumpUntil(engine::Event::Type::FirstFrame));

    // A second launch while the first is still actively running (not stopping) is refused.
    CHECK_FALSE(f.host->Start(f.Request()));

    // Once Stop() has been requested, a fast relaunch (e.g. from Continue) finishes teardown
    // of the lingering session and starts the new one cleanly.
    f.host->Stop();
    test::FakeEngine second;
    engine::LaunchRequest next = f.Request();
    next.install->attach = [&second](int port, const std::string& token) { second.Connect(port, token); };
    REQUIRE(f.host->Start(next));
    REQUIRE(f.PumpUntil(engine::Event::Type::FirstFrame));
    CHECK(f.host->Running());
    CHECK(second.Got("launch"));

    f.host->Stop();
    REQUIRE(f.PumpUntil(engine::Event::Type::Exited));
}

TEST_CASE("ecp SetSetting reports applied mode, preserves typed JSON, and rejects failed updates", "[engine][ecp][settings]") {
    EcpFixture f;
    f.fake.extra_schema = {
        JsonObject({{"key", JsonString("renderer.hdr")}, {"label", JsonString("HDR")},
                    {"type", JsonString("toggle")}, {"default", JsonBool(false)}, {"applies", JsonString("now")}}),
        JsonObject({{"key", JsonString("renderer.fsr_upscaling")}, {"label", JsonString("AMD FSR Upscaling")},
                    {"type", JsonString("choice")}, {"default", JsonString("auto")},
                    {"choices", JsonArray({JsonArray({JsonString("auto"), JsonString("Auto (FSR 4)")}),
                                           JsonArray({JsonString("fsr4"), JsonString("FSR 4")}),
                                           JsonArray({JsonString("off"), JsonString("Off")})})},
                    {"applies", JsonString("now")}}),
        JsonObject({{"key", JsonString("renderer.resolution_scale")}, {"label", JsonString("Resolution Scale")},
                    {"type", JsonString("choice")}, {"default", JsonString("1x")},
                    {"choices", JsonArray({JsonArray({JsonString("0.5x"), JsonString("0.5x (50%)")}),
                                           JsonArray({JsonString("1x"), JsonString("1x (Native)")})})},
                    {"applies", JsonString("restart")}}),
        JsonObject({{"key", JsonString("hud.level")}, {"label", JsonString("HUD Detail")},
                    {"type", JsonString("range")}, {"min", JsonNumber(0)}, {"max", JsonNumber(3)},
                    {"step", JsonNumber(1)}, {"default", JsonNumber(0)}, {"applies", JsonString("now")}}),
    };
    f.fake.setting_applied["renderer.resolution_scale"] = "restart";
    f.fake.fail_settings.insert("video.aspect");

    REQUIRE(f.host->Start(f.Request()));
    REQUIRE(f.PumpUntil(engine::Event::Type::FirstFrame));
    engine::Control* control = f.host->Control();
    REQUIRE(control != nullptr);

    // Live toggle with mixed-case "On" sends JSON boolean true and updates cached Values() to "true".
    const auto hdr_res = control->SetSetting("renderer.hdr", "On");
    REQUIRE(hdr_res);
    CHECK(hdr_res.value() == "now");
    CHECK(f.fake.Last("set_setting").Find("value")->kind == JsonValue::Kind::Bool);
    CHECK(f.fake.Last("set_setting").Find("value")->boolean == true);
    auto find_val = [&](const std::string& k) -> std::string {
        for (const auto& [key, val] : control->Values()) {
            if (key == k) {
                return val;
            }
        }
        return {};
    };
    CHECK(find_val("renderer.hdr") == "true");

    // Restart-only choice returns "restart" and sends JSON string "0.5x".
    const auto res_scale = control->SetSetting("renderer.resolution_scale", "0.5x");
    REQUIRE(res_scale);
    CHECK(res_scale.value() == "restart");
    CHECK(f.fake.Last("set_setting").Find("value")->kind == JsonValue::Kind::String);
    CHECK(f.fake.Last("set_setting").Find("value")->string == "0.5x");
    CHECK(find_val("renderer.resolution_scale") == "0.5x");

    // Range setting sends JSON number.
    const auto hud_res = control->SetSetting("hud.level", "2");
    REQUIRE(hud_res);
    CHECK(hud_res.value() == "now");
    CHECK(f.fake.Last("set_setting").Find("value")->kind == JsonValue::Kind::Number);
    CHECK(f.fake.Last("set_setting").Find("value")->number == 2);
    CHECK(find_val("hud.level") == "2");

    // Failed set_setting returns error and does not corrupt cached value.
    const std::string before_aspect = find_val("video.aspect");
    const auto bad = control->SetSetting("video.aspect", "16:9");
    CHECK_FALSE(bad);
    CHECK(find_val("video.aspect") == before_aspect);

    f.host->Stop();
    REQUIRE(f.PumpUntil(engine::Event::Type::Exited));
}

TEST_CASE("an ecp fault after launch stops the session and closes the engine", "[engine][ecp][loading]") {
    EcpFixture f;
    f.fake.defer_first_frame = true;
    REQUIRE(f.host->Start(f.Request()));
    REQUIRE(f.fake.WaitFor("launch"));

    // Simulate a guest fault before frame 1 while the engine's socket remains open waiting for stop.
    f.fake.SendEvent(JsonObject({
        {"type", JsonString("stopped")},
        {"reason", JsonString("error")},
        {"error", JsonObject({{"code", JsonString("memory_read")},
                              {"message", JsonString("Guest execution faulted.")}})},
    }));

    REQUIRE(f.PumpUntil(engine::Event::Type::Failed));
    CHECK(f.events[f.checked - 1].message == "Guest execution faulted.");
    REQUIRE(f.PumpUntil(engine::Event::Type::Exited));
    CHECK(f.events[f.checked - 1].exit_code == 1);
    CHECK(f.fake.Got("stop"));
    CHECK_FALSE(f.host->Running());
}

TEST_CASE("an ecp stopped user event ends the session cleanly", "[engine][ecp][loading]") {
    EcpFixture f;
    f.fake.defer_first_frame = true;
    REQUIRE(f.host->Start(f.Request()));
    REQUIRE(f.fake.WaitFor("launch"));

    f.fake.SendEvent(JsonObject({
        {"type", JsonString("stopped")},
        {"reason", JsonString("user")},
    }));

    REQUIRE(f.PumpUntil(engine::Event::Type::Exited));
    CHECK(f.events[f.checked - 1].exit_code == 0);
    CHECK(f.fake.Got("stop"));
    CHECK_FALSE(f.host->Running());
}
