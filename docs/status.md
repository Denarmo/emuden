# Status

What EmuDEN is today (2026-11-18). The check records of each round, with what was run on
which device, are in `docs/history.md`; add new ones there, newest first.

## What is there

- **Consoles as plugins.** Every console is an official plugin from `Denarmo/emuden-plugins`
  (signed index), with copies bundled in `assets/plugins` so consoles show before anything
  is downloaded. Only cores that need no BIOS are offered. A core is a pinned libretro core,
  an engine app spoken to over the Emulator Control Protocol (`docs/engines.md`), or a downloaded
  built-in engine (DenNX for Switch 2 and Switch 1; on Android, its ECP APK). Other
  developers' sources can be added (Settings > Plugins), limited to their own namespace.
- **Install a console from a file** (Settings > Plugins, Settings > Consoles): an
  `.emuplugin` or a folder's `plugin.json`, shown with its trust (signed by EmuDEN, or a third
  party's, unchecked) before it is installed; an engine console then asks for its engine
  program when it is not found, and keeps that path on the device (`engine.<system>.path`, not
  synced). **`emuden.switch2` is bundled** alongside every other console plugin (`assets/plugins/emuden.switch2/`)
  so Switch 2 and Switch 1 appear out of the box and download/update DenNX like any other core (`docs/engines.md`).
- **Player.** Software, OpenGL and Vulkan cores (`docs/vulkan.md`); save states, rewind,
  fast-forward, cheats (typed in or imported from RetroArch `.cht` files), picture presets on a multi-pass chain, per-game and per-console settings,
  button remapping, black frame insertion at whole multiples of the game's rate, two screens (DS layouts, quick settings and the pause menu on the second
  display, an Android app beside the game; quick settings layouts from interface plugins,
  including `performance`: frame rate and frame time graphs above small tiles, checked on
  the Retroid Pocket Duo), and console-inspired multi-touch controls across all 37 bundled systems (below the game in portrait, peripheral overlay in landscape).
- **Feature plugins** (Lua 5.4 in a sandbox, `docs/feature-plugins.md`): the in-app browser
  (`docs/in-app-browser.md`), four ROM hack site plugins, RetroAchievements, interface
  plugins for the home screen, tuning advice, and sync providers.
- **Shelf 3D overhaul (`gfx/src/mesh3d*`, `gfx/src/mesh_shapes.cpp`, `app/screens/interface/`, `app/logic/face_images.cpp`, `ui/`, `emuden.shelf` 1.10.0):**
  - Linear-space studio PBR 3D renderer (GGX + clearcoat, procedural neutral overhead softbox with subtle console-accent fill/rim reflections, band-limited ABS plastic/satin cardstock/vinyl-wave micro-detail, anisotropic radial optical disc diffraction, analytical cartridge-on-box cast shadows, two-pass back-then-front transparency, trilinear mipmaps + anisotropic filtering, and progressive blurred glass reflections).
  - True 3D sculpted hardware geometry with baked cavity AO: recessed label wells, extruded grip ribs/flutes, parting seams, open bottom PCB connector cavities, recessed back screw wells & caution panels, detailed translucent-cartridge PCBs (traces, IC gull-wing pins, SMDs, tabbed battery), sculpted two-half keep cases with translucent Switch/PSP/PAL-DS interior trays, acrylic-edged CD jewel cases with 4 molded booklet retainer tabs and extruded spine ribs, folded tuck-flap cardboard boxes, bevelled optical discs (PS1 black, PS2 CD blue / DVD silver-violet, GC 80 mm mini-DVD), and frosted translucent PSP UMD caddies with rear read-shutter windows.
  - 3D-mould-first cartridge rendering with automatic label extraction (`ReadCart`) and smart custom shell detection (coloured carts, metallic gold Zelda shells, black carts, translucent jewel GBA shells), regional physical variants from ROM tags (PAL/SFC rounded SNES, Famicom, thick PAL PS1/Dreamcast/DS cases, PAL blue vs NTSC dark PS2 cases), FreeType-rendered procedural printed spines when spine art is missing, frosted glass shelf with perspective-projected contact shadows, subtle downward camera pitch, showcase pair angles, and spring-back 360° quick inspection via right analog stick or direct drag on the selected object.
  - Verified on Windows (`20/20` CTest passing, `emuden.exe` live Shelf visual check at 115–120 FPS with 0 GL/shader errors across Switch, GBA, PS1, and PSP) and built + installed for Android `arm64-v8a` (`:app:assembleDebug`, `versionCode 354`, GLSL ES 3.00 NaN-safe `pow` guard in `mesh3d_shader.h`) on the AYN Odin 3 Portal; Linux/SteamOS and live on-screen Android GLES 3.0 rendering were not exercised in this pass.
- **Sync between devices** (`docs/sync.md`): saves, states, settings and games through Google
  Drive, RomM or Syncthing plugins. PC and Steam consoles never sync.
- **Play together** (`net/`): two devices on one network, by core link (TGB Dual, gpSP,
  melonDS DS) or input-delay lockstep. `den_net_tests` binds only to loopback
  (`pal::net::SetLoopbackOnly`), so running it raises no Windows Firewall/UAC prompt.
- **Library.** Scan by console folder, zip and 7z, downloads filed under clean names, ROM
  hacks patched from BPS, IPS, UPS, xdelta and other formats, covers (`docs/covers.md`), the library
  tidy-up.
- **Android custom Vulkan drivers & `gpu-driver` plugins (`system/gpu_drivers.{h,cpp}`, `plugins/`, `sync/`, `platform/`, `app/`):**
  - Layered device-only `gpu.driver` setting (`Scope::Global` -> `Scope::Console` -> `Scope::Game`, excluded from sync under `gpu.`), AdrenoTools `.zip` inspection/import (`InspectDriverZip`/`ImportDriverZip`) and Android `ACTION_OPEN_DOCUMENT` picker, `kind: "gpu-driver"` plugins (`emuden.gpu-turnip` offering Mesa Mainline Turnip v32; `FeatureDeps::platform_key` resolves `android-arm64` download keys when `platform` is `"android"`), Settings > Device / Console / Game UI controls, and combined `ClipData` URI forwarding to DenNX (`EXTRA_GPU_DRIVER` / `EXTRA_GPU_DRIVER_ID`).
  - Bundled `emuden.switch2` `1.2.14` (`DenNX 2026.12.21`, `versionCode 317`), bundling Mainline Turnip v32 (`libvulkan_freedreno.so`) directly inside the APK for Adreno GPUs with automatic KGSL/Vulkan probe fallback to the system driver on unsupported devices, while retaining explicit custom-driver override support via `Extras` (updated for Lichii-inspired Windows x86_64 and Android arm64 performance upgrades: optimized `MK_PREWARM`/async PSO queuing, `memu_walk` batching & Turnip chunk/empty-sub pass tuning, encoder tail-fence batching, lock-free texture/tracking fast paths, discrete SSBO VRAM cache removal, `qsched` freelist, FSR 3.1 dynamic resolution reuse, SPIR-V per-SSBO `NonWritable`/`Coherent`/route pruning/tightened barriers + multi-SSBO `VariablePointers`, ZSTD I/O workspace pooling & `>10 GiB` NUP cache tier, core pinning on `vk-replay`/`vk-enc`/`CoreWorkers`, and Win32 timer pacing).
  - Verified with DenNX `2026.12.21` (`52/52` Windows CTest; Windows MTF `59.76` FPS with replay worker `4.21 -> 0.45 ms/f`; Windows Zelda OoT `39.75` FPS up from `19.80` with `60.4 GiB` SSBO churn eliminated and clean Link's House renders; AYN Odin 3 Portal CLI Zelda OoT `40.88` FPS up from `28.60`, `p99 189.5 -> 92.0 ms`, `20.51 -> 12.29 us/draw`, clean bed & doorway renders), and **live AYN Odin 3 Portal EmuDEN -> DenNX (`2026.12.21` v317)** loading `Mainline Turnip v32` and `FidelityFX SDK 3.1.4` (`0.5x` -> `2560x1440` `RescalingPass`) through Title -> Load -> Load confirmation cleanly (`4,877,404 KB` PSS vs `6,831,481 KB` on v316, `0` `[RED]` errors); WSL Debian Linux x86_64 DenNX rebuild was not exercised.
- **Platforms.** Windows, Linux (AppImage, SteamOS in Game Mode: `docs/steamos.md`) and
  Android (portrait and landscape orientation with cutout/gesture insets; Retroid Pocket Duo and Xiaomi 24122RKC7G Android 16 phone tested; `shells/android/README.md`).

## Known problems

- Switch 2 saves and settings stay in the installed emulator; per-game launch arguments are
  not possible and the engine runs in its own window. Its executable names are written in
  `engine/src/host/locate.cpp` and its test, which the naming rule forbids; they go when the
  engine becomes a plugin.
- Android: a picked folder is copied (`FolderImport.java`), not read in place, so it takes
  its space twice.
- Android Switch 1/2: the DenNX app boots Ocarina of Time from EmuDEN on the Retroid Pocket Duo
  (title screen, Back to the menu, Resume, Exit to home); sound, pad input in game and EmuDEN's
  own APK install were not checked yet.
- ROM hack covers: the default fan collection (`tttrash/pokehackcovers`) has no licence and
  covers Pokemon hacks only; name matching has no typo tolerance and WebP pictures are
  skipped.
- A button remap is per console, not per pad or port.
- Two apps started on the same automation port: the second runs without automation and
  commands go to the first. Use a port of your own for every test.
- rar is not read; 7z with a password, PPMd, a dictionary over 256 MiB in a block over
  256 MiB, or a BCJ2 block over 1 GiB is refused with a sentence, which the library scan
  logs for an archive it skips. An archive with several patches gives its first.
- Linux without WebKitGTK 4.1 (SteamOS) has no page inside the app: the browser plugins use
  the fallback page and the Downloads folder.
- Not built: manuals, video capture, an accessibility tree, languages other than English
  (`assets/strings/en.json` only), a Vulkan backend for the interface, an SQLite store.

Last seen in the 2026-11-13 rounds and not checked since (see `docs/history.md`): Racing
Lagoon black for ~12 s and PoPoLoCrois for ~15 s before their titles; PPSSPP's "Exception
handler not implemented" and PCSX-ReARMed's `fopen ...\bios\PPSSPP` log lines; a long
console badge wider than its tile; Gran Turismo 2's border colour beside the picture; a game
closed with the automation `quit` not moving to the front of "Continue playing".

## Where things are

- `docs/interfaces.md`: what each module offers the others, the build targets, hidden
  settings. `docs/build-plan.md`: the plan the rebuild followed.
- Packaged Windows app: `dist\windows` (ignored by git); a copy is in
  `C:\Users\david\Desktop\EmuDEN`. It keeps its data in `%APPDATA%\EmuDEN` unless a `user`
  folder is created beside `emuden.exe`.
- Linux AppImage: `dist\linux\EmuDEN-x86_64.AppImage`. On SteamOS it goes to
  `~/Games/EmuDEN/` (`tools/linux/install-steamos.sh`, `shells/linux/README.md`); a `user`
  folder beside it makes it portable.
- Android APKs: `dist\android\EmuDEN.apk` (release, debug key) and `EmuDEN-debug.apk`.
- `tools/drive.py`: drives a running app (`EMUDEN_AUTOMATION=<port>`); virtual pads and
  sound counters are on the next port, the browser's test endpoint on the port + 3. Built
  only with `EMUDEN_DEV_TOOLS` (on by default).
- `tools/sync_bundled_plugins.py`: copies the official console manifests into
  `assets/plugins`; the test `den_bundled_plugins_in_sync` fails when they differ.

## Next

1. A real pad and listening to sound on every platform; a game played on the Legion Go S with
   its pad.
2. Android: read a picked folder in place, sticks in games, a 3DS game on two screens.
3. Phase 2 of the 2026-11-16 health check: console knowledge out of the C++ into manifests,
   `[[nodiscard]]` results, one path key and safe-filename helper, files over 600 lines
   split, CI for both repositories.
4. The Switch 2 engine above level 0 (embedded window, saves and settings owned by EmuDEN),
   then the engine as a plugin.
5. Stage 4 and 8 leftovers of the build plan: manuals, languages, accessibility, video
   capture.
