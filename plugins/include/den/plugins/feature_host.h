// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Feature plugins: packages of Lua scripts from the signed plugin index that add a page to
// the app (docs/feature-plugins.md). The host lists, installs and runs them; a script only
// reaches what its manifest declares and the user granted.

#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "den/base/jobs.h"
#include "den/base/json.h"
#include "den/base/result.h"
#include "den/plugins/feature_ui.h"
#include "den/plugins/host.h"

namespace den::library {
class Library;
}

namespace den::plugins {

class AchievementServices;
class SyncLink;
class TuneServices;
class ModServices;

/// Package kinds the feature host installs: "feature" (a script) and "interface" (data only:
/// looks for the Home screen, layouts of the quick settings and themes, docs/interface-plugins.md,
/// docs/quick-settings.md and docs/themes.md in emuden-plugins).
inline constexpr const char* KIND_FEATURE = "feature";
inline constexpr const char* KIND_INTERFACE = "interface";
inline constexpr const char* KIND_GPU_DRIVER = "gpu-driver";
/// What an interface plugin offers, by the capabilities it needs.
inline constexpr const char* NEED_HOME_INTERFACE = "interface.1";
inline constexpr const char* NEED_QUICK_SETTINGS = "quick_settings.1";
inline constexpr const char* NEED_HOME_INTERFACES = "interfaces.1"; // several Home looks
inline constexpr const char* NEED_THEMES = "themes.1";
/// A language pack: the app's texts in one language (docs/language-packs.md in emuden-plugins).
inline constexpr const char* NEED_LANGUAGES = "languages.1";
/// The texts file of a language pack, in the package's folder.
inline constexpr const char* LANGUAGE_STRINGS_FILE = "strings.json";

struct PermissionLine {
    std::string permission, text;
};

struct FeaturePlugin {
    std::string id, name, version, publisher, summary, source_name;
    std::string kind = KIND_FEATURE; // or KIND_INTERFACE: data for the Home screen, nothing to open
    std::filesystem::path icon; // empty until installed or fetched
    std::filesystem::path dir;  // installed: the package's folder
    enum class Trust { Official, ThirdParty, Developer } trust = Trust::Official;
    bool installed = false, update_available = false, running = false;
    bool needs_consent = false; // install or update asks for permissions not yet granted
    std::vector<PermissionLine> permissions, new_permissions;
    std::vector<std::string> needs;           // the capabilities its manifest names
    std::string language, language_name;      // a language pack: its code ("es") and own name ("Español")
    std::vector<std::string> sync_categories; // a sync provider: what it can keep in step
    std::string sync_listing;                 // and how it lists (feature.sync.listing)
    std::uint64_t data_bytes = 0;
    int applied_mods = 0; // games and Vulkan layers den.mods changed for it
    std::string error; // last script failure, user-facing
};

/// An interface plugin with a look for Home. One that names no capability of what it offers
/// (written before quick settings) is taken as a Home interface.
bool OffersHomeInterface(const FeaturePlugin& plugin);
/// An interface plugin with several Home looks ("interfaces"), picked under Settings, Interface.
bool OffersHomeInterfaces(const FeaturePlugin& plugin);
/// An interface plugin with themes for the whole app ("themes").
bool OffersThemes(const FeaturePlugin& plugin);
/// An interface plugin that is a language pack.
bool OffersLanguage(const FeaturePlugin& plugin);
/// An interface plugin with layouts for the quick settings of the second screen.
bool OffersQuickSettings(const FeaturePlugin& plugin);

class FeatureHost {
public:
    virtual ~FeatureHost() = default;
    virtual std::vector<FeaturePlugin> Plugins() const = 0; // installed first, then available
    virtual std::uint64_t Revision() const = 0;             // list changed
    /// The installed plugins' own texts in an app language ("translations"), and those a
    /// language pack of that language adds for other plugins (plugin_strings.json), which win.
    virtual Texts TranslationsFor(std::string_view /*language*/) const {
        return {};
    }
    /// Fails without consent when the plugin needs it.
    virtual JobPtr Install(const std::string& id, bool consent) = 0;
    /// `undo_mods`: what the plugin applied to games and the Vulkan layers it set up
    /// (den.mods) are undone too; otherwise their records stay.
    virtual JobPtr Remove(const std::string& id, bool delete_data, bool delete_hacks, bool undo_mods = false) = 0;
    /// Starts the script, runs plugin.open. Fails for an interface, which has none.
    virtual Status Open(const std::string& id) = 0;
    /// Starts the script (or focuses a running one) and passes `arg` to plugin.open(arg).
    /// When `arg` is a non-empty JSON object, plugin.open(arg) runs even if the plugin has pages.
    virtual Status Open(const std::string& id, const JsonValue& arg) {
        (void)arg;
        return Open(id);
    }
    virtual void Close(const std::string& id) = 0;  // the page left the stage
    virtual void Reload(const std::string& id) = 0; // developer plugins
    /// Reads the plugins on the device again: those of the developer folder come and go.
    virtual void Rescan() {}
    /// The plugin's page stack, top last; `revision` moves on every change.
    virtual std::vector<PageModel> Pages(const std::string& id, std::uint64_t& revision) const = 0;
    virtual void Send(const std::string& id, UiEvent event) = 0; // never blocks
    virtual void Back(const std::string& id) = 0;                // pops a pushed page
    virtual std::vector<Ask> TakeAsks(const std::string& id) = 0;
    virtual void Answer(std::uint64_t ask_id, bool accepted, const std::string& value = {}) = 0;
    /// A local file for an element's image, or empty while it loads (the revision moves when
    /// ready).
    virtual std::filesystem::path ImagePath(const std::string& id, const std::string& image) = 0;
    /// A file opened with the app: the plugin id that takes it, or empty.
    virtual std::string RouteFile(const std::filesystem::path& file) = 0;
    /// Main thread, every frame: applies what the workers produced.
    virtual void Pump() = 0;

    // Sync providers (docs/sync.md). From any thread.
    /// What den.sync of every provider reaches. Set once, before a provider runs.
    virtual void SetSyncLink(std::shared_ptr<SyncLink> link) {
        (void)link;
    }
    /// Runs plugin.<path...>(args...) of an installed plugin, starting its script without its
    /// page when needed, and hands the results to `done` (on the script's thread). With
    /// `progress` the function gets a progress function (done, total) as its last argument.
    virtual void Invoke(const std::string& id, std::vector<std::string> path, std::vector<JsonValue> args,
                        std::function<void(Result<std::vector<JsonValue>>)> done,
                        std::function<void(double, double)> progress = {},
                        std::shared_ptr<std::atomic<bool>> call_cancel = {}) {
        (void)id;
        (void)path;
        (void)args;
        (void)progress;
        (void)call_cancel;
        done(Status::Fail("this app runs no plugins"));
    }
    /// Lends a file to a plugin until ReturnFile: the text its script names it by
    /// ("sync:<token>"), which den.http.request and den.files.read take.
    virtual std::string LendFile(const std::string& id, const std::filesystem::path& file) {
        (void)id;
        (void)file;
        return {};
    }
    virtual void ReturnFile(const std::string& token) {
        (void)token;
    }
};

struct FeatureConfig {
    std::filesystem::path data_dir;
    Jobs* jobs = nullptr;
    store::Settings* settings = nullptr;
    Host* plugins = nullptr;
    library::Library* library = nullptr;
    std::string app_version;
    /// What den.device.info, den.game and den.steam reach; null: those calls fail.
    std::shared_ptr<TuneServices> tune;
    /// What den.mods reaches; null: those calls fail.
    std::shared_ptr<ModServices> mods;
    /// What den.achievements reaches; null: those calls fail.
    std::shared_ptr<AchievementServices> achievements;
};

std::unique_ptr<FeatureHost> CreateFeatureHost(const FeatureConfig& config);

} // namespace den::plugins
