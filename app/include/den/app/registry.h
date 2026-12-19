// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Features register themselves from their own source files with the macros below. The build
// globs app/src and app/screens, so adding a screen, a rail entry, settings rows or a hook is
// adding a file: no shared file is edited.

#pragma once

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "den/ui/page.h"
#include "den/ui/widgets.h"

namespace den::app {

struct RailEntry {
    int order = 0; // lower is higher up
    std::string label;
    std::string route;
};

struct SettingsGroup {
    int order = 0;
    std::string title; // empty = no subheading
    /// Called whenever the settings page is built, so rows can depend on the current state.
    std::function<std::vector<ui::RowSpec>()> rows;
};

struct SettingsSection {
    int order = 0;
    std::string title;
    std::string subtitle;
    /// Called whenever the settings page is built, so rows can depend on the current state.
    std::function<std::vector<ui::RowSpec>()> rows;
    std::vector<SettingsGroup> groups;
};

class Registry {
public:
    static Registry& Get();

    void AddScreen(std::string route, ui::Stage::Factory factory);
    void AddRail(RailEntry entry);
    void AddSettings(SettingsSection section);
    void AddSettingsGroup(int section_order, std::string section_title, std::string subtitle,
                          SettingsGroup group);
    /// Runs once, after the services exist and before the first screen is shown.
    void AddStartup(std::function<void()> hook);
    /// Runs every frame on the main thread, before the screens update.
    void AddFrame(std::function<void()> hook);
    /// Asked every frame once the app is to close: true while it should wait a little (work
    /// that must not be lost). The app closes when none does, after a few seconds at most, or
    /// at once when the user asks to close again.
    void AddQuitHold(std::function<bool()> hook);
    /// Drawn over the screens every frame, after them (the canvas is begun).
    void AddOverlay(std::function<void(ui::Context&)> draw);
    /// Called once a frame is drawn, before it is shown: its size in pixels (the back buffer
    /// can be read).
    void AddAfterDraw(std::function<void(int width, int height)> hook);
    /// Sees every input event first: true keeps it from the screens.
    void AddEventFilter(std::function<bool(const input::Event&)> filter);
    /// Runs once as the app closes, after the screens are gone and while the GL context still
    /// exists: GL objects kept in statics are freed here.
    void AddShutdown(std::function<void()> hook);
    /// Runs on memory pressure, backgrounding, or external engine launch; `aggressive` drops
    /// all reloadable GPU/RAM caches.
    void AddTrim(std::function<void(bool aggressive)> hook);

    const std::vector<std::pair<std::string, ui::Stage::Factory>>& Screens() const {
        return screens_;
    }
    /// Sorted by order.
    std::vector<RailEntry> Rail() const;
    std::vector<SettingsSection> Settings() const;
    const std::vector<std::function<void()>>& Startup() const {
        return startup_;
    }
    const std::vector<std::function<void()>>& Frame() const {
        return frame_;
    }
    const std::vector<std::function<bool()>>& QuitHolds() const {
        return quit_holds_;
    }
    const std::vector<std::function<void(ui::Context&)>>& Overlays() const {
        return overlays_;
    }
    const std::vector<std::function<void(int, int)>>& AfterDraw() const {
        return after_draw_;
    }
    const std::vector<std::function<bool(const input::Event&)>>& EventFilters() const {
        return event_filters_;
    }
    const std::vector<std::function<void()>>& Shutdown() const {
        return shutdown_;
    }
    const std::vector<std::function<void(bool)>>& Trims() const {
        return trims_;
    }

private:
    std::vector<std::pair<std::string, ui::Stage::Factory>> screens_;
    std::vector<RailEntry> rail_;
    std::vector<SettingsSection> settings_;
    std::vector<std::function<void()>> startup_, frame_, shutdown_;
    std::vector<std::function<void(bool)>> trims_;
    std::vector<std::function<bool()>> quit_holds_;
    std::vector<std::function<void(ui::Context&)>> overlays_;
    std::vector<std::function<void(int, int)>> after_draw_;
    std::vector<std::function<bool(const input::Event&)>> event_filters_;
};

struct Registrar {
    explicit Registrar(const std::function<void(Registry&)>& fn) {
        fn(Registry::Get());
    }
};

} // namespace den::app

#define DEN_CONCAT_(a, b) a##b
#define DEN_CONCAT(a, b) DEN_CONCAT_(a, b)
#define DEN_REGISTRAR static const ::den::app::Registrar DEN_CONCAT(den_registrar_, __LINE__)

/// DEN_REGISTER_SCREEN("details", DetailsScreen); the class derives from ui::Page.
#define DEN_REGISTER_SCREEN(route, Class)                                                         \
    DEN_REGISTRAR([](::den::app::Registry& r) {                                                   \
        r.AddScreen(route, [] { return std::unique_ptr<::den::ui::Page>(new Class()); });         \
    })
/// DEN_REGISTER_RAIL(20, "Library", "library");
#define DEN_REGISTER_RAIL(order, label, route)                                                    \
    DEN_REGISTRAR([](::den::app::Registry& r) { r.AddRail({order, label, route}); })
/// DEN_REGISTER_SETTINGS(30, "Controllers", [] { return std::vector<ui::RowSpec>{...}; });
#define DEN_REGISTER_SETTINGS(order, title, ...)                                                  \
    DEN_REGISTRAR([](::den::app::Registry& r) { r.AddSettings({order, title, {}, __VA_ARGS__, {}}); })
/// DEN_REGISTER_SETTINGS_GROUP(10, "Appearance", "Theme and layout", 20, "Home", fn);
#define DEN_REGISTER_SETTINGS_GROUP(s_order, s_title, s_sub, g_order, g_title, ...)               \
    DEN_REGISTRAR([](::den::app::Registry& r) {                                                   \
        r.AddSettingsGroup(s_order, s_title, s_sub, {g_order, g_title, __VA_ARGS__});             \
    })
/// DEN_REGISTER_STARTUP([] { ... }); and DEN_REGISTER_FRAME([] { ... });
#define DEN_REGISTER_STARTUP(...)                                                                 \
    DEN_REGISTRAR([](::den::app::Registry& r) { r.AddStartup(__VA_ARGS__); })
#define DEN_REGISTER_FRAME(...)                                                                   \
    DEN_REGISTRAR([](::den::app::Registry& r) { r.AddFrame(__VA_ARGS__); })
#define DEN_REGISTER_QUIT_HOLD(...)                                                               \
    DEN_REGISTRAR([](::den::app::Registry& r) { r.AddQuitHold(__VA_ARGS__); })
#define DEN_REGISTER_OVERLAY(...)                                                                 \
    DEN_REGISTRAR([](::den::app::Registry& r) { r.AddOverlay(__VA_ARGS__); })
#define DEN_REGISTER_AFTER_DRAW(...)                                                                  DEN_REGISTRAR([](::den::app::Registry& r) { r.AddAfterDraw(__VA_ARGS__); })
#define DEN_REGISTER_EVENT_FILTER(...)                                                            \
    DEN_REGISTRAR([](::den::app::Registry& r) { r.AddEventFilter(__VA_ARGS__); })
#define DEN_REGISTER_SHUTDOWN(...)                                                                \
    DEN_REGISTRAR([](::den::app::Registry& r) { r.AddShutdown(__VA_ARGS__); })
#define DEN_REGISTER_TRIM(...)                                                                    \
    DEN_REGISTRAR([](::den::app::Registry& r) { r.AddTrim(__VA_ARGS__); })
