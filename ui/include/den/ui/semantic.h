// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Lightweight semantic accessibility tree and screen-reader announcement hook.

#pragma once

#include <functional>
#include <string>
#include <vector>

namespace den::ui {

enum class Role {
    Container,
    Text,
    Heading,
    Button,
    ListItem,
    Toggle,
    Slider,
    Dialog,
};

inline const char* RoleName(Role role) {
    switch (role) {
    case Role::Text:
        return "text";
    case Role::Heading:
        return "heading";
    case Role::Button:
        return "button";
    case Role::ListItem:
        return "list_item";
    case Role::Toggle:
        return "toggle";
    case Role::Slider:
        return "slider";
    case Role::Dialog:
        return "dialog";
    case Role::Container:
    default:
        return "container";
    }
}

struct SemanticNode {
    std::string id;
    Role role = Role::Container;
    std::string label;
    std::string value;
    std::string hint;
    bool focused = false;
    bool focusable = false;
    float x = 0, y = 0, w = 0, h = 0;
    std::vector<SemanticNode> children;
};

using AnnounceCallback = std::function<void(const std::string&)>;

/// Registers an optional platform screen-reader announcement sink (e.g. Android
/// View.announceForAccessibility). Safe to leave unset on desktop.
void SetAnnounceCallback(AnnounceCallback cb);
void Announce(const std::string& text);

} // namespace den::ui
