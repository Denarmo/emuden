// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "den/app/boot.h"
#include "den/app/games.h"
#include "den/app/strings.h"
#include "den/app/app.h"
#include "den/base/files.h"
#include "den/base/log.h"
#include "den/app/engine_setup.h"
#include "den/app/game_prefs.h"
#include "den/app/launch.h"
#include "den/app/player_hooks.h"
#include "den/system/gpu_drivers.h"

namespace den::app {

namespace {

// Games that run outside the app (Switch 2).
void StartInEngine(const library::Entry& game) {
    Services& svc = Svc();
    if (!svc.engine->Available(game.system)) {
        const std::string reason = svc.engine->UnavailableReason(game.system);
        svc.stage->Confirm(TrF("launch.engine_missing_title", SystemName(game.system)),
                           reason.empty() ? Tr("launch.engine_missing") : reason, Tr("common.ok"), [] {},
                           Tr("common.close"));
        return;
    }
    if (svc.engine->Running()) {
        svc.stage->Toast(Tr("launch.engine_running"));
        return;
    }
    engine::LaunchRequest request;
    request.system = game.system;
    request.game_id = game.id;
    request.title = game.name;
    request.content = PathFromUtf8(game.path);
    request.fullscreen = EngineFullscreenFor(game, svc.window->Fullscreen());
    if (const auto driver = system::ResolveDriver(
            svc.data_dir, system::Store(), system::Scope::Game(game.system, game.id))) {
        request.gpu_driver = driver->zip_path;
        request.gpu_driver_id = driver->id;
    }
    BootGame(game, BootRunner::Engine, [request, name = game.name, system = game.system] {
        log::Info("launch", "engine: {} ({})", name, system);
        if (const Status started = Svc().engine->Start(request); !started) {
            Svc().stage->Toast(started.error.empty() ? Tr("launch.failed") : started.error, 6.0f);
        }
    });
}

// ROMs: the player screen opens the session for the entry.
void StartInPlayer(const library::Entry& game, const plugins::CoreInfo& core, bool restart, const ui::Params& extra) {
    Services& svc = Svc();
    if (!svc.stage->HasRoute("player")) {
        svc.stage->Toast(Tr("launch.no_player"));
        return;
    }
    log::Info("launch", "player: {} ({})", game.name, game.system);
    ui::Params params = extra;
    params["id"] = game.id;
    if (restart) {
        params["resume"] = "0";
    }
    // An engine app that takes the display is handed the boot screen's picture.
    const bool app = core.runner == plugins::Runner::Engine && !EngineInstallFor(core).package.empty();
    if (BootGame(game, app ? BootRunner::PlayerApp : BootRunner::Player,
                 [params] { Svc().stage->Push("player", params); })) {
        for (const PlayerHooks& hooks : AllPlayerHooks()) {
            if (hooks.asked) {
                hooks.asked(game, core, params);
            }
        }
    }
}

void StartRom(const library::Entry& game, bool restart, const ui::Params& extra) {
    Services& svc = Svc();
    const std::string forced = extra.count("core") ? extra.at("core") : std::string();
    const auto core = CoreForGame(game, forced);
    const std::string console = SystemName(game.system);
    if (!core) {
        svc.stage->Toast(TrF("launch.no_core", console), 5.0f);
        return;
    }
    const auto display_name = [](const plugins::CoreInfo& c) { return c.name.empty() ? c.id : c.name; };
    const auto install_and_play = [game, restart](const std::string& core_id) {
        ui::Params params{{"system", game.system}, {"id", game.id}, {"restart", restart ? "1" : "0"}};
        if (!core_id.empty()) {
            params["core"] = core_id;
        }
        Svc().stage->Push("install", std::move(params));
    };
    const auto launch_or_install = [game, console, restart, extra, display_name, install_and_play](
                                       const plugins::CoreInfo& chosen) {
        if (!chosen.Ready()) {
            const std::string name = display_name(chosen);
            Svc().stage->Confirm(Tr("core.needed_title"), TrF("core.needed_message", console, name),
                                 Tr("core.download"), [install_and_play, id = chosen.id] { install_and_play(id); },
                                 Tr("common.cancel"), true);
            return;
        }
        if (!chosen.missing_bios.empty()) {
            std::string files;
            for (const std::string& file : chosen.missing_bios) {
                files += (files.empty() ? "" : ", ") + file;
            }
            Svc().stage->Confirm(Tr("bios.missing_title"),
                                 TrF("bios.missing_message", SystemName(game.system), files,
                                     PathToUtf8(chosen.system_dir)),
                                 Tr("bios.start_anyway"),
                                 [game, chosen, restart, extra] { StartInPlayer(game, chosen, restart, extra); });
            return;
        }
        StartInPlayer(game, chosen, restart, extra);
    };

    const bool explicit_choice = !forced.empty() || GameHasOwnCore(game);
    if (!explicit_choice) {
        std::vector<plugins::CoreInfo> pending;
        for (plugins::CoreInfo& candidate : SuggestedCoresForGame(game)) {
            if (core->id == "denpocket" && (candidate.id == "fulldex" || candidate.id == "gbads")) {
                continue;
            }
            if (!CorePromptDeclined(game, candidate.id)) {
                pending.push_back(std::move(candidate));
            }
        }
        if (!pending.empty()) {
            std::vector<std::string> pending_ids;
            std::vector<ui::Stage::Choice> choices;
            std::string names;
            for (const plugins::CoreInfo& candidate : pending) {
                pending_ids.push_back(candidate.id);
                const std::string cname = display_name(candidate);
                if (!names.empty()) {
                    names += " / ";
                }
                names += cname;
                const std::string label = candidate.Ready() ? TrF("core.use_core", cname)
                                                            : TrF("core.use_core_download", cname);
                choices.push_back({label, [game, candidate, launch_or_install] {
                                       if (system::HasStore()) {
                                           system::Store().Set(GAME_CORE_KEY, candidate.id, ScopeOf(game));
                                       }
                                       launch_or_install(candidate);
                                   }});
            }
            const std::string fallback_name = display_name(*core);
            choices.push_back({TrF("core.keep_default", fallback_name),
                               [game, pending_ids, fallback = *core, launch_or_install] {
                                   MarkCorePromptDeclined(game, pending_ids);
                                   launch_or_install(fallback);
                               }});
            const std::string title = pending.size() == 1 ? TrF("core.suggest_title_one", display_name(pending.front()))
                                                          : Tr("core.suggest_title_many");
            const std::string message =
                pending.size() == 1 ? TrF("core.suggest_message_one", display_name(pending.front()), fallback_name)
                                    : TrF("core.suggest_message_many", names, fallback_name);
            svc.stage->Choose(title, message, std::move(choices), 0);
            return;
        }
    }

    launch_or_install(*core);
}

} // namespace

void StartGame(const std::string& game_id, bool restart, const ui::Params& extra) {
    Services& svc = Svc();
    const auto game = svc.library->Find(game_id);
    if (!game) {
        svc.stage->Toast(Tr("launch.gone"));
        return;
    }
    const auto console = svc.plugins->FindConsole(game->system);
    if (!console) {
        svc.stage->Toast(TrF("launch.no_console", SystemName(game->system)), 5.0f);
        return;
    }
    if (console->runner == plugins::Runner::Engine) {
        // An engine EmuDEN downloads is fetched first, like a core.
        if (console->engine_download && !console->engine_downloaded && !svc.engine->Available(game->system)) {
            svc.stage->Confirm(Tr("core.needed_title"),
                               TrF("engine.needed_message", SystemName(game->system)),
                               Tr("core.download"), [system = game->system, id = game->id, restart] {
                                   Svc().stage->Push("install", {{"system", system},
                                                                 {"id", id},
                                                                 {"restart", restart ? "1" : "0"}});
                               },
                               Tr("common.cancel"), true);
            return;
        }
        // One that speaks the protocol is played from the player screen, with its menu.
        if (const auto found = FoundEngineCore(game->system); found && svc.stage->HasRoute("player")) {
            StartInPlayer(*game, *found, restart, extra);
            return;
        }
        StartInEngine(*game);
    } else {
        StartRom(*game, restart, extra);
    }
}

} // namespace den::app
