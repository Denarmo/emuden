// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// What a single game or console overrides in the layered settings (den/system/settings.h):
// the core that plays it, the screen size, core options, and how an engine game opens.

#pragma once

#include <optional>
#include <string>
#include <vector>

#include "core_options.h"
#include "den/library/library.h"
#include "den/plugins/host.h"
#include "den/system/settings.h"

namespace den::app {

/// "player.screen_size": an index into the player's screen sizes.
extern const system::Key<int> SCREEN_SIZE_KEY;
/// "player.core": the id of the core chosen for one game; empty = the console's core.
extern const system::Key<std::string> GAME_CORE_KEY;
/// "player.core.prompted": comma-separated core ids the user declined when prompted for this game.
extern const system::Key<std::string> GAME_CORE_PROMPTED_KEY;
/// "engine.screen": "app" (as EmuDEN's own window), "fullscreen" or "window".
extern const system::Key<std::string> ENGINE_SCREEN_KEY;

system::Scope ScopeOf(const library::Entry& game);

/// True when `game` (a loose ROM) holds one of `games.codes` at `games.offset`.
bool CoreListsGame(const plugins::GameMatch& games, const library::Entry& game);
/// The core that plays this game: `forced` if non-empty, else the game's explicit `player.core`
/// override (honored even if not installed yet), else the console's default core. Its option hints
/// carry the game's and console's own core options.
std::optional<plugins::CoreInfo> CoreForGame(const library::Entry& game, const std::string& forced = {});
/// Specialized cores for `game.system` whose ROM header match (`games`) lists `game`, excluding
/// the console's current default core. Used to prompt the user on launch.
std::vector<plugins::CoreInfo> SuggestedCoresForGame(const library::Entry& game);
/// True when the user previously declined the prompt to switch `game` to `core_id`.
bool CorePromptDeclined(const library::Entry& game, const std::string& core_id);
/// Records that the user declined switching `game` to each id in `core_ids`.
void MarkCorePromptDeclined(const library::Entry& game, const std::vector<std::string>& core_ids);
/// The core explicitly chosen for this game or the first core matching its ROM header
/// (whether installed or not); nullopt when neither applies.
std::optional<plugins::CoreInfo> MatchedCoreForGame(const library::Entry& game);
/// True when this game explicitly overrides the console's core (`player.core` is set).
bool GameHasOwnCore(const library::Entry& game);
int ScreenSizeFor(const library::Entry& game);
bool EngineFullscreenFor(const library::Entry& game, bool app_fullscreen);

/// The options noted for this core when a game last ran with it.
std::vector<KnownOption> KnownOptions(const std::string& core_id);
/// Like KnownOptions, probing an installed libretro core on-demand when no options are cached yet.
std::vector<KnownOption> KnownOptionsFor(const plugins::CoreInfo& core);

} // namespace den::app
