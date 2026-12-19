// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>

#include "den/app/app.h"
#include "den/app/registry.h"

namespace den::app {

Registry& Registry::Get() {
    static Registry registry;
    return registry;
}

void Registry::AddScreen(std::string route, ui::Stage::Factory factory) {
    screens_.emplace_back(std::move(route), std::move(factory));
}

void Registry::AddRail(RailEntry entry) {
    rail_.push_back(std::move(entry));
}

void Registry::AddSettings(SettingsSection section) {
    if (section.groups.empty() && section.rows) {
        section.groups.push_back({0, {}, section.rows});
    }
    settings_.push_back(std::move(section));
}

void Registry::AddSettingsGroup(int section_order, std::string section_title, std::string subtitle,
                                SettingsGroup group) {
    for (SettingsSection& existing : settings_) {
        if (existing.title == section_title) {
            existing.order = std::min(existing.order, section_order);
            if (existing.subtitle.empty() && !subtitle.empty()) {
                existing.subtitle = std::move(subtitle);
            }
            existing.groups.push_back(std::move(group));
            return;
        }
    }
    SettingsSection created;
    created.order = section_order;
    created.title = std::move(section_title);
    created.subtitle = std::move(subtitle);
    created.groups.push_back(std::move(group));
    settings_.push_back(std::move(created));
}

void Registry::AddStartup(std::function<void()> hook) {
    startup_.push_back(std::move(hook));
}

void Registry::AddFrame(std::function<void()> hook) {
    frame_.push_back(std::move(hook));
}

void Registry::AddQuitHold(std::function<bool()> hook) {
    quit_holds_.push_back(std::move(hook));
}

void Registry::AddOverlay(std::function<void(ui::Context&)> draw) {
    overlays_.push_back(std::move(draw));
}

void Registry::AddAfterDraw(std::function<void(int, int)> hook) {
    after_draw_.push_back(std::move(hook));
}

void Registry::AddEventFilter(std::function<bool(const input::Event&)> filter) {
    event_filters_.push_back(std::move(filter));
}

void Registry::AddShutdown(std::function<void()> hook) {
    shutdown_.push_back(std::move(hook));
}

void Registry::AddTrim(std::function<void(bool)> hook) {
    trims_.push_back(std::move(hook));
}

std::vector<RailEntry> Registry::Rail() const {
    std::vector<RailEntry> out = rail_;
    std::stable_sort(out.begin(), out.end(),
                     [](const RailEntry& a, const RailEntry& b) { return a.order < b.order; });
    return out;
}

std::vector<SettingsSection> Registry::Settings() const {
    std::vector<SettingsSection> out;
    for (const SettingsSection& item : settings_) {
        auto it = std::find_if(out.begin(), out.end(),
                               [&](const SettingsSection& s) { return s.title == item.title; });
        if (it == out.end()) {
            SettingsSection copy = item;
            if (copy.groups.empty() && copy.rows) {
                copy.groups.push_back({0, {}, copy.rows});
            }
            out.push_back(std::move(copy));
        } else {
            it->order = std::min(it->order, item.order);
            if (it->subtitle.empty() && !item.subtitle.empty()) {
                it->subtitle = item.subtitle;
            }
            if (!item.groups.empty()) {
                it->groups.insert(it->groups.end(), item.groups.begin(), item.groups.end());
            } else if (item.rows) {
                it->groups.push_back({0, {}, item.rows});
            }
        }
    }
    std::stable_sort(out.begin(), out.end(),
                     [](const SettingsSection& a, const SettingsSection& b) { return a.order < b.order; });
    for (SettingsSection& section : out) {
        std::stable_sort(section.groups.begin(), section.groups.end(),
                         [](const SettingsGroup& a, const SettingsGroup& b) { return a.order < b.order; });
    }
    return out;
}

} // namespace den::app
