# Engines

A console's games run in a libretro core inside EmuDEN (`den::player`), or in an **engine**:
an emulator app outside it (`den::engine`). Engines that speak the
[Emulator Control Protocol](https://github.com/Denarmo/emulator-control-protocol) (ECP) are
driven from EmuDEN's own pause menu, quick settings and companion panel, like a core.

"Core" in EmuDEN means anything that runs a console. A plugin manifest lists an engine app in a
console's `cores` beside its libretro cores; it is chosen per console or per game the same way
(`Host::CoresFor`, `SelectCore`, the game's core setting).

## Switch 2: DenNX, EmuDEN's own engine, downloaded like a core

The engine binary/APK itself is not shipped inside EmuDEN releases; its plugin manifest
(`emuden.switch2`) is bundled in `assets/plugins/` alongside every other console plugin and in
the official index, so `Nintendo Switch 2` and `Nintendo Switch` appear immediately before
any network refresh, and their `engine` component pins DenNX as a download per platform:

```json
{ "id": "nx2", "type": "engine", "name": "DenNX", "version": "0.0.3",
  "delivery": { "windows-x86_64": "download", "linux-x86_64": "download" },
  "downloads": { "windows-x86_64": { "url": "https://...", "sha256": "...", "size": 123, "archive": "zip" } },
  "executable": { "windows-x86_64": "bin/emuden-switch2.exe" } }
```

- **Install** on the console's page (Settings > Consoles > Nintendo Switch 2), or the prompt when
  a game is started without the engine, downloads it into `<data>/engines/switch2/`
  (`Host::Install`, `RealHost::InstallEngineFiles`). A zip without an `entry` is unpacked whole.
  The folder is unpacked over, not emptied, so what the player keeps there stays.
- The executable's SHA-256 is recorded in `engines/engines.json` under the key `switch2`;
  `Console::engine_downloaded` is true while it matches, and `update_available` when the list
  pins another download. Removing the console removes the plugin; games and the engine stay.
- `engine::Locate` looks in `engines/switch2/bin/` and then `engines/switch2/`. The program the
  player chose (`engine.switch2.path`, device-only) still comes first, so a build of their own
  keeps working.
- A platform without a download (`delivery` `manual`, or none) leaves the engine to the player:
  EmuDEN asks for the engine program (Settings > Consoles > the console > Engine program).
- On Android the engine is an app: the manifest's `engine` component carries an `android` block
  (`package`, `cert_sha256`, `min_version_code`, `apk`) and `ecp`, like an engine app
  (`ParseBuiltinEngine`). **Install** downloads and installs the APK (`InstallAndroidApp`);
  `engine_downloaded` is true while the installed package matches the pinned certificate and
  version (`AppMatches`), and the game starts over ECP like any engine app (`CoreFor` falls back to
  `DescribeEngineApp`). The console's page shows an **Engine app** row instead of the engine
  program rows. The DenNX app is `io.github.denarmo.dennx`, built by DenNX's
  `tools/android_app.py`.

Its consoles, content rules and folder names come from that manifest: `switch2` (Switch 2,
`.nup`; `SWITCH 2`, `nx2`, ...) and `switch` (Switch 1, `.nsp`/`.xci`; `SWITCH`, `nx`, ...), both
played by DenNX. The library has no built-in entry for either, only the `switch2` scanner, which
files each game under the console whose folder or extension found it (`switch:<title id>` for
Switch 1). Both consoles share the engine's folder and its settings (`engine.switch2.path`). A signed package can
still be installed by hand with **Settings > Plugins > Install a console from a file**
(`Host::ProbePackage`, `InstallPackage`), and a device that carried a console plugin over from an
older version keeps it (`Host::CarryOvers`, `<data>/plugins/carry-over.json`).

## Declaring an engine core

A component of type `engine-app`:

```json
{
  "id": "example-ps2",
  "type": "engine-app",
  "name": "Example PS2",
  "version": "1.4.0",
  "ecp": {
    "id": "com.example.ps2emu",
    "level": 2,
    "capabilities": ["pause", "menu", "states", "state_thumbnails", "settings", "fast_forward"],
    "needs": ["bios"]
  },
  "downloads": {
    "windows-x86_64": {
      "url": "https://example.org/ExamplePS2-1.4.0-win64.zip",
      "sha256": "<64 hex>", "size": 12345678, "archive": "zip", "entry": "ExamplePS2/"
    },
    "linux-x86_64": {
      "url": "https://example.org/ExamplePS2-1.4.0.AppImage",
      "sha256": "<64 hex>", "size": 23456789, "archive": "none"
    }
  },
  "executable": {
    "windows-x86_64": "ExamplePS2/ps2emu.exe",
    "linux-x86_64": "ExamplePS2.AppImage"
  },
  "android": {
    "package": "com.example.ps2emu",
    "cert_sha256": "AB:CD:...:EF",
    "min_version_code": 140,
    "apk": {
      "url": "https://example.org/ExamplePS2-1.4.0.apk",
      "sha256": "<64 hex>", "size": 34567890, "archive": "none"
    },
    "store": "https://play.google.com/store/apps/details?id=com.example.ps2emu"
  }
}
```

and the system's `"cores": ["example-ps2", "pcsx2"]`, best first.

- `ecp` is the engine's descriptor (spec section 2): `level` 1 or 2, the `capabilities` and
  `needs` it has. It is shown before the engine runs; at run time the engine's hello decides.
- **Desktop:** `downloads` as for a libretro core, and `executable` the program inside them per
  platform. A zip `entry` ending in `/` is a folder unpacked whole. EmuDEN unpacks it into
  `<data>/engines/<id>/`, records the executable's SHA-256 in `engines/engines.json` and checks
  it again before each start.
- **Android:** `package` and `cert_sha256` (the SHA-256 of the signing certificate, with or
  without colons) are required; then `apk` (a pinned plain file) or `store` (`https://` or
  `market://`), or both. EmuDEN downloads the APK and hands it to the system installer through
  a `PackageInstaller` session; the user confirms. An installed package counts, and is ever
  started, only when it is signed with the pinned certificate, is at least `min_version_code`
  and has the PLAY activity. Updates come through the installer or the store.
- The plugin may `need` `core.engine-app.1`; versions of EmuDEN without engine apps skip the
  component and offer the console's other cores.

The plugin schema is `emuden-plugins/schema/plugin.schema.json` (the only copy); the guide for
outside developers, with the namespace rule for engine apps of an added source, is
`emuden-plugins/docs/engines.md`. In the developer folder a download may name a local `file`
in place of `url`.

## How a session runs

1. The player screen opens a `player::Session` for the game as for a core; for an engine core it
   is the engine session (`player/src/engine_session.cpp`), behind the app's routed session.
2. `engine::Host::Start` checks the install (executable hash, or installed package and
   certificate) and starts it:
   - **Desktop:** `<executable> --ecp stdio` as a child in a Windows job object with
     kill-on-close, or a Linux process group with the parent-death signal. Its standard error is
     `<data>/logs/engines/<id>.log`.
   - **Android:** a loopback listener on a random port and a 32-byte token; an explicit intent to
     the engine's `io.github.ecp.action.PLAY` activity with the game as a `content://` URI
     (`GameProvider`, read-only, granted to that app only), the port, token, session id, the
     `MENU_INTENT` (a `PendingIntent` for EmuDEN's activity) and the launch display. The game
     goes on EmuDEN's own display; on a device with two (Retroid Pocket Duo) the companion panel
     stays on the other one.
3. A thread of the link does the opening exchange: auth (TCP), hello (within 10 s), EmuDEN's
   hello with the capabilities it uses, `get_schema`, then `launch` with the menu chord
   (`start`, `select`) and the setting values: the manifest's hints, the user's values for the
   engine, then for the game. An engine with `configure` gets it first (below).
4. While it runs, EmuDEN's window is hidden (desktop). When the engine sends `menu_request` it is
   raised (Android: the engine fires `MENU_INTENT`), the pause menu opens over the paused frame,
   and Resume brings the engine back (Android: the PLAY activity again with
   `FLAG_ACTIVITY_REORDER_TO_FRONT`).
5. Closing the game saves the resume state in the engine's slot 0, sends `stop`, and ends the
   engine if it has not exited 20 s later. Play time counts from `first_frame` to the end.

## Setting the engine up (`configure`)

An engine that lists `configure` (ECP section 6.6) is set up with what the player gave EmuDEN, so
the app opened on its own skips its first-run setup (`app/screens/engine/engine_setup.cpp`):

- `bios`: the files and folders the console's BIOS sets name for the core, under the BIOS folder
  (PS2: `pcsx2/bios/` for PSX2 ECP), when they are there.
- `game_folders`: the folders the library found the system's games in (a folder inside another
  is left out).
- `settings`: the manifest's hints and the player's values for the engine (not per game).

It goes in the session, after `get_schema` and before `launch`, and on Android also outside one:
whenever the plugins, the installed apps, the library or the BIOS imports change (and every
minute for option values), each installed engine app with `configure` in its manifest whose setup
differs from the last one sent gets the `io.github.ecp.action.CONFIGURE` broadcast. What was
sent is kept in `<data>/engines/configured.json`, on this device only. On Android the locations
are `content://` URIs of `SharedDocuments`, a read-only documents provider with no roots: each
shared path is granted to the engine's package with a persistable read grant (a prefix grant for
folders), and only paths shared that way, and what is inside them, can be opened.

## What the menus show

| EmuDEN | ECP |
|---|---|
| Save / Load state, slots 1-10 | `save_state` / `load_state` on slots 1-10; thumbnails from the results kept in `<data>/states/engines/<core>/<game>/` |
| Resume where you left off | slot 0, written on close and loaded after the first frame |
| Fast-forward | `set_speed` with `player.fast_forward_speed` as the factor |
| Reset | `reset` |
| Engine settings (the core options page) | the schema; values kept as `key=value` lists in `engine_options.<core>` and `engine_game_options.<system>.<game>`, sent again with every launch |
| Widescreen | `video.widescreen_patches`, when the schema has it |
| Game volume | `set_volume`, else `audio.volume` |
| FPS overlay | `perf` |
| Cheats | `set_cheats` with the whole list (empty in hardcore), sent after the first frame and after every change |

A row whose capability the engine lacks is hidden. Picture presets, screen size, button
remapping, players and rewind holds are EmuDEN's own drawing and input, so they are not shown
for an engine.

## Trying an engine without the app

`den_engine_try <engine> <game> [engine arguments]` (`player/tools/engine_try.cpp`, built on
request) runs an engine through the player session and reports each step: hello, first frame,
the menu request, pause, a state saved and loaded, the settings, resume and stop. With the ECP
test engine: `den_engine_try test-engine.exe game.ecptest --menu-after 1`.
