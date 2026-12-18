// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <filesystem>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "den/base/json.h"
#include "den/store/kv_store.h"

namespace den::store {

/// Key-value settings kept in one JSON file ("settings.json" in the data folder). Keys are
/// dotted ("ui.theme", "player.rewind"). Safe from any thread; a change is written to disk
/// right away, atomically. This is the simple store of the first stage: the SQLite store
/// with sync classes replaces the file, not this interface.
class Settings final : public KvStore {
public:
    explicit Settings(std::filesystem::path file);
    ~Settings() override;

    /// Whether the key has a value in effect: stored, or given by the defaults layer.
    bool Has(const std::string& key) const override;
    /// Whether the file itself holds the key (the user's own choice).
    bool Stored(const std::string& key) const override;
    std::string GetString(const std::string& key, const std::string& fallback = {}) const override;
    bool GetBool(const std::string& key, bool fallback = false) const override;
    double GetNumber(const std::string& key, double fallback = 0) const override;
    std::vector<std::string> GetList(const std::string& key) const override;

    void SetString(const std::string& key, const std::string& value) override;
    void SetBool(const std::string& key, bool value) override;
    void SetNumber(const std::string& key, double value) override;
    void SetList(const std::string& key, const std::vector<std::string>& values) override;
    /// Removes the stored value; a default of the key shows through again.
    void Remove(const std::string& key) override;

    /// Every stored value (the file's object), for sync.
    JsonValue StoredValues() const override;
    /// Stores several values at once, any JSON type, with one write.
    void SetValues(const std::vector<std::pair<std::string, JsonValue>>& values) override;

    /// The defaults layer: values in effect for keys the file does not hold (what suits this
    /// device). Never written to disk; a stored value always wins. Replaces the whole layer.
    void SetDefaults(std::vector<std::pair<std::string, JsonValue>> defaults) override;

    /// True if the most recent flush to disk succeeded.
    bool LastWriteOk() const;

    /// Defers atomic JSON flushes until destroyed (safe to nest).
    class BatchGuard {
    public:
        explicit BatchGuard(Settings& settings);
        ~BatchGuard();
        BatchGuard(const BatchGuard&) = delete;
        BatchGuard& operator=(const BatchGuard&) = delete;

    private:
        Settings& settings_;
    };

private:
    void BeginBatch();
    void EndBatch();
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace den::store
