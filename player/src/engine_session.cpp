// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// player::Session over an engine app: the game runs in the engine's own window or activity;
// the pause menu, the states and the options reach it through the engine host's protocol
// controls. EmuDEN's slots 0..9 are the engine's 1..10; its slot 0 is the resume state.
// Option values are kept as lists of "key=value" under engine_options.<core> and
// engine_game_options.<system>.<game>.

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <format>
#include <optional>
#include <set>
#include <system_error>

#include "den/base/files.h"
#include "den/base/json.h"
#include "den/base/log.h"
#include "den/gfx/images.h"
#include "den/platform/pal.h"
#include "den/player/session.h"
#include "den/store/settings.h"

namespace den::player {

namespace {

constexpr int RESUME_SLOT = 0;
constexpr std::size_t MAX_RANGE_VALUES = 101;

int EngineSlot(int slot) {
    return slot + 1;
}

std::string SafeCoreFileName(const std::string& core_id) {
    std::string out;
    out.reserve(core_id.size());
    for (const char c : core_id) {
        const auto u = static_cast<unsigned char>(c);
        if (std::isalnum(u) || c == '.' || c == '_' || c == '-') {
            out.push_back(c);
        } else {
            out.push_back('_');
        }
    }
    if (out.empty() || out == "." || out == "..") {
        return "engine";
    }
    return out;
}

std::string ScalarText(const JsonValue& value) {
    switch (value.kind) {
    case JsonValue::Kind::Bool:
        return value.boolean ? "true" : "false";
    case JsonValue::Kind::Number:
        if (value.number == std::floor(value.number) && std::fabs(value.number) < 9e15) {
            return std::to_string(static_cast<long long>(value.number));
        }
        return std::format("{}", value.number);
    case JsonValue::Kind::String:
        return value.string;
    default:
        return {};
    }
}

double NumberField(const JsonValue& object, std::string_view key, double fallback) {
    const JsonValue* value = object.Find(key);
    return value != nullptr && value->kind == JsonValue::Kind::Number ? value->number : fallback;
}

std::string HumanizeKey(std::string_view key) {
    const std::size_t dot = key.rfind('.');
    const std::string_view leaf = dot == std::string_view::npos ? key : key.substr(dot + 1);
    std::string out;
    bool upper_next = true;
    for (const char c : leaf) {
        if (c == '_' || c == '-' || c == '.') {
            if (!out.empty() && out.back() != ' ') {
                out.push_back(' ');
            }
            upper_next = true;
        } else if (upper_next) {
            out.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
            upper_next = false;
        } else {
            out.push_back(c);
        }
    }
    return out.empty() ? std::string(key) : out;
}

bool SettingRenderable(const engine::SettingDef& setting) {
    if (setting.key.empty()) {
        return false;
    }
    if (setting.type == "toggle") {
        return true;
    }
    if (setting.type == "choice") {
        return !setting.choices.empty();
    }
    if (setting.type == "range") {
        return setting.step > 0 && setting.max > setting.min;
    }
    return false;
}

std::optional<engine::SettingDef> ParseOneSchemaSetting(const JsonValue& value) {
    if (value.kind != JsonValue::Kind::Object) {
        return std::nullopt;
    }
    engine::SettingDef def;
    def.key = value.String("key");
    def.type = value.String("type");
    if (def.key.empty() || def.type.empty()) {
        return std::nullopt;
    }
    def.label = value.String("label");
    if (def.label.empty()) {
        def.label = def.key;
    }
    def.help = value.String("help");
    def.group = value.String("group");
    if (def.group.empty()) {
        def.group = value.String("section");
    }
    def.min = NumberField(value, "min", 0);
    def.max = NumberField(value, "max", 0);
    def.step = NumberField(value, "step", 1);
    if (const JsonValue* fallback = value.Find("default")) {
        def.default_value = ScalarText(*fallback);
    }
    if (const std::string applies = value.String("applies"); !applies.empty()) {
        def.applies = applies;
    }
    if (const JsonValue* choices = value.Find("choices"); choices != nullptr && choices->kind == JsonValue::Kind::Array) {
        for (const JsonValue& choice : choices->items) {
            if (choice.kind == JsonValue::Kind::Array && !choice.items.empty()) {
                const std::string val = ScalarText(choice.items[0]);
                const std::string lbl = choice.items.size() > 1 ? ScalarText(choice.items[1]) : val;
                def.choices.emplace_back(val, lbl);
            } else if (choice.kind == JsonValue::Kind::Object) {
                const JsonValue* val_node = choice.Find("value");
                const std::string val = val_node != nullptr ? ScalarText(*val_node) : std::string();
                const std::string lbl = choice.String("label");
                if (!val.empty() || !lbl.empty()) {
                    def.choices.emplace_back(val, lbl.empty() ? val : lbl);
                }
            }
        }
    }
    return def;
}

void ApplyKnownEngineSettingFallback(engine::SettingDef& def, std::string_view manifest_key) {
    const auto fill_label = [&](const char* label) {
        if (def.label.empty()) {
            def.label = label;
        }
    };
    const auto fill_default = [&](const char* value) {
        if (def.default_value.empty()) {
            def.default_value = value;
        }
    };
    const auto fill_choices = [&](std::vector<std::pair<std::string, std::string>> choices) {
        if (def.choices.empty()) {
            def.choices = std::move(choices);
        }
    };
    const auto fill_range = [&](double min_val, double max_val, double step_val) {
        if (def.max <= def.min) {
            def.min = min_val;
            def.max = max_val;
            def.step = step_val;
        }
    };

    if (def.key == "renderer.resolution_scale") {
        fill_label("Resolution Scale");
        fill_default("1x");
        fill_choices({{"0.5x", "0.5x (50%)"},
                      {"0.75x", "0.75x (75%)"},
                      {"1x", "1x (Native)"},
                      {"1.5x", "1.5x (150%)"},
                      {"2x", "2x (200%)"}});
        def.applies = "restart";
    } else if (def.key == "renderer.texture_quality") {
        fill_label("Texture Quality");
        fill_default("auto");
        fill_choices({{"auto", "Auto"}, {"full", "Full"}, {"high", "High"}, {"medium", "Medium"}});
        def.applies = "restart";
    } else if (def.key == "renderer.fsr_upscaling") {
        fill_label("AMD FSR Upscaling");
        fill_default("auto");
        fill_choices({{"auto", "Auto (FSR 4)"},
                      {"off", "Off"},
                      {"fsr4", "FSR 4"},
                      {"fsr3", "FSR 3.1"},
                      {"fsr1", "FSR 1.0"}});
    } else if (def.key == "renderer.fsr_frame_gen") {
        fill_label("AMD FSR Frame Generation");
        fill_default("false");
    } else if (def.key == "renderer.hdr") {
        fill_label("HDR");
        fill_default("false");
    } else if (def.key == "renderer.fullscreen") {
        fill_label("Fullscreen");
        fill_default("false");
        def.applies = "restart";
    } else if (def.key == "hud.level") {
        fill_label("HUD Detail");
        fill_default("0");
        fill_range(0, 3, 1);
    } else if (def.key == "speed.limit") {
        fill_label("Limit Speed");
        fill_default("true");
    } else if (def.key == "speed.fast_forward_factor") {
        fill_label("Fast Forward Speed");
        fill_default("2");
        fill_range(1, 8, 0.5);
    } else if (def.key == "audio.volume") {
        fill_label("Volume");
        fill_default("100");
        fill_range(0, 100, 5);
    } else if (def.key == "use_docked_mode") {
        fill_label("Docked Mode");
        fill_default("true");
        def.applies = "restart";
    }

    if (def.label.empty()) {
        def.label = HumanizeKey(manifest_key.empty() ? std::string_view(def.key) : manifest_key);
    }
    if (def.type == "toggle" && def.default_value.empty()) {
        def.default_value = "false";
    }
}

bool ManifestHasSystem(const JsonValue& root, std::string_view system) {
    const JsonValue* systems = root.Find("systems");
    if (systems == nullptr || systems->kind != JsonValue::Kind::Array) {
        return false;
    }
    for (const JsonValue& item : systems->items) {
        if (item.String("id") == system) {
            return true;
        }
    }
    return false;
}

std::optional<std::string> FindConsoleManifestText(const std::filesystem::path& data_dir,
                                                   const std::filesystem::path& assets_dir,
                                                   const std::string& system) {
    if (system.empty()) {
        return std::nullopt;
    }
    std::vector<std::filesystem::path> roots;
    if (!data_dir.empty()) {
        roots.push_back(data_dir / "plugins-dev");
        roots.push_back(data_dir / "plugins-local");
        roots.push_back(data_dir / "plugins");
    }
    if (!assets_dir.empty()) {
        roots.push_back(assets_dir / "plugins");
    }
    for (const std::filesystem::path& root : roots) {
        std::vector<std::filesystem::path> dirs = ListDirectory(root);
        std::sort(dirs.begin(), dirs.end());
        for (const std::filesystem::path& dir : dirs) {
            const auto text = ReadTextFile(dir / "plugin.json");
            if (!text) {
                continue;
            }
            const auto parsed = ParseJson(*text);
            if (parsed && ManifestHasSystem(*parsed, system)) {
                return text;
            }
        }
    }
    return std::nullopt;
}

std::vector<std::pair<std::string, std::string>> ReadPairsList(const store::Settings& settings,
                                                               const std::string& list) {
    std::vector<std::pair<std::string, std::string>> out;
    for (const std::string& entry : settings.GetList(list)) {
        const std::size_t eq = entry.find('=');
        if (eq != std::string::npos && eq > 0) {
            out.emplace_back(entry.substr(0, eq), entry.substr(eq + 1));
        }
    }
    return out;
}

void WritePairsList(store::Settings& settings, const std::string& list,
                    const std::vector<std::pair<std::string, std::string>>& values) {
    std::vector<std::string> entries;
    entries.reserve(values.size());
    for (const auto& [key, value] : values) {
        entries.push_back(key + "=" + value);
    }
    if (entries.empty()) {
        settings.Remove(list);
    } else {
        settings.SetList(list, entries);
    }
}

void StorePairValue(store::Settings& settings, const std::string& list, const std::string& key,
                    const std::optional<std::string>& value) {
    auto values = ReadPairsList(settings, list);
    values.erase(std::remove_if(values.begin(), values.end(), [&](const auto& v) { return v.first == key; }),
                 values.end());
    if (value) {
        values.emplace_back(key, *value);
    }
    WritePairsList(settings, list, values);
}

class EngineSession final : public Session {
public:
    EngineSession(const Config& config, engine::Host& host) : config_(config), host_(host) {}
    ~EngineSession() override {
        DropFrame();
    }

    Status Open(const OpenRequest& request) override {
        Close();
        // What the last game's app sent after it was closed (its exit, a menu request) is not
        // for this one, even when it is the same game.
        host_.PollEvents();
        menu_requested_ = false;
        started_seen_ = false;
        schema_cached_ = false;
        stop_requested_ = false;
        request_ = request;
        error_.clear();
        frames_ = 0;
        resumed_ = false;
        resume_checked_ = false;
        cheats_sent_ = false;
        states_.clear();
        if (!request.engine) {
            return Fail("No engine was chosen for this game.");
        }
        core_id_ = request.engine->core_id.empty() ? request.system : request.engine->core_id;
        engine::LaunchRequest launch;
        launch.system = request.system;
        launch.game_id = request.game_id;
        launch.title = request.title;
        launch.content = request.content;
        launch.fullscreen = request.fullscreen;
        launch.cover = request.cover;
        launch.gpu_driver = request.gpu_driver;
        launch.gpu_driver_id = request.gpu_driver_id;
        launch.mods_dir = request.mods_dir;
        launch.mods_zip = request.mods_zip;
        launch.install = request.engine;
        launch.controlled = true;
        launch.setup = request.engine_setup;
        launch.settings = request.option_hints;
        for (const auto& [key, value] : StoredValues()) {
            Put(launch.settings, key, value);
        }
        if (const Status started = host_.Start(launch); !started) {
            // The host already said why; drop its event so it is not shown twice.
            host_.PollEvents();
            return Fail(started.error);
        }
        state_ = State::Running;
        cheats_ = request.allowed.cheats ? LoadGameCheats(CheatsFile(), request.content) : std::vector<Cheat>();
        return {};
    }

    void Close() override {
        if (state_ == State::Running || state_ == State::Paused) {
            stop_requested_ = true;
            engine::Control* control = Live();
            // The resume state, as a libretro session writes one when it closes.
            if (control != nullptr && control->Playing() && control->Has("states") && ResumeAllowed()) {
                if (const auto saved = control->SaveState(RESUME_SLOT); !saved) {
                    log::Warn("player", "the engine kept no resume state: {}", saved.error());
                }
            }
            if (host_.Running()) {
                host_.Stop();
            }
        }
        state_ = State::Closed;
        DropFrame();
    }

    void Pause() override {
        if (engine::Control* control = Live()) {
            control->Pause();
        }
        if (state_ == State::Running) {
            state_ = State::Paused;
        }
    }

    void Resume() override {
        DropFrame();
        if (engine::Control* control = Live()) {
            control->Resume();
        }
        if (state_ == State::Paused) {
            state_ = State::Running;
        }
    }

    void SetPad(int, const input::PadState&) override {}
    void SetPointer(float, float, bool) override {}

    void Advance(double seconds) override {
        for (const engine::Event& event : host_.PollEvents()) {
            Handle(event);
        }
        engine::Control* control = Live();
        if (control == nullptr) {
            return;
        }
        CacheSchemaIfReady(*control);
        if (!resume_checked_ && control->Playing()) {
            resume_checked_ = true;
            ReadStates(*control);
            if (request_.resume && ResumeAllowed() && control->Has("states") && states_.count(RESUME_SLOT) != 0) {
                resumed_ = control->LoadState(RESUME_SLOT).ok;
            }
        }
        if (!cheats_sent_ && control->Playing()) {
            cheats_sent_ = true;
            if (!cheats_.empty()) {
                SendCheats(*control);
            }
        }
        if (state_ == State::Running && control->Playing() && !control->Paused()) {
            const engine::Perf perf = control->GetPerf();
            frames_ += (perf.valid && perf.fps > 0 ? perf.fps : 60.0) * seconds;
        }
    }

    void Draw(gfx::Canvas& canvas, const gfx::Rect& area) override {
        canvas.FillRect(area, gfx::Color{0, 0, 0, 255});
        if (!frame_) {
            return;
        }
        // The paused frame, letterboxed, behind the menu.
        const float aspect = static_cast<float>(frame_.width) / static_cast<float>(std::max(1, frame_.height));
        float w = area.w, h = area.w / aspect;
        if (h > area.h) {
            h = area.h;
            w = area.h * aspect;
        }
        canvas.DrawImage({area.x + (area.w - w) / 2, area.y + (area.h - h) / 2, w, h}, frame_);
    }

    Status SaveState(int slot) override {
        if (!request_.allowed.save_states) {
            return Status::Fail("This console has no save states.");
        }
        engine::Control* control = Live();
        if (control == nullptr) {
            return Status::Fail("The engine is not running.");
        }
        auto saved = control->SaveState(EngineSlot(slot));
        if (!saved) {
            return saved.status();
        }
        states_.insert(EngineSlot(slot));
        WriteThumbnail(EngineSlot(slot), saved.value().thumbnail);
        return {};
    }

    Status LoadState(int slot) override {
        if (!request_.allowed.save_states) {
            return Status::Fail("This console has no save states.");
        }
        engine::Control* control = Live();
        return control != nullptr ? control->LoadState(EngineSlot(slot)) : Status::Fail("The engine is not running.");
    }

    bool HasState(int slot) const override {
        return states_.count(EngineSlot(slot)) != 0;
    }

    std::filesystem::path StateThumbnail(int slot) const override {
        const std::filesystem::path file = ThumbnailFile(EngineSlot(slot));
        return HasState(slot) && IsRegularFile(file) ? file : std::filesystem::path();
    }

    void SetFastForward(bool on) override {
        if (!request_.allowed.fast_forward) {
            return;
        }
        if (engine::Control* control = Live()) {
            const double factor =
                config_.settings ? config_.settings->GetNumber("player.fast_forward_speed", 3) : 3;
            control->SetSpeed(on, factor);
            fast_ = on;
        }
    }

    void SetRewind(bool on) override {
        if (!request_.allowed.rewind) {
            return;
        }
        if (engine::Control* control = Live()) {
            control->SetRewind(on);
        }
    }

    void Reset() override {
        if (engine::Control* control = Live()) {
            control->Reset(false);
        }
    }

    void FlushSaves() override {}

    std::vector<CoreOption> Options() const override {
        std::vector<CoreOption> out;
        const engine::Control* control = Live();
        if (control == nullptr || !control->Has("settings")) {
            return out;
        }
        CacheSchemaIfReady(*control);
        const auto values = control->Values();
        for (const engine::SettingDef& setting : control->Schema()) {
            CoreOption option;
            option.key = setting.key;
            option.label = setting.label;
            option.type = setting.type;
            option.applies = setting.applies;
            option.help = setting.help;
            option.default_value = NormalizeValue(setting, setting.default_value);
            option.value = option.default_value;
            for (const auto& [key, value] : values) {
                if (key == setting.key) {
                    option.value = NormalizeValue(setting, value);
                }
            }
            option.values = ValuesOf(setting);
            option.value_labels = LabelsOf(setting, option.values);
            if (option.values.empty()) {
                continue; // free text has no row in the options page
            }
            option.for_game = config_.settings != nullptr && HasGameValue(setting.key);
            out.push_back(std::move(option));
        }
        return out;
    }

    void SetOption(const std::string& key, const std::string& value) override {
        (void)ApplyOption(key, value, OptionScope::Console);
    }

    void SetOption(const std::string& key, const std::string& value, OptionScope scope) override {
        (void)ApplyOption(key, value, scope);
    }

    Result<std::string> ApplyOption(const std::string& key, const std::string& value, OptionScope scope) override {
        std::string normalized = value;
        engine::Control* control = Live();
        if (control != nullptr) {
            for (const engine::SettingDef& setting : control->Schema()) {
                if (setting.key == key) {
                    normalized = NormalizeValue(setting, value);
                    break;
                }
            }
        }
        if (config_.settings != nullptr) {
            if (scope == OptionScope::Game) {
                StorePairValue(*config_.settings, GameList(), key, normalized);
            } else {
                SetEngineOption(*config_.settings, core_id_, key, normalized);
                StorePairValue(*config_.settings, GameList(), key, std::nullopt);
            }
        }
        if (control == nullptr) {
            return Status::Fail("The engine is not running.");
        }
        return control->SetSetting(key, normalized);
    }

    void ClearGameOptions() override {
        if (config_.settings != nullptr) {
            config_.settings->Remove(GameList());
        }
        engine::Control* control = Live();
        if (control == nullptr || !control->Has("settings")) {
            return;
        }
        const auto console_values =
            config_.settings != nullptr ? ReadEngineOptions(*config_.settings, core_id_)
                                        : std::vector<std::pair<std::string, std::string>>{};
        const auto live_values = control->Values();
        for (const engine::SettingDef& setting : control->Schema()) {
            std::string target = NormalizeValue(setting, setting.default_value);
            for (const auto& [k, v] : console_values) {
                if (k == setting.key) {
                    target = NormalizeValue(setting, v);
                }
            }
            std::string current = NormalizeValue(setting, setting.default_value);
            for (const auto& [k, v] : live_values) {
                if (k == setting.key) {
                    current = NormalizeValue(setting, v);
                }
            }
            if (target != current) {
                (void)control->SetSetting(setting.key, target);
            }
        }
    }

    void SetVolume(float volume) override {
        engine::Control* control = Live();
        if (control == nullptr) {
            return;
        }
        const int percent = static_cast<int>(std::lround(std::clamp(volume, 0.0f, 1.0f) * 100));
        if (control->Has("volume")) {
            control->SetVolume(percent, percent == 0);
        } else if (HasSetting(*control, "audio.volume")) {
            (void)control->SetSetting("audio.volume", std::to_string(percent));
        }
    }

    std::vector<Cheat> Cheats() const override {
        return cheats_;
    }

    Status SetCheats(std::vector<Cheat> cheats) override {
        engine::Control* control = Live();
        if (!request_.allowed.cheats || control == nullptr || !control->Has("cheats")) {
            return Status::Fail("This game has no cheats.");
        }
        if (request_.hardcore) {
            return Status::Fail("Hardcore mode is on: cheats are off.");
        }
        if (const Status tidy = TidyCheats(cheats); !tidy) {
            return tidy;
        }
        const Status written = WriteCheats(CheatsFile(), cheats);
        cheats_ = std::move(cheats);
        SendCheats(*control);
        return written;
    }

    Snapshot GetSnapshot() const override {
        Snapshot snapshot;
        snapshot.state = state_;
        snapshot.error = error_;
        snapshot.core_name = core_id_;
        snapshot.game_id = request_.game_id;
        snapshot.external = true;
        snapshot.can_picture = false;
        snapshot.frames = static_cast<std::uint64_t>(frames_);
        snapshot.fast_forward = fast_;
        snapshot.resumed = resumed_;
        const engine::Control* control = Live();
        const Allowed& allowed = request_.allowed;
        snapshot.can_save_states = allowed.save_states && control != nullptr && control->Has("states");
        snapshot.can_rewind = allowed.rewind && control != nullptr && control->Has("rewind");
        snapshot.can_pause = control != nullptr && (control->Has("pause") || control->Has("menu"));
        snapshot.can_fast_forward = allowed.fast_forward && control != nullptr && control->Has("fast_forward");
        snapshot.can_reset = control != nullptr && control->Has("reset");
        snapshot.can_options = control != nullptr && control->Has("settings");
        snapshot.can_volume = control != nullptr && (control->Has("volume") || HasSetting(*control, "audio.volume"));
        snapshot.can_cheats = allowed.cheats && control != nullptr && control->Has("cheats");
        snapshot.cheats_off = snapshot.can_cheats && request_.hardcore ? "Hardcore mode is on: cheats are off." : "";
        snapshot.cheats_active = snapshot.can_cheats && !request_.hardcore ? static_cast<int>(std::count_if(
            cheats_.begin(), cheats_.end(), [](const Cheat& cheat) { return cheat.enabled; })) : 0;
        if (control != nullptr) {
            snapshot.engine_loading = state_ == State::Running && !control->Playing();
            snapshot.loading = control->GetLoading();
            const engine::Perf perf = control->GetPerf();
            snapshot.measured_fps = perf.fps;
            snapshot.core_fps = perf.target_fps > 0 ? perf.target_fps : 60.0;
        } else if (state_ == State::Running) {
            snapshot.engine_loading = true;
        }
        snapshot.frame_width = frame_.width;
        snapshot.frame_height = frame_.height;
        if (frame_.height > 0) {
            snapshot.aspect = static_cast<float>(frame_.width) / static_cast<float>(frame_.height);
        }
        return snapshot;
    }

    bool TakeMenuRequest() override {
        const bool requested = menu_requested_;
        menu_requested_ = false;
        return requested;
    }

private:
    Status Fail(std::string message) {
        state_ = State::Failed;
        error_ = message;
        return Status::Fail(std::move(message));
    }

    engine::Control* Live() const {
        return state_ == State::Closed || state_ == State::Failed ? nullptr : host_.Control();
    }

    void CacheSchemaIfReady(const engine::Control& control) const {
        if (schema_cached_ || !control.Has("settings")) {
            return;
        }
        const std::vector<engine::SettingDef> schema = control.Schema();
        if (schema.empty()) {
            return;
        }
        schema_cached_ = true;
        SaveEngineSchema(config_.data_dir, core_id_, schema);
    }

    void Handle(const engine::Event& event) {
        using Type = engine::Event::Type;
        if (event.game_id != request_.game_id) {
            return;
        }
        if (event.type == Type::Started) {
            started_seen_ = true;
            return;
        }
        if (!started_seen_) {
            return; // ignore stale events queued before this session's Start()
        }
        switch (event.type) {
        case Type::Failed:
            error_ = event.message;
            log::Warn("player", "{}: {}", request_.game_id, event.message);
            break;
        case Type::Exited:
            if (!error_.empty()) {
                state_ = State::Failed;
            } else if (!stop_requested_ && event.exit_code != 0) {
                error_ = "The engine stopped unexpectedly.";
                log::Warn("player", "{}: engine exited unexpectedly (code {})", request_.game_id, event.exit_code);
                state_ = State::Failed;
            } else {
                state_ = State::Closed;
            }
            DropFrame();
            break;
        case Type::MenuRequested:
            if (engine::Control* control = host_.Control()) {
                if (auto picture = control->TakeMenuRequest()) {
                    ShowFrame(*picture);
                }
            }
            if (state_ == State::Running) {
                state_ = State::Paused;
            }
            menu_requested_ = true;
            break;
        case Type::Resumed:
            if (state_ == State::Paused) {
                state_ = State::Running;
            }
            break;
        default:
            break;
        }
    }

    std::filesystem::path CheatsFile() const {
        return CheatFile(config_.data_dir, request_.system, request_.game_id);
    }

    // The whole list, as set_cheats takes it; none in hardcore.
    void SendCheats(engine::Control& control) const {
        std::vector<engine::CheatCode> codes;
        for (const Cheat& cheat : request_.hardcore ? std::vector<Cheat>() : cheats_) {
            codes.push_back({cheat.code, cheat.enabled, cheat.name});
        }
        control.SetCheats(codes);
    }

    void ReadStates(engine::Control& control) {
        states_.clear();
        if (!control.Has("states")) {
            return;
        }
        const auto listed = control.ListStates();
        if (!listed) {
            return;
        }
        for (const engine::StateInfo& state : listed.value()) {
            states_.insert(state.slot);
            if (state.slot != RESUME_SLOT) {
                WriteThumbnail(state.slot, state.thumbnail);
            }
        }
    }

    std::filesystem::path ThumbnailFile(int engine_slot) const {
        return config_.data_dir / "states" / "engines" / PathFromUtf8(core_id_) / PathFromUtf8(request_.game_id) /
               PathFromUtf8(std::format("slot{}.png", engine_slot));
    }

    void WriteThumbnail(int engine_slot, const engine::Picture& picture) const {
        const std::filesystem::path file = ThumbnailFile(engine_slot);
        std::error_code ec;
        if (picture.Empty()) {
            std::filesystem::remove(file, ec);
            return;
        }
        std::filesystem::create_directories(file.parent_path(), ec);
        WriteFileAtomic(file, std::string_view(reinterpret_cast<const char*>(picture.png.data()), picture.png.size()));
    }

    void ShowFrame(const engine::Picture& picture) {
        DropFrame();
        if (picture.Empty() || config_.device == nullptr) {
            return;
        }
        auto image = gfx::DecodeImage(picture.png.data(), picture.png.size());
        if (!image) {
            log::Warn("player", "the engine's paused frame could not be read");
            return;
        }
        frame_ = config_.device->CreateTexture(image->width, image->height, gfx::PixelFormat::Rgba8,
                                               image->rgba.data());
    }

    void DropFrame() {
        if (frame_ && config_.device != nullptr) {
            config_.device->DestroyTexture(frame_);
        }
        frame_ = {};
    }

    bool ResumeAllowed() const {
        return request_.allowed.save_states &&
               (config_.settings == nullptr || config_.settings->GetBool("player.resume", true));
    }

    static bool HasSetting(const engine::Control& control, const std::string& key) {
        const auto schema = control.Schema();
        return std::any_of(schema.begin(), schema.end(), [&](const engine::SettingDef& s) { return s.key == key; });
    }

    static std::string NormalizeValue(const engine::SettingDef& setting, const std::string& value) {
        if (setting.type == "toggle") {
            std::string lower;
            lower.reserve(value.size());
            for (const char c : value) {
                lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
            }
            return (lower == "true" || lower == "1" || lower == "on" || lower == "yes") ? "true" : "false";
        }
        return value;
    }

    static std::vector<std::string> ValuesOf(const engine::SettingDef& setting) {
        std::vector<std::string> values;
        if (setting.type == "toggle") {
            return {"false", "true"};
        }
        if (setting.type == "choice") {
            for (const auto& choice : setting.choices) {
                values.push_back(choice.first);
            }
        } else if (setting.type == "range" && setting.step > 0 && setting.max >= setting.min) {
            for (double v = setting.min; v <= setting.max + 1e-9 && values.size() < MAX_RANGE_VALUES; v += setting.step) {
                values.push_back(v == std::floor(v) ? std::to_string(static_cast<long long>(v)) : std::format("{}", v));
            }
        }
        return values;
    }

    static std::vector<std::string> LabelsOf(const engine::SettingDef& setting, const std::vector<std::string>& values) {
        if (setting.type == "toggle") {
            return {"Off", "On"};
        }
        if (setting.type == "choice") {
            std::vector<std::string> labels;
            labels.reserve(setting.choices.size());
            for (const auto& choice : setting.choices) {
                labels.push_back(choice.second.empty() ? choice.first : choice.second);
            }
            return labels;
        }
        return values;
    }

    static void Put(std::vector<std::pair<std::string, std::string>>& values, const std::string& key,
                    const std::string& value) {
        for (auto& existing : values) {
            if (existing.first == key) {
                existing.second = value;
                return;
            }
        }
        values.emplace_back(key, value);
    }

    // The user's values are kept per engine and per game as lists of "key=value".
    std::string ConsoleList() const {
        return EngineOptionsKey(core_id_);
    }
    std::string GameList() const {
        return "engine_game_options." + request_.system + "." + request_.game_id;
    }

    bool HasGameValue(const std::string& key) const {
        const auto values = ReadPairsList(*config_.settings, GameList());
        return std::any_of(values.begin(), values.end(), [&](const auto& v) { return v.first == key; });
    }

    // The console's values, then this game's over them.
    std::vector<std::pair<std::string, std::string>> StoredValues() const {
        std::vector<std::pair<std::string, std::string>> out;
        if (config_.settings == nullptr) {
            return out;
        }
        for (const std::string& list : {ConsoleList(), GameList()}) {
            for (const auto& [key, value] : ReadPairsList(*config_.settings, list)) {
                Put(out, key, value);
            }
        }
        return out;
    }

    Config config_;
    engine::Host& host_;
    OpenRequest request_;
    std::string core_id_;
    State state_ = State::Closed;
    std::string error_;
    double frames_ = 0;
    bool fast_ = false;
    bool resumed_ = false;
    bool resume_checked_ = false;
    bool menu_requested_ = false;
    bool started_seen_ = false;
    bool stop_requested_ = false;
    mutable bool schema_cached_ = false;
    bool cheats_sent_ = false;
    std::vector<Cheat> cheats_;
    std::set<int> states_; // the engine's slots that hold a state
    gfx::Texture frame_;
};

} // namespace

std::filesystem::path EngineSchemaPath(const std::filesystem::path& data_dir, const std::string& core_id) {
    return data_dir / "engine_schemas" / PathFromUtf8(SafeCoreFileName(core_id) + ".json");
}

std::string WriteEngineSchema(const std::vector<engine::SettingDef>& schema) {
    std::vector<JsonValue> items;
    items.reserve(schema.size());
    for (const engine::SettingDef& setting : schema) {
        if (setting.key.empty() || setting.type.empty()) {
            continue;
        }
        std::vector<std::pair<std::string, JsonValue>> members;
        members.emplace_back("key", JsonString(setting.key));
        members.emplace_back("label", JsonString(setting.label.empty() ? setting.key : setting.label));
        if (!setting.help.empty()) {
            members.emplace_back("help", JsonString(setting.help));
        }
        members.emplace_back("type", JsonString(setting.type));
        if (!setting.group.empty()) {
            members.emplace_back("group", JsonString(setting.group));
        }
        if (!setting.applies.empty()) {
            members.emplace_back("applies", JsonString(setting.applies));
        }
        if (setting.type == "toggle") {
            members.emplace_back("default", JsonBool(setting.default_value == "true" || setting.default_value == "1" ||
                                                     setting.default_value == "on"));
        } else if (setting.type == "range") {
            members.emplace_back("min", JsonNumber(setting.min));
            members.emplace_back("max", JsonNumber(setting.max));
            members.emplace_back("step", JsonNumber(setting.step));
            if (!setting.default_value.empty()) {
                members.emplace_back("default", JsonNumber(std::strtod(setting.default_value.c_str(), nullptr)));
            }
        } else {
            if (!setting.default_value.empty()) {
                members.emplace_back("default", JsonString(setting.default_value));
            }
            if (setting.type == "choice" && !setting.choices.empty()) {
                std::vector<JsonValue> choices;
                choices.reserve(setting.choices.size());
                for (const auto& [value, label] : setting.choices) {
                    choices.push_back(JsonArray({JsonString(value), JsonString(label.empty() ? value : label)}));
                }
                members.emplace_back("choices", JsonArray(std::move(choices)));
            }
        }
        items.push_back(JsonObject(std::move(members)));
    }
    return WriteJson(JsonObject({{"settings", JsonArray(std::move(items))}}));
}

std::vector<engine::SettingDef> ParseEngineSchema(std::string_view text) {
    std::vector<engine::SettingDef> out;
    const auto parsed = ParseJson(text);
    if (!parsed) {
        return out;
    }
    const JsonValue* list = nullptr;
    if (parsed->kind == JsonValue::Kind::Array) {
        list = &*parsed;
    } else if (parsed->kind == JsonValue::Kind::Object) {
        list = parsed->Find("settings");
    }
    if (list == nullptr || list->kind != JsonValue::Kind::Array) {
        return out;
    }
    std::set<std::string> seen;
    for (const JsonValue& item : list->items) {
        if (auto def = ParseOneSchemaSetting(item); def && seen.insert(def->key).second) {
            out.push_back(std::move(*def));
        }
    }
    return out;
}

bool SaveEngineSchema(const std::filesystem::path& data_dir, const std::string& core_id,
                      const std::vector<engine::SettingDef>& schema) {
    if (data_dir.empty() || core_id.empty() || schema.empty()) {
        return false;
    }
    const std::filesystem::path file = EngineSchemaPath(data_dir, core_id);
    const std::string text = WriteEngineSchema(schema);
    if (ReadTextFile(file).value_or("") == text) {
        return true;
    }
    std::error_code ec;
    std::filesystem::create_directories(file.parent_path(), ec);
    return WriteFileAtomic(file, text);
}

std::vector<engine::SettingDef> LoadEngineSchema(const std::filesystem::path& data_dir, const std::string& core_id) {
    if (data_dir.empty() || core_id.empty()) {
        return {};
    }
    const auto text = ReadTextFile(EngineSchemaPath(data_dir, core_id));
    return text ? ParseEngineSchema(*text) : std::vector<engine::SettingDef>{};
}

std::vector<engine::SettingDef> ParseManifestEngineSettings(std::string_view manifest_json, std::string_view system) {
    std::vector<engine::SettingDef> out;
    const auto parsed = ParseJson(manifest_json);
    if (!parsed || parsed->kind != JsonValue::Kind::Object) {
        return out;
    }
    if (!system.empty()) {
        if (const JsonValue* systems = parsed->Find("systems");
            systems != nullptr && systems->kind == JsonValue::Kind::Array && !ManifestHasSystem(*parsed, system)) {
            return out;
        }
    }
    const JsonValue* settings = parsed->Find("settings");
    if (settings == nullptr || settings->kind != JsonValue::Kind::Array) {
        return out;
    }
    std::set<std::string> seen;
    for (const JsonValue& item : settings->items) {
        if (item.kind != JsonValue::Kind::Object) {
            continue;
        }
        if (!system.empty()) {
            if (const JsonValue* only = item.Find("systems");
                only != nullptr && only->kind == JsonValue::Kind::Array && !only->items.empty()) {
                const bool match = std::any_of(only->items.begin(), only->items.end(),
                                               [&](const JsonValue& s) { return s.string == system; });
                if (!match) {
                    continue;
                }
            }
        }
        const JsonValue* apply = item.Find("apply");
        if (apply == nullptr || apply->kind != JsonValue::Kind::Object) {
            continue;
        }
        std::string native_key = apply->String("native_setting");
        if (native_key.empty()) {
            native_key = apply->String("engine_setting");
        }
        if (native_key.empty() || !seen.insert(native_key).second) {
            continue;
        }
        engine::SettingDef def;
        def.key = std::move(native_key);
        def.type = item.String("type");
        if (def.type.empty()) {
            continue;
        }
        def.label = item.String("label");
        def.help = item.String("help");
        def.group = item.String("section");
        if (def.group.empty()) {
            def.group = item.String("group");
        }
        if (const std::string applies = item.String("applies"); !applies.empty()) {
            def.applies = applies;
        }
        def.min = NumberField(item, "min", 0);
        def.max = NumberField(item, "max", 0);
        def.step = NumberField(item, "step", 1);
        if (const JsonValue* fallback = item.Find("default")) {
            def.default_value = ScalarText(*fallback);
        }
        if (const JsonValue* choices = item.Find("choices");
            choices != nullptr && choices->kind == JsonValue::Kind::Array) {
            for (const JsonValue& choice : choices->items) {
                if (choice.kind == JsonValue::Kind::Object) {
                    const JsonValue* val_node = choice.Find("value");
                    const std::string val = val_node != nullptr ? ScalarText(*val_node) : std::string();
                    const std::string lbl = choice.String("label");
                    if (!val.empty() || !lbl.empty()) {
                        def.choices.emplace_back(val, lbl.empty() ? val : lbl);
                    }
                } else if (choice.kind == JsonValue::Kind::Array && !choice.items.empty()) {
                    const std::string val = ScalarText(choice.items[0]);
                    const std::string lbl = choice.items.size() > 1 ? ScalarText(choice.items[1]) : val;
                    def.choices.emplace_back(val, lbl);
                }
            }
        }
        ApplyKnownEngineSettingFallback(def, item.String("key"));
        if (SettingRenderable(def)) {
            out.push_back(std::move(def));
        }
    }
    return out;
}

std::vector<engine::SettingDef> LoadManifestEngineSettings(const std::filesystem::path& data_dir,
                                                           const std::filesystem::path& assets_dir,
                                                           const std::string& system) {
    const auto text = FindConsoleManifestText(data_dir, assets_dir, system);
    return text ? ParseManifestEngineSettings(*text, system) : std::vector<engine::SettingDef>{};
}

std::string FindManifestEngineCoreId(const std::filesystem::path& data_dir, const std::filesystem::path& assets_dir,
                                     const std::string& system, std::string_view platform_key) {
    const auto text = FindConsoleManifestText(data_dir, assets_dir, system);
    const auto parsed = text ? ParseJson(*text) : std::nullopt;
    if (!parsed || parsed->kind != JsonValue::Kind::Object) {
        return system;
    }
    const JsonValue* components = parsed->Find("components");
    if (components == nullptr || components->kind != JsonValue::Kind::Array) {
        return system;
    }
    const bool is_android = platform_key.starts_with("android");
    for (const JsonValue& comp : components->items) {
        const std::string type = comp.String("type");
        if (type != "engine" && type != "engine-app") {
            continue;
        }
        if (type == "engine" && !is_android) {
            if (const JsonValue* execs = comp.Find("executable");
                execs != nullptr && execs->kind == JsonValue::Kind::Object) {
                const std::string rel = execs->String(platform_key);
                if (!rel.empty()) {
                    const std::string stem = PathToUtf8(PathFromUtf8(rel).stem());
                    if (!stem.empty()) {
                        return stem;
                    }
                }
            }
        }
        if (const std::string id = comp.String("id"); !id.empty()) {
            return id;
        }
    }
    return system;
}

std::vector<engine::SettingDef> MergeEngineSchemas(const std::vector<engine::SettingDef>& cached_schema,
                                                   const std::vector<engine::SettingDef>& manifest_settings) {
    std::vector<engine::SettingDef> out;
    std::set<std::string> seen;
    for (engine::SettingDef setting : cached_schema) {
        if (!SettingRenderable(setting) || !seen.insert(setting.key).second) {
            continue;
        }
        for (const engine::SettingDef& fallback : manifest_settings) {
            if (fallback.key != setting.key) {
                continue;
            }
            if (setting.group.empty() && !fallback.group.empty()) {
                setting.group = fallback.group;
            }
            if (setting.help.empty() && !fallback.help.empty()) {
                setting.help = fallback.help;
            }
            if ((setting.label.empty() || setting.label == setting.key) && !fallback.label.empty()) {
                setting.label = fallback.label;
            }
            break;
        }
        out.push_back(std::move(setting));
    }
    for (const engine::SettingDef& setting : manifest_settings) {
        if (SettingRenderable(setting) && seen.insert(setting.key).second) {
            out.push_back(setting);
        }
    }
    return out;
}

std::string EngineOptionsKey(const std::string& core_id) {
    return "engine_options." + core_id;
}

std::vector<std::pair<std::string, std::string>> ReadEngineOptions(const store::Settings& settings,
                                                                   const std::string& core_id) {
    return core_id.empty() ? std::vector<std::pair<std::string, std::string>>{}
                           : ReadPairsList(settings, EngineOptionsKey(core_id));
}

std::optional<std::string> GetEngineOption(const store::Settings& settings, const std::string& core_id,
                                           const std::string& key) {
    std::optional<std::string> found;
    for (const auto& [k, v] : ReadEngineOptions(settings, core_id)) {
        if (k == key) {
            found = v;
        }
    }
    return found;
}

void SetEngineOption(store::Settings& settings, const std::string& core_id, const std::string& key,
                     const std::string& value) {
    if (core_id.empty() || key.empty()) {
        return;
    }
    StorePairValue(settings, EngineOptionsKey(core_id), key, value);
}

void ClearEngineOption(store::Settings& settings, const std::string& core_id, const std::string& key) {
    if (core_id.empty() || key.empty()) {
        return;
    }
    StorePairValue(settings, EngineOptionsKey(core_id), key, std::nullopt);
}

void ClearAllEngineOptions(store::Settings& settings, const std::string& core_id) {
    if (core_id.empty()) {
        return;
    }
    settings.Remove(EngineOptionsKey(core_id));
}

std::unique_ptr<Session> CreateEngineSession(const Config& config, engine::Host& host) {
    return std::make_unique<EngineSession>(config, host);
}

} // namespace den::player
