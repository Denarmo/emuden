// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Abstract key-value store boundary so a future SQLite/WAL backend can swap in cleanly
// behind den::store::Settings without changing callers.

#pragma once

#include <string>
#include <utility>
#include <vector>

#include "den/base/json.h"

namespace den::store {

class KvStore {
public:
    virtual ~KvStore() = default;
    virtual bool Has(const std::string& key) const = 0;
    virtual bool Stored(const std::string& key) const = 0;
    virtual std::string GetString(const std::string& key, const std::string& fallback = {}) const = 0;
    virtual bool GetBool(const std::string& key, bool fallback = false) const = 0;
    virtual double GetNumber(const std::string& key, double fallback = 0) const = 0;
    virtual std::vector<std::string> GetList(const std::string& key) const = 0;
    virtual void SetString(const std::string& key, const std::string& value) = 0;
    virtual void SetBool(const std::string& key, bool value) = 0;
    virtual void SetNumber(const std::string& key, double value) = 0;
    virtual void SetList(const std::string& key, const std::vector<std::string>& values) = 0;
    virtual void Remove(const std::string& key) = 0;
    virtual JsonValue StoredValues() const = 0;
    virtual void SetValues(const std::vector<std::pair<std::string, JsonValue>>& values) = 0;
    virtual void SetDefaults(std::vector<std::pair<std::string, JsonValue>> defaults) = 0;
};

} // namespace den::store
