// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>

#include "den/app/app.h"
#include "den/app/registry.h"
#include "den/base/files.h"
#include "core_options.h"
#include "den/base/json.h"
#include "den/app/game_prefs.h"

namespace den::app {

const system::Key<int> SCREEN_SIZE_KEY{
    "player.screen_size", 0, {.label = "Screen size", .section = "Player", .per_console = true, .per_game = true}};
const system::Key<std::string> GAME_CORE_KEY{"player.core", "", {.label = "Core", .section = "Player", .per_game = true}};
const system::Key<std::string> GAME_CORE_PROMPTED_KEY{
    "player.core.prompted", "", {.label = "Declined core prompts", .section = "Player", .per_game = true}};
const system::Key<std::string> ENGINE_SCREEN_KEY{
    "engine.screen",
    "app",
    {.label = "Screen",
     .section = "Engine",
     .options = {"app", "fullscreen", "window"},
     .per_console = true,
     .per_game = true}};

namespace {

std::filesystem::path OptionsFile(const std::string& core_id) {
    return Svc().data_dir / "cache" / "core_options" / KnownOptionsFileName(core_id);
}

std::string TextOf(const JsonValue& value) {
    return value.kind == JsonValue::Kind::String ? value.string : std::string();
}

void NoteOptions(const std::string& core_id, const std::vector<player::CoreOption>& options) {
    // The value in effect is the global one here: per-game values are applied afterwards.
    std::vector<KnownOption> known;
    for (const player::CoreOption& option : options) {
        if (option.key == "emuden_renderer" || option.values.empty()) {
            continue;
        }
        KnownOption item;
        item.key = option.key;
        item.label = option.label;
        item.fallback = option.default_value.empty() ? option.value : option.default_value;
        item.values = option.values;
        item.category = option.category;
        item.help = option.help;
        item.value_labels = option.value_labels;
        known.push_back(std::move(item));
    }
    if (known.empty()) {
        return;
    }
    const std::string text = WriteKnownOptions(known);
    const std::filesystem::path file = OptionsFile(core_id);
    if (ReadTextFile(file).value_or("") != text) {
        std::error_code ec;
        std::filesystem::create_directories(file.parent_path(), ec);
        WriteFileAtomic(file, text);
    }
}

// Once per session: notes what options the core has, then puts the game's and the console's
// own values over the global ones without storing them as global.
void ApplyGameOptions() {
    static std::string handled;
    Services& svc = Svc();
    if (!svc.player || !system::HasStore()) {
        return;
    }
    const player::Snapshot snapshot = svc.player->GetSnapshot();
    if (snapshot.state != player::State::Running && snapshot.state != player::State::Paused) {
        handled.clear();
        return;
    }
    if (snapshot.game_id == handled) {
        return;
    }
    handled = snapshot.game_id;
    const auto game = svc.library->Find(snapshot.game_id);
    const auto core = game ? CoreForGame(*game) : std::nullopt;
    if (!core) {
        return;
    }
    const std::vector<player::CoreOption> options = svc.player->Options();
    NoteOptions(core->id, options);
    const system::Scope scope = ScopeOf(*game);
    for (const player::CoreOption& option : options) {
        const std::string key = OptionKey(core->id, option.key);
        if (system::Store().Source(key, scope) < system::Layer::Console) {
            continue;
        }
        const std::string value = TextOf(system::Store().Resolve(key, scope));
        if (value.empty() || value == option.value ||
            std::find(option.values.begin(), option.values.end(), value) == option.values.end()) {
            continue;
        }
        const std::string global = GlobalOptionKey(snapshot.core_name, option.key);
        const bool had = svc.settings->Has(global);
        const std::string before = svc.settings->GetString(global);
        svc.player->SetOption(option.key, value);
        if (had) {
            svc.settings->SetString(global, before);
        } else {
            svc.settings->Remove(global);
        }
    }
}

std::optional<plugins::CoreInfo> FindCoreWithRetiredRedirect(const std::vector<plugins::CoreInfo>& cores,
                                                             std::string_view wanted) {
    for (const plugins::CoreInfo& other : cores) {
        if (other.id == wanted) {
            return other;
        }
    }
    // Standalone FullDex and GBA DS were consolidated into DenPocket.
    if (wanted == "fulldex" || wanted == "gbads") {
        for (const plugins::CoreInfo& other : cores) {
            if (other.id == "denpocket") {
                return other;
            }
        }
    }
    return std::nullopt;
}

} // namespace

// The game is one a core lists by the code its ROM holds (a GBA game's at 0xAC, a DS game's
// at 0x0C, a 3DS title ID at 0x108, or a GB/GBC title at 0x134). Only loose files: a zipped
// ROM keeps the console's core.
bool CoreListsGame(const plugins::GameMatch& games, const library::Entry& game) {
    if (!game.archive_member.empty()) {
        return false;
    }
    return games.MatchesFile(PathFromUtf8(game.path));
}

system::Scope ScopeOf(const library::Entry& game) {
    return system::Scope::Game(game.system, game.id);
}

std::vector<plugins::CoreInfo> SuggestedCoresForGame(const library::Entry& game) {
    Services& svc = Svc();
    const auto fallback = svc.plugins->CoreFor(game.system);
    const std::string default_id = fallback ? fallback->id : std::string();
    std::vector<plugins::CoreInfo> out;
    for (plugins::CoreInfo& candidate : svc.plugins->CoresFor(game.system)) {
        if (candidate.id == default_id) {
            continue;
        }
        if (CoreListsGame(candidate.games, game)) {
            out.push_back(std::move(candidate));
        }
    }
    return out;
}

bool CorePromptDeclined(const library::Entry& game, const std::string& core_id) {
    if (!system::HasStore() || core_id.empty()) {
        return false;
    }
    const std::string list = system::Store().Get(GAME_CORE_PROMPTED_KEY, ScopeOf(game));
    std::size_t pos = 0;
    while (pos < list.size()) {
        const std::size_t comma = list.find(',', pos);
        const std::string token = list.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
        if (token == core_id) {
            return true;
        }
        if (comma == std::string::npos) {
            break;
        }
        pos = comma + 1;
    }
    return false;
}

void MarkCorePromptDeclined(const library::Entry& game, const std::vector<std::string>& core_ids) {
    if (!system::HasStore() || core_ids.empty()) {
        return;
    }
    const system::Scope scope = ScopeOf(game);
    std::string list = system::Store().Get(GAME_CORE_PROMPTED_KEY, scope);
    for (const std::string& id : core_ids) {
        if (id.empty() || CorePromptDeclined(game, id)) {
            continue;
        }
        if (!list.empty()) {
            list.push_back(',');
        }
        list += id;
    }
    system::Store().Set(GAME_CORE_PROMPTED_KEY, list, scope);
}

std::optional<plugins::CoreInfo> MatchedCoreForGame(const library::Entry& game) {
    Services& svc = Svc();
    const std::string wanted =
        system::HasStore() ? system::Store().Get(GAME_CORE_KEY, ScopeOf(game)) : std::string();
    const std::vector<plugins::CoreInfo> cores = svc.plugins->CoresFor(game.system);
    if (!wanted.empty()) {
        return FindCoreWithRetiredRedirect(cores, wanted);
    }
    for (const plugins::CoreInfo& other : cores) {
        if (CoreListsGame(other.games, game)) {
            return other;
        }
    }
    return std::nullopt;
}

std::optional<plugins::CoreInfo> CoreForGame(const library::Entry& game, const std::string& forced) {
    Services& svc = Svc();
    std::optional<plugins::CoreInfo> core = svc.plugins->CoreFor(game.system);
    const std::string wanted = !forced.empty()       ? forced
                               : system::HasStore() ? system::Store().Get(GAME_CORE_KEY, ScopeOf(game))
                                                    : std::string();
    if (!wanted.empty()) {
        // Always honor an explicit per-game (or forced) core selection, even if not installed yet,
        // so Details, Game Settings and Launch respect it instead of silently falling back to the
        // console's default core.
        if (auto resolved = FindCoreWithRetiredRedirect(svc.plugins->CoresFor(game.system), wanted)) {
            core = std::move(resolved);
        }
    }
    if (!system::HasStore()) {
        return core;
    }
    const system::Scope scope = ScopeOf(game);
    if (core) {
        // Before the core loads, for options that are read only then.
        for (const KnownOption& option : KnownOptions(core->id)) {
            const std::string key = OptionKey(core->id, option.key);
            if (system::Store().Source(key, scope) >= system::Layer::Console) {
                core->option_hints.emplace_back(option.key, TextOf(system::Store().Resolve(key, scope)));
            }
        }
    }
    return core;
}

bool GameHasOwnCore(const library::Entry& game) {
    return system::HasStore() && !system::Store().Get(GAME_CORE_KEY, ScopeOf(game)).empty();
}

int ScreenSizeFor(const library::Entry& game) {
    return system::HasStore() ? system::Store().Get(SCREEN_SIZE_KEY, ScopeOf(game))
                              : static_cast<int>(Svc().settings->GetNumber(SCREEN_SIZE_KEY.name(), 0));
}

bool EngineFullscreenFor(const library::Entry& game, bool app_fullscreen) {
    const std::string screen =
        system::HasStore() ? system::Store().Get(ENGINE_SCREEN_KEY, ScopeOf(game)) : std::string("app");
    return screen == "fullscreen" || (screen != "window" && app_fullscreen);
}

std::vector<KnownOption> KnownOptions(const std::string& core_id) {
    const auto text = ReadTextFile(OptionsFile(core_id));
    return text ? ParseKnownOptions(*text) : std::vector<KnownOption>{};
}

std::vector<KnownOption> KnownOptionsFor(const plugins::CoreInfo& core) {
    std::vector<KnownOption> known = KnownOptions(core.id);
    if (!known.empty() || core.runner != plugins::Runner::Core || !core.Ready() || core.library.empty()) {
        return known;
    }
    // Probe the installed libretro core once so Engine Settings and Game Settings can display
    // its options (including categories, descriptions and labels) even before the first launch.
    if (Svc().player) {
        const player::Snapshot snap = Svc().player->GetSnapshot();
        if (snap.state == player::State::Running || snap.state == player::State::Paused) {
            return known;
        }
    }
    const std::vector<player::CoreOption> probed =
        player::ProbeCoreOptions(core.library, core.system_dir, Svc().data_dir / "saves");
    if (!probed.empty()) {
        NoteOptions(core.id, probed);
        known = KnownOptions(core.id);
    }
    return known;
}

DEN_REGISTER_FRAME(ApplyGameOptions);

} // namespace den::app
