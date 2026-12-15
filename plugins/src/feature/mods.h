// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// What den.mods does on disk (docs/game-mods-api.md), without Lua or the app: looking for
// files in a game's folder, unpacking entries of an archive, copying a plugin's files into a
// game's folder with a record and the originals kept, and setting up Vulkan implicit layers.

#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "den/base/result.h"

namespace den::plugins::feature::mods {

namespace fs = std::filesystem;

inline constexpr std::size_t MAX_NAMES = 16;
inline constexpr std::size_t MAX_FOUND = 64;
inline constexpr int MAX_DEPTH = 8;
inline constexpr std::uint64_t MAX_HASHED = 512ull << 20;
inline constexpr std::size_t MAX_ENTRIES = 32;
inline constexpr std::uint64_t MAX_ENTRY = 512ull << 20;
inline constexpr std::size_t MAX_FILES = 64;
inline constexpr std::uint64_t MAX_APPLY = 1ull << 30;
inline constexpr std::size_t MAX_LAYERS = 8;
inline constexpr std::uint64_t MAX_MANIFEST = 1ull << 20;

/// A Steam app id: up to ten digits.
bool IsAppId(std::string_view text);
/// A file inside a folder as scripts name it: relative, "/" between its parts, no "..", no
/// part that ends with a dot or a space, nothing a drive or a stream could hide behind.
bool IsInnerPath(std::string_view path);
/// One part of such a path.
bool IsPlainName(std::string_view name);

/// The file `to` names in the game's folder. Fails when it leaves the folder, when a part
/// of the way is a link, or when something other than a file is already there.
Result<fs::path> Target(const fs::path& game_dir, std::string_view to);

struct Found {
    std::string path; // relative, "/"
    std::uint64_t size = 0;
    std::string sha256; // empty for a file over MAX_HASHED
};

/// At most MAX_NAMES file names, each with at most one "*".
Status CheckNames(const std::vector<std::string>& names);
/// The files of the folder with those names (compared without case), at most MAX_FOUND, in
/// folders at most MAX_DEPTH deep. Links are neither followed nor listed.
std::vector<Found> Find(const fs::path& dir, const std::vector<std::string>& names,
                        const std::atomic<bool>* cancel = nullptr);

/// The folder name of an archive's unpacked entries: its file name without the archive
/// extension ("lsfg-vk-2.0.tar.xz" -> "lsfg-vk-2.0").
std::string ArchiveStem(std::string_view file_name);
/// Writes those entries of a zip, 7z or tar.xz to `out_dir`/<entry>. Fails for an entry the
/// archive does not have, one that is a link, one over MAX_ENTRY, or when they need more
/// than `room` bytes.
Status Unpack(const fs::path& archive, const std::vector<std::string>& entries, const fs::path& out_dir,
              std::uint64_t room, const std::function<bool()>& cancelled = {});

struct Order {
    fs::path from;
    std::string to;      // relative in the game's folder
    std::string keep_as; // or empty: a file name the replaced file is also kept under, beside `to`

    Order() = default;
    Order(fs::path from_, std::string to_, std::string keep_as_ = {})
        : from(std::move(from_)), to(std::move(to_)), keep_as(std::move(keep_as_)) {}
};

struct Planned {
    std::string to;
    bool replaces = false; // a file of the game is there now
    std::uint64_t size = 0;
    std::string keep; // the kept copy's path in the game's folder, or empty
};

struct FileState {
    std::string to;
    bool intact = false; // still the file the app wrote
};

struct Applied {
    std::string name;
    std::int64_t time = 0;
    bool complete = false; // false: the apply was cut short
    std::vector<FileState> files;
};

struct LayerOrder {
    fs::path manifest, library;
};

struct LayerState {
    std::int64_t time = 0;
    std::vector<std::string> manifests; // the file names in the layer folder
    bool intact = false;
};

/// The records of one plugin: <data>/mods/<plugin id>.
class Store {
public:
    explicit Store(fs::path root) : root_(std::move(root)) {}

    /// Checks an apply and says for each file whether it is new or replaces one.
    Result<std::vector<Planned>> Plan(const std::string& appid, const fs::path& game_dir,
                                      const std::vector<Order>& files) const;
    /// Undoes an earlier apply to the game, writes the record, keeps the originals, copies.
    /// A failed copy undoes what was done. `cut` returning true stops at once and leaves
    /// things as they are, as when the app is closed: Remove undoes that too.
    Status Apply(const std::string& appid, const std::string& name, const fs::path& game_dir,
                 const std::vector<Order>& files, std::int64_t time, const std::function<bool()>& cut = {});
    std::optional<Applied> State(const std::string& appid) const;
    /// The name of what is applied to the game, without looking at the game's files.
    std::optional<std::string> Name(const std::string& appid) const;
    /// Deletes added files and puts originals back where the file is still the one the app
    /// wrote. Returns the files left alone. On failure the record stays.
    Result<std::vector<std::string>> Remove(const std::string& appid);
    /// The games with a record.
    std::vector<std::string> Games() const;

    /// The manifest file names an ApplyLayer would write; fails for what it would refuse.
    Result<std::vector<std::string>> PlanLayer(const std::string& name, const std::vector<LayerOrder>& layers,
                                               const std::string& plugin) const;
    /// Copies the libraries to <root>/layers/<name>/ and writes each manifest to
    /// `manifest_dir`/emuden-<plugin>-<file> with library_path set to the copy.
    Status ApplyLayer(const std::string& name, const std::vector<LayerOrder>& layers, const fs::path& manifest_dir,
                      const std::string& plugin, std::int64_t time);
    std::optional<LayerState> Layer(const std::string& name) const;
    Status RemoveLayer(const std::string& name);
    std::vector<std::string> Layers() const;

    /// Everything the plugin applied and every layer it set up, undone. `notes` name what
    /// could not be.
    Status RemoveAll();
    std::size_t Count() const {
        return Games().size() + Layers().size();
    }

private:
    fs::path root_;
};

/// A layer's name as scripts give it: letters, digits, ".", "-" and "_", at most 48.
bool IsLayerName(std::string_view name);
/// The manifest with every library_path set to `library_path` and nothing else changed.
/// Fails for text that is not a Vulkan layer manifest, or whose layer has no
/// disable_environment (it could not be switched off per game).
Result<std::string> RewriteLayerManifest(std::string_view text, std::string_view library_path);

// --- Per-title console mods (Switch 2 / Switch Atmosphere-style directory layout) ---

inline constexpr std::size_t MAX_TITLE_MOD_FILES = 4096;
inline constexpr std::uint64_t MAX_TITLE_MOD_BYTES = 2ull << 30; // 2 GiB per mod install
inline constexpr std::size_t MAX_TITLE_SUBMODS = 128;

/// Supported title-mod system id ("switch2" or "switch").
bool IsTitleModSystem(std::string_view system);
/// Normalizes "switch2:0400..." / "switch:0100..." / "0400..." to 16-char uppercase hex.
Result<std::string> NormalizeTitleId(std::string_view raw);
/// A safe per-title mod folder id: [A-Za-z0-9][A-Za-z0-9._-]{0,79}, no trailing '.' or ' '.
bool IsModId(std::string_view mod_id);

struct ModSubmodEntry {
    std::string archive_path; // exact ZipEntry::name inside the archive
    std::string dest_path;    // normalized relative path inside <mod_id>/ (e.g. "romfs/a.bin")
};

struct ModSubmod {
    std::string id;
    std::string name;
    std::size_t file_count = 0;
    std::uint64_t total_size = 0;
    bool has_romfs = false;
    bool has_exefs = false;
    bool has_patches = false;
    std::vector<ModSubmodEntry> entries;
};

struct ModArchiveInfo {
    std::string format;            // "zip" or "7z"
    std::string detected_title_id; // 16-char uppercase hex if found in atmosphere/contents/<tid>/
    std::size_t total_files = 0;
    std::uint64_t total_size = 0;
    std::vector<ModSubmod> submods;
};

/// Inspects a .zip or .7z mod archive, rejecting unsafe paths (.. / absolute / symlinks / encrypted)
/// and discovering selectable Atmosphere-style sub-mods (romfs/, exefs/, patches/, .ips, .pchtxt).
Result<ModArchiveInfo> InspectModArchive(const fs::path& archive);

struct InstalledTitleMod {
    std::string mod_id;
    std::string name;
    std::string version;
    std::string source;
    bool enabled = true;
    std::int64_t installed_at = 0;
    std::vector<std::string> selected_submods;
    std::vector<std::string> available_submods;
    std::string archive; // relative to title dir (e.g. ".archives/<mod_id>.zip"), or empty
    bool can_change_mods = false;
};

struct TitleModInstallOrder {
    std::string system;
    std::string title_id;
    std::string mod_id;
    std::string name;
    std::string version;
    std::string source;
    fs::path archive_path;
    std::vector<std::string> selected_submods; // empty = select all sub-mods in the archive
    std::int64_t time = 0;
};

struct TitleModInstallResult {
    std::string mod_id;
    std::string title_id;
    bool enabled = true;
    std::size_t files_extracted = 0;
    std::vector<std::string> selected_submods;
    std::vector<std::string> available_submods;
};

/// Manages Atmosphere-style per-title mods under <root>/<system>/<TITLE_ID_UPPER_HEX>/
/// with enabled.json (load order + metadata) and per-mod .disabled markers.
class TitleModStore {
public:
    explicit TitleModStore(fs::path root) : root_(std::move(root)) {}

    Result<std::vector<InstalledTitleMod>> ListInstalled(const std::string& system,
                                                         const std::string& title_id) const;
    Result<TitleModInstallResult> InstallArchive(const TitleModInstallOrder& order,
                                                 const std::function<bool()>& cancelled = {});
    Status SetEnabled(const std::string& system, const std::string& title_id,
                      const std::string& mod_id, bool enabled);
    Result<TitleModInstallResult> UpdateSelection(const std::string& system, const std::string& title_id,
                                                  const std::string& mod_id,
                                                  const std::vector<std::string>& selected_submods,
                                                  const std::function<bool()>& cancelled = {});
    Status Uninstall(const std::string& system, const std::string& title_id,
                     const std::string& mod_id);

    /// Directory for a normalized title: <root>/<system>/<TITLE_ID_UPPER_HEX>.
    Result<fs::path> TitleDir(const std::string& system, const std::string& title_id) const;

private:
    fs::path root_;
};

} // namespace den::plugins::feature::mods
