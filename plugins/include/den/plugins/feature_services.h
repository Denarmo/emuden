// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// What the feature host needs from outside, replaceable in tests: the network, the clock,
// and the patching and library calls behind den.patch and den.library.

#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "den/base/result.h"
#include "den/plugins/feature_host.h"
#include "den/plugins/feature_mods.h"
#include "den/plugins/feature_tune.h"
#include "den/plugins/index.h"
#include "den/plugins/installer.h"

namespace den::plugins {

struct PatchFacts {
    std::string format; // "bps", "xdelta", ...
    std::optional<std::uint64_t> source_size, target_size;
    std::optional<std::uint32_t> source_crc32, target_crc32;
};

struct GameFacts {
    std::string id, name, system;
    std::string cover;   // a local image file, or empty
    std::string hack_of; // the base game's id when this is a hack
    std::uint64_t size = 0;
};

struct HackFacts {
    std::string id, name, base, version, source;
    std::int64_t installed = 0;
};

struct BaseWanted {
    std::vector<std::string> systems; // the systems to look in
    std::optional<std::uint32_t> crc32;
    std::string sha1, md5; // lower-case hex, empty = not asked
    std::optional<std::uint64_t> size;
};

struct HackOrder {
    std::string base_id;
    std::filesystem::path patch;
    std::string title, version, description, plugin, source;
    std::filesystem::path cover;
    bool keep_old = false;
};

struct HackMade {
    GameFacts game;
    std::filesystem::path path;
};

/// A setup of a download (den.downloads, library::downloads::Record).
struct DownloadFacts {
    std::string id, outcome, message, download, console;
    std::int64_t time = 0;
    bool replaced = false, undone = false;
    std::vector<GameFacts> games;   // what went into the library
    std::vector<GameFacts> choices; // outcome "needs_base": the games the patch may be for
};

struct DownloadOrder {
    std::filesystem::path file; // in DownloadsFolder()
    std::string page_title, host, base_id, plugin;
};

/// den.patch and den.library reach the patching module and the library through this. The
/// real one wraps den::patching and den::library::Hacks; tests use a fake.
class FeatureServices {
public:
    virtual ~FeatureServices() = default;
    virtual Result<PatchFacts> InspectPatch(const std::filesystem::path& patch) = 0;
    /// Blocking (hashes candidates): called from a worker thread.
    virtual std::optional<GameFacts> FindBase(const BaseWanted& wanted,
                                              const std::atomic<bool>& cancel) = 0;
    /// The games of these systems ("*" = every system).
    virtual std::vector<GameFacts> Games(const std::vector<std::string>& systems) = 0;
    virtual std::optional<GameFacts> Game(const std::string& id) = 0;
    virtual std::vector<HackFacts> Hacks(const std::string& plugin) = 0;
    virtual Result<HackMade> InstallHack(const HackOrder& order,
                                         const std::function<bool(float)>& progress) = 0;
    virtual Status UpdateHack(const std::string& id, const std::string& plugin,
                              const std::optional<std::string>& title,
                              const std::optional<std::string>& description,
                              const std::filesystem::path& cover) = 0;
    virtual Status RemoveHack(const std::string& id, const std::string& plugin) = 0;

    /// EmuDEN's Downloads folder, where the files of den.web.open{any = true} land; empty
    /// when there is none.
    virtual std::filesystem::path DownloadsFolder() {
        return {};
    }
    /// Blocking: called from a worker thread.
    virtual Result<DownloadFacts> SetUpDownload(const DownloadOrder& order, const std::atomic<bool>& cancel) {
        (void)order;
        (void)cancel;
        return Status::Fail("This app does not set up downloads");
    }
    virtual std::vector<DownloadFacts> DownloadHistory() {
        return {};
    }
    /// Blocking.
    virtual Status UndoDownload(const std::string& id) {
        (void)id;
        return Status::Fail("This app does not set up downloads");
    }
};

/// The services over the app's library (den::patching and den::library::Hacks); null without
/// one. Downloads are set up in `data_dir`/downloads.
std::shared_ptr<FeatureServices> CreateLibraryServices(library::Library* library,
                                                       const std::filesystem::path& data_dir = {});

struct FeatureDeps {
    HttpGetter http;                           // default: pal::HttpGet
    std::shared_ptr<FeatureServices> services; // default: CreateLibraryServices
    std::shared_ptr<TuneServices> tune;         // default: FeatureConfig::tune
    std::shared_ptr<AchievementServices> achievements; // default: FeatureConfig::achievements
    std::shared_ptr<ModServices> mods;          // default: FeatureConfig::mods
    std::filesystem::path bundled_dir;         // default: pal::AssetsDir() / "plugins"
    std::filesystem::path downloads_dir;       // the device's Downloads folder; empty = none
    std::string platform;                      // den.device.platform; default: pal::GetCaps().os
    std::string platform_key;                  // plugin manifests' key; default: pal::GetCaps().platform_key
    /// Whether the device shows web pages inside the app; default: pal::WebView::Available.
    std::function<bool()> web_available;
    std::function<std::int64_t()> now;         // Unix seconds
    /// The signed index of the plugin source; default: the one the console host verified.
    std::function<std::optional<Index>()> index;
    std::string index_url;
    FeaturePlugin::Trust source_trust = FeaturePlugin::Trust::Official;
    std::string source_owner; // a third-party source's namespace
    bool defaults = true;     // false: leave http, bundled_dir and platform as given (tests)
    int idle_seconds = 60;    // a closed plugin's script is dropped after this
    long long instruction_limit = 200'000'000;
};

std::unique_ptr<FeatureHost> CreateFeatureHostWith(const FeatureConfig& config, FeatureDeps deps);

} // namespace den::plugins
