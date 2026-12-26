// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cstring>
#include <vector>

#include "automation.h"
#include "title_bar.h"
#include "den/app/app.h"
#include "den/app/registry.h"
#include "den/base/files.h"
#include "den/base/log.h"
#include "den/gfx/gl.h"
#include "den/gfx/images.h"
#include "den/platform/engine_apps.h"
#include "den/platform/lifecycle.h"
#include "den/platform/second_display.h"
#include "den/system/device.h"
#include "den/system/first_run.h"
#include "den/system/info.h"
#include "den/system/settings.h"

namespace den::app {

namespace {

// The UI is laid out for a window 720 units high; the scale follows the real height.
constexpr float LOGICAL_HEIGHT = 720.0f;
// The rail-framed pages adapt down to about this width (logic/page_widths.h).
constexpr float MIN_LOGICAL_WIDTH = 480.0f;
constexpr int KEY_F11 = 0x40000044; // SDLK_F11
// How long closing may wait for the quit holds (a game's saves going up).
constexpr double QUIT_HOLD_SECONDS = 10.0;

// Pixels per logical unit: the short edge over the layout's 720 units keeps physical sizing
// consistent between portrait and landscape, while clamping narrow portrait views to >= 480 units.
float PixelScale(int width, int height) {
    if (width <= 0 || height <= 0) {
        return 1.0f;
    }
    const int short_edge = std::min(width, height);
    const float base = static_cast<float>(short_edge) / LOGICAL_HEIGHT;
    const float widest = std::max(1.0f, static_cast<float>(width) / (MIN_LOGICAL_WIDTH * base));
    return base * std::min(system::UiScale(), widest);
}

// What the button hints start from: a handheld has a pad of its own, a touch phone/tablet has none.
input::DeviceKind HintDevice() {
    const system::DeviceProfile& device = system::Device();
    if (device.info.builtin_pad || device.form == system::FormFactor::HandheldDual) {
        return input::DeviceKind::Handheld;
    }
    if (device.info.touch && (device.form == system::FormFactor::Tablet ||
                              device.form == system::FormFactor::HandheldSmall)) {
        return input::DeviceKind::TouchOnly;
    }
    return device.form == system::FormFactor::HandheldSmall ? input::DeviceKind::Handheld
                                                            : input::DeviceKind::Desktop;
}

std::string GlText(gl::Enum name) {
    const unsigned char* text = gl::GetString(name);
    return text ? std::string(reinterpret_cast<const char*>(text)) : std::string();
}

Services g_services;

bool HasArg(int argc, char** argv, const char* name) {
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], name) == 0) {
            return true;
        }
    }
    return false;
}

// "--size 1920x1080": the window's size for a windowed start (tests of other resolutions).
void SizeFromArgs(int argc, char** argv, pal::WindowDesc& desc) {
    for (int i = 1; i + 1 < argc; ++i) {
        int width = 0;
        int height = 0;
        if (std::strcmp(argv[i], "--size") == 0 &&
            std::sscanf(argv[i + 1], "%dx%d", &width, &height) == 2 && width >= 320 &&
            height >= 240) {
            desc.width = width;
            desc.height = height;
        }
    }
}

} // namespace

Services& Svc() {
    return g_services;
}

void SetFullscreen(bool on) {
    g_services.window->SetFullscreen(on);
    g_services.settings->SetBool("window.fullscreen", on);
}

void TrimMemory(bool aggressive) {
    Services& svc = g_services;
    const std::size_t before_count = svc.textures ? svc.textures->ReadyCount() : 0;
    const std::size_t before_bytes = svc.textures ? svc.textures->TextureBytes() : 0;
    if (svc.textures) {
        svc.textures->Trim(aggressive);
    }
    for (const auto& hook : Registry::Get().Trims()) {
        hook(aggressive);
    }
    if (aggressive && svc.device) {
        svc.device->Flush();
    }
    pal::TrimHeap();
    const std::size_t after_count = svc.textures ? svc.textures->ReadyCount() : 0;
    const std::size_t after_bytes = svc.textures ? svc.textures->TextureBytes() : 0;
    if (before_count != after_count || aggressive) {
        log::Info("app", "trim ({}): textures {} -> {} ({:.1f} -> {:.1f} MiB)",
                  aggressive ? "aggressive" : "moderate", before_count, after_count,
                  static_cast<double>(before_bytes) / (1024.0 * 1024.0),
                  static_cast<double>(after_bytes) / (1024.0 * 1024.0));
    }
}

int Run(int argc, char** argv) {
    if (const Status started = pal::Init(); !started) {
        log::Error("app", "{}", started.error);
        return 1;
    }
    Services& svc = g_services;
    svc.data_dir = pal::DataDir();
    log::SetFile(svc.data_dir / "log.txt");
    log::Info("app", "{} | data in {}", system::Describe(), PathToUtf8(svc.data_dir));

    store::Settings settings(svc.data_dir / "settings.json");
    svc.settings = &settings;
    system::InitSettings(&settings, svc.data_dir);
    system::NoteStart(settings);
    // The device's defaults sit below every setting read from here on.
    system::InitDevice(settings);
    svc.theme = &ThemeForKey(settings.GetString("ui.theme", "Light")); // a plugin's once its host is up

    pal::WindowDesc desc;
    desc.fullscreen = !HasArg(argc, argv, "--windowed") &&
                      (HasArg(argc, argv, "--fullscreen") ||
                       settings.GetBool("window.fullscreen", pal::GetCaps().handheld));
    SizeFromArgs(argc, argv, desc);
    desc.custom_frame = true; // where the platform allows it (Windows), the app draws the title bar
    if (auto icon = gfx::LoadImageFile(pal::AssetsDir() / "branding" / "icon-256.png");
        icon && icon->width == icon->height) {
        desc.icon_size = icon->width;
        desc.icon_rgba = std::move(icon->rgba);
    }
    auto window = pal::CreateAppWindow(desc);
    if (!window) {
        log::Error("app", "{}", window.error());
        system::ShutdownSettings();
        pal::Shutdown();
        return 1;
    }
    svc.window = window->get();

    int exit_code = 0;
    {
        gfx::Device device;
        gfx::Text text;
        gfx::Canvas canvas;
        Status ready = device.Init(pal::GlProcAddress, pal::GetCaps().gles);
        if (ready) {
            system::NoteGpu(GlText(gl::RENDERER), GlText(gl::VERSION));
            ready = text.Init(device);
        }
        if (ready) {
            const auto font = pal::AssetsDir() / "fonts" / "GoogleSans.ttf";
            const auto regular = text.AddFont(font, 400);
            const auto bold = text.AddFont(font, 700);
            if (!regular || !bold) {
                ready = Status::Fail(regular ? bold.error() : regular.error());
            }
        }
        if (ready) {
            ready = canvas.Init(device, text);
        }
        if (!ready) {
            log::Error("app", "{}", ready.error);
            window->reset();
            system::ShutdownSettings();
            pal::Shutdown();
            return 1;
        }

        Jobs jobs;
        gfx::TextureCache textures(device, jobs);
        input::System input(svc.window->SdlWindow());
        input.SetDeviceKind(HintDevice());
        ui::Stage stage;
        svc.device = &device;
        svc.canvas = &canvas;
        svc.textures = &textures;
        svc.jobs = &jobs;
        svc.input = &input;
        svc.stage = &stage;

        auto library = library::CreateLibrary({svc.data_dir, &jobs, &settings});
        auto plugins = plugins::CreateHost({svc.data_dir, &jobs, &settings});
        auto engine = engine::CreateHost({svc.data_dir, &settings});
        // Libretro cores in the app, and engine apps through the engine host.
        const player::Config player_config{svc.data_dir, &jobs, &device, &settings};
        auto player = player::CreateRoutedSession(player::CreateSession(player_config),
                                                  player::CreateEngineSession(player_config, *engine));
        svc.library = library.get();
        svc.plugins = plugins.get();
        svc.engine = engine.get();
        svc.player = player.get();

        Registry& registry = Registry::Get();
        for (const auto& [route, factory] : registry.Screens()) {
            stage.Register(route, factory);
        }
        stage.on_back_at_root = [] {};
        for (const auto& hook : registry.Startup()) {
            hook();
        }
        stage.Push(stage.HasRoute("setup") && !settings.GetBool("setup.done", false) ? "setup" : "home");

        Automation automation;
        automation.Start();

        TitleBar title_bar;
        std::vector<input::Event> events;
        double last = pal::NowSeconds();
        double fps_time = last;
        int fps_frames = 0;
        double quit_since = -1;
        bool quit_again = false;
        bool was_hidden = false;
        bool was_engine_running = false;
        bool was_overlay = false;
        while (true) {
            const double now = pal::NowSeconds();
            if (svc.quit) {
                if (quit_since < 0) {
                    quit_since = now;
                }
                bool hold = false;
                if (!quit_again && now - quit_since < QUIT_HOLD_SECONDS) {
                    for (const auto& hook : registry.QuitHolds()) {
                        hold = hook() || hold;
                    }
                }
                if (!hold) {
                    break;
                }
            }
            const float dt = static_cast<float>(std::clamp(now - last, 0.0, 0.1));
            last = now;
            if (++fps_frames, now - fps_time >= 0.5) {
                svc.fps = fps_frames / (now - fps_time);
                fps_frames = 0;
                fps_time = now;
            }

            automation.Pump();
            events.clear();
            input.Poll(events);
            {
                std::vector<pal::engine_apps::OverlayPointer> overlay_ptrs;
                pal::engine_apps::TakeOverlayPointer(overlay_ptrs);
                for (const pal::engine_apps::OverlayPointer& ptr : overlay_ptrs) {
                    input::Event ev;
                    ev.type = ptr.kind == pal::engine_apps::OverlayPointer::Kind::Down
                                  ? input::Event::Type::PointerDown
                              : ptr.kind == pal::engine_apps::OverlayPointer::Kind::Move
                                  ? input::Event::Type::PointerMove
                                  : input::Event::Type::PointerUp;
                    ev.x = ptr.x;
                    ev.y = ptr.y;
                    ev.down = ptr.kind != pal::engine_apps::OverlayPointer::Kind::Up;
                    events.push_back(ev);
                }
            }
            for (input::Event& event : events) {
                if (title_bar.HandleEvent(event, *svc.window, svc.quit)) {
                    continue;
                }
                using T = input::Event::Type;
                if (event.type == T::PointerDown || event.type == T::PointerMove ||
                    event.type == T::PointerUp || event.type == T::Wheel ||
                    event.type == T::FingerDown || event.type == T::FingerMove ||
                    event.type == T::FingerUp) {
                    event.y -= static_cast<float>(svc.title_bar_px); // the screens start under the bar
                }
                if (event.type == input::Event::Type::Quit) {
                    quit_again = svc.quit; // a second close does not wait
                    svc.quit = true;
                } else if (event.type == input::Event::Type::Key && event.down && !event.repeat &&
                           event.key == KEY_F11 && pal::GetCaps().windowed) {
                    SetFullscreen(!svc.window->Fullscreen());
                } else if (std::none_of(registry.EventFilters().begin(), registry.EventFilters().end(),
                                        [&](const auto& filter) { return filter(event); })) {
                    stage.HandleEvent(event);
                }
            }
            jobs.DrainMain();
            // Android: another app may cover the main window while a game goes on on the
            // second display. The frame runs as always (the game advances in it), drawn for
            // nobody; without a GL context at all there is nothing to run.
            const bool hidden = pal::MainWindowHidden();
            if (!pal::PrepareFrame()) {
                pal::SleepMs(50);
                continue;
            }
            const bool engine_running = svc.engine && svc.engine->Running();
            const pal::TrimLevel pending_trim = pal::TakeTrimRequest();
            const bool became_hidden = hidden && !was_hidden;
            const bool launched_engine = engine_running && !was_engine_running;
            was_hidden = hidden;
            was_engine_running = engine_running;
            if (launched_engine || became_hidden || pending_trim != pal::TrimLevel::None) {
                TrimMemory(launched_engine || became_hidden || pending_trim == pal::TrimLevel::Aggressive);
            }
            const bool overlay_ready = hidden && pal::engine_apps::OverlayReady();
            textures.SetSuspended(hidden && !overlay_ready && !pal::GetSecondDisplay().Ready());
            textures.Pump();
            for (const auto& hook : registry.Frame()) {
                hook();
            }

            const bool overlay = hidden && pal::engine_apps::OverlayBeginFrame();
            int width = 0, height = 0;
            if (overlay) {
                pal::engine_apps::OverlayPixelSize(width, height);
            } else {
                svc.window->PixelSize(width, height);
            }
            if (width <= 0 || height <= 0) {
                if (overlay) {
                    pal::engine_apps::OverlayEndFrame();
                    pal::SleepMs(16);
                } else {
                    pal::SleepMs(50);
                }
                continue;
            }
            // The screens get the window below the app's own title bar, if it has one: with GL's
            // origin at the bottom left, a shorter canvas leaves the bar's rows free.
            // The bar keeps its size as the window is resized: it follows the display's scale.
            const float bar_scale = svc.window->DisplayScale();
            const int bar = overlay ? 0 : title_bar.PixelHeight(*svc.window, bar_scale);
            svc.title_bar_px = bar;
            const float scale = PixelScale(width, height - bar);
            const pal::SafeInsets insets = svc.window->SafeArea();
            const float inv = scale > 0.0f ? 1.0f / scale : 1.0f;
            svc.safe = {
                static_cast<float>(insets.left) * inv,
                bar > 0 ? 0.0f : static_cast<float>(insets.top) * inv,
                static_cast<float>(insets.right) * inv,
                static_cast<float>(insets.bottom) * inv,
            };
            device.BeginFrame(width, height, overlay ? gfx::Color{0, 0, 0, 0} : svc.theme->page);
            canvas.Begin(width, height - bar, scale);
            ui::Context ctx;
            ctx.canvas = &canvas;
            ctx.textures = &textures;
            ctx.theme = svc.theme;
            ctx.family = input.ActiveFamily();
            ctx.show_hints = !input.TouchOnly();
            ctx.dt = dt;
            ctx.time = now;
            svc.black_frame = false;
            stage.Frame(ctx);
            for (const auto& overlay_draw : registry.Overlays()) {
                overlay_draw(ctx);
            }
            canvas.End();
            if (!overlay) {
                canvas.Begin(width, height, bar_scale);
                title_bar.Draw(ctx, *svc.window, width, bar);
                canvas.End();
            }
            // Until the next frame the canvas measures the page: events, frame hooks and pages
            // built between frames lay out and hit-test by it, not by the bar's scale.
            canvas.SetSize(width, height - bar, scale);
            for (const auto& hook : registry.AfterDraw()) {
                hook(width, height);
            }
            automation.AfterDraw(width, height);
            if (overlay) {
                pal::engine_apps::OverlayEndFrame();
            } else if (!hidden) {
                svc.window->Swap();
            } else if (!pal::GetSecondDisplay().Ready()) {
                pal::SleepMs(svc.engine->Running() ? 16 : 100); // nothing shown: wait, or poll fast during engine run
            }
            if (was_overlay && !overlay && hidden) {
                TrimMemory(true);
            }
            was_overlay = overlay;
            if (svc.engine && svc.engine->Running() && !was_engine_running) {
                was_engine_running = true;
                TrimMemory(true);
            }
            // Without vsync (a hidden or occluded window) the loop must not spin.
            const double frame_elapsed = pal::NowSeconds() - now;
            if (hidden && frame_elapsed < 0.002) {
                pal::SleepMs(8);
            } else if (!hidden && frame_elapsed < 0.0005) {
                pal::SleepMs(2);
            }
        }
        log::Info("app", "closing");
        player->Close();
        if (engine->Running()) {
            engine->Stop();
        }
        // Screens go before the services they use.
        svc.stage = nullptr;
        for (const auto& hook : registry.Shutdown()) {
            hook();
        }
    }
    svc = Services{};
    system::ShutdownDevice();
    system::ShutdownSettings();
    window->reset();
    pal::Shutdown();
    return exit_code;
}

} // namespace den::app
