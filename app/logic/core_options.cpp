// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "core_options.h"

#include <algorithm>
#include <cctype>

#include "den/base/json.h"

namespace den::app {

namespace {

std::string Plain(const std::string& text) {
    std::string out;
    for (const char c : text) {
        out.push_back(std::isalnum(static_cast<unsigned char>(c)) ? c : '_');
    }
    return out;
}

} // namespace

std::string WriteKnownOptions(const std::vector<KnownOption>& options) {
    JsonValue list = JsonArray();
    for (const KnownOption& option : options) {
        JsonValue values = JsonArray();
        for (const std::string& value : option.values) {
            values.items.push_back(JsonString(value));
        }
        std::vector<std::pair<std::string, JsonValue>> fields = {
            {"key", JsonString(option.key)},
            {"label", JsonString(option.label)},
            {"value", JsonString(option.fallback)},
            {"values", std::move(values)},
        };
        if (!option.category.empty()) {
            fields.emplace_back("category", JsonString(option.category));
        }
        if (!option.help.empty()) {
            fields.emplace_back("help", JsonString(option.help));
        }
        if (option.value_labels.size() == option.values.size() && !option.value_labels.empty()) {
            JsonValue labels = JsonArray();
            for (const std::string& label : option.value_labels) {
                labels.items.push_back(JsonString(label));
            }
            fields.emplace_back("value_labels", std::move(labels));
        }
        list.items.push_back(JsonObject(std::move(fields)));
    }
    return WriteJson(list);
}

std::vector<KnownOption> ParseKnownOptions(std::string_view text) {
    std::vector<KnownOption> out;
    const auto parsed = ParseJson(text);
    if (!parsed) {
        return out;
    }
    for (const JsonValue& item : parsed->items) {
        KnownOption option;
        option.key = item.String("key");
        option.label = item.String("label");
        option.fallback = item.String("value");
        option.category = item.String("category");
        option.help = item.String("help");
        if (const JsonValue* values = item.Find("values")) {
            for (const JsonValue& value : values->items) {
                option.values.push_back(value.string);
            }
        }
        if (const JsonValue* labels = item.Find("value_labels")) {
            for (const JsonValue& label : labels->items) {
                option.value_labels.push_back(label.string);
            }
        }
        if (option.value_labels.size() != option.values.size()) {
            option.value_labels.clear();
        }
        if (!option.key.empty() && !option.values.empty()) {
            out.push_back(std::move(option));
        }
    }
    return out;
}

std::string KnownOptionsFileName(const std::string& core_id) {
    return Plain(core_id) + ".json";
}

std::string OptionKey(const std::string& core_id, const std::string& option_key) {
    return "core_option." + Plain(core_id) + "." + Plain(option_key);
}

std::string GlobalOptionKey(const std::string& core_name, const std::string& option_key) {
    std::string name;
    for (const char c : core_name) {
        if (std::isalnum(static_cast<unsigned char>(c))) {
            name.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
        }
    }
    std::string safe = option_key;
    std::replace(safe.begin(), safe.end(), '.', '_');
    return "core_options." + name + "." + safe;
}

} // namespace den::app
