// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Per-title console mods for Switch 2 and Switch: archive inspection (.zip / .7z with
// path-traversal rejection and Atmosphere/multi-variant sub-mod detection), selective
// extraction into <root>/<system>/<TITLE_ID_UPPER_HEX>/<mod_id>/{romfs,exefs,patches}/,
// cached archive retention for "Change mods" re-selection, enable/disable toggles, and
// atomic enabled.json + .disabled marker synchronization with emuden-switch2.

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <fstream>
#include <map>
#include <set>
#include <system_error>

#include "den/base/archive.h"
#include "den/base/files.h"
#include "den/base/hash.h"
#include "den/base/json.h"
#include "den/plugins/title_mods.h"
#include "feature/mods.h"

namespace den::plugins::feature::mods {

namespace {

constexpr const char* ARCHIVES_SUBDIR = ".archives";
constexpr const char* ENABLED_FILE = "enabled.json";
constexpr const char* DISABLED_MARKER = ".disabled";

bool IsHex16(std::string_view text) {
    if (text.size() != 16) {
        return false;
    }
    bool any_nonzero = false;
    for (const char c : text) {
        const bool digit = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
        if (!digit) {
            return false;
        }
        any_nonzero = any_nonzero || (c != '0');
    }
    return any_nonzero;
}

std::string ToUpperHex(std::string_view text) {
    std::string out(text);
    for (char& c : out) {
        if (c >= 'a' && c <= 'f') {
            c = static_cast<char>(c - 'a' + 'A');
        }
    }
    return out;
}

bool IsRarFile(const fs::path& archive) {
    std::ifstream in(archive, std::ios::binary);
    std::array<char, 7> magic{};
    if (!in.read(magic.data(), static_cast<std::streamsize>(magic.size()))) {
        return false;
    }
    static constexpr char RAR_PREFIX[6] = {'R', 'a', 'r', '!', 0x1a, 0x07};
    return std::memcmp(magic.data(), RAR_PREFIX, 6) == 0 && (magic[6] == 0x00 || magic[6] == 0x01);
}

std::vector<std::string> SplitSlash(std::string_view path) {
    std::vector<std::string> parts;
    std::size_t start = 0;
    while (start <= path.size()) {
        const std::size_t slash = path.find('/', start);
        if (slash == std::string_view::npos) {
            parts.emplace_back(path.substr(start));
            break;
        }
        parts.emplace_back(path.substr(start, slash - start));
        start = slash + 1;
    }
    return parts;
}

std::string JoinSlash(const std::vector<std::string>& parts, std::size_t from, std::size_t to) {
    std::string out;
    for (std::size_t i = from; i < to; ++i) {
        if (!out.empty()) {
            out.push_back('/');
        }
        out += parts[i];
    }
    return out;
}

bool IsOsJunk(const std::vector<std::string>& parts) {
    if (parts.empty()) {
        return true;
    }
    if (EqualsNoCase(parts.front(), "__MACOSX")) {
        return true;
    }
    const std::string& leaf = parts.back();
    return EqualsNoCase(leaf, ".DS_Store") || EqualsNoCase(leaf, "Thumbs.db") ||
           EqualsNoCase(leaf, "desktop.ini") || leaf.starts_with("._");
}

bool HasExtensionNoCase(std::string_view name, std::string_view ext) {
    return name.size() > ext.size() && EqualsNoCase(name.substr(name.size() - ext.size()), ext);
}

// Strips trailing Atmosphere/Switch mod wrapper folders from a prefix (e.g.
// ".../sdmc/atmosphere/contents/0400486024DEC000" or ".../contents/0400..." or
// ".../load/0400...", bare "<16-hex>", or ".../sdmc/atmosphere"), recording any
// discovered 16-hex title id.
void StripAtmosphereWrapper(std::vector<std::string>& prefix, std::string& detected_title_id) {
    while (!prefix.empty()) {
        if (IsHex16(prefix.back())) {
            if (detected_title_id.empty()) {
                detected_title_id = ToUpperHex(prefix.back());
            }
            prefix.pop_back();
            if (!prefix.empty() && (EqualsNoCase(prefix.back(), "contents") || EqualsNoCase(prefix.back(), "titles") ||
                                    EqualsNoCase(prefix.back(), "load"))) {
                prefix.pop_back();
                if (!prefix.empty() &&
                    (EqualsNoCase(prefix.back(), "atmosphere") || EqualsNoCase(prefix.back(), "mods") ||
                     EqualsNoCase(prefix.back(), "reinx") || EqualsNoCase(prefix.back(), "sxos"))) {
                    prefix.pop_back();
                    if (!prefix.empty() && EqualsNoCase(prefix.back(), "sdmc")) {
                        prefix.pop_back();
                    }
                }
            }
            continue;
        }
        if (EqualsNoCase(prefix.back(), "atmosphere") || EqualsNoCase(prefix.back(), "reinx") ||
            EqualsNoCase(prefix.back(), "sxos") || EqualsNoCase(prefix.back(), "sdmc")) {
            prefix.pop_back();
            continue;
        }
        break;
    }
}

std::string CleanSubmodLabel(std::string_view id) {
    if (id.empty() || id == "default") {
        return "Main Mod";
    }
    std::string out(id);
    for (char& c : out) {
        if (c == '_') {
            c = ' ';
        }
    }
    return out;
}

bool IsShownModName(std::string_view name) {
    return !name.empty() && name.size() <= 120 &&
           std::none_of(name.begin(), name.end(), [](char c) { return static_cast<unsigned char>(c) < 0x20; });
}

struct TitleRecord {
    std::string title_id;
    std::vector<std::string> enabled_order;
    std::map<std::string, InstalledTitleMod> mods;
};

JsonValue StringArrayJson(const std::vector<std::string>& items) {
    JsonValue out = JsonArray();
    for (const std::string& item : items) {
        out.items.push_back(JsonString(item));
    }
    return out;
}

std::vector<std::string> ReadStringArray(const JsonValue* list) {
    std::vector<std::string> out;
    if (list == nullptr || list->kind != JsonValue::Kind::Array) {
        return out;
    }
    for (const JsonValue& item : list->items) {
        if (item.kind == JsonValue::Kind::String && !item.string.empty()) {
            out.push_back(item.string);
        }
    }
    return out;
}

TitleRecord ReadTitleRecord(const fs::path& title_dir, const std::string& title_id) {
    TitleRecord record;
    record.title_id = title_id;
    const auto text = ReadTextFile(title_dir / ENABLED_FILE);
    const auto root = text ? ParseJson(*text) : std::nullopt;
    if (!root || root->kind != JsonValue::Kind::Object) {
        return record;
    }
    record.enabled_order = ReadStringArray(root->Find("enabled"));
    if (const JsonValue* mods = root->Find("mods"); mods != nullptr && mods->kind == JsonValue::Kind::Object) {
        for (const auto& [mod_id, item] : mods->members) {
            if (!IsModId(mod_id) || item.kind != JsonValue::Kind::Object) {
                continue;
            }
            InstalledTitleMod mod;
            mod.mod_id = mod_id;
            mod.name = item.String("name");
            if (mod.name.empty()) {
                mod.name = mod_id;
            }
            mod.version = item.String("version");
            mod.source = item.String("source");
            if (const JsonValue* en = item.Find("enabled"); en != nullptr && en->kind == JsonValue::Kind::Bool) {
                mod.enabled = en->boolean;
            }
            if (const JsonValue* ts = item.Find("installed_at");
                ts != nullptr && ts->kind == JsonValue::Kind::Number) {
                mod.installed_at = static_cast<std::int64_t>(ts->number);
            }
            mod.selected_submods = ReadStringArray(item.Find("selected_submods"));
            mod.available_submods = ReadStringArray(item.Find("available_submods"));
            mod.archive = item.String("archive");
            record.mods[mod_id] = std::move(mod);
        }
    }
    return record;
}

bool WriteTitleRecord(const fs::path& title_dir, const TitleRecord& record) {
    std::error_code ec;
    if (record.mods.empty()) {
        fs::remove(title_dir / ENABLED_FILE, ec);
        return true;
    }
    fs::create_directories(title_dir, ec);
    if (ec) {
        return false;
    }
    // Keep enabled_order consistent with mods[id].enabled == true.
    std::vector<std::string> enabled;
    std::set<std::string> seen;
    for (const std::string& id : record.enabled_order) {
        const auto it = record.mods.find(id);
        if (it != record.mods.end() && it->second.enabled && seen.insert(id).second) {
            enabled.push_back(id);
        }
    }
    for (const auto& [id, mod] : record.mods) {
        if (mod.enabled && seen.insert(id).second) {
            enabled.push_back(id);
        }
    }
    JsonValue mods_obj = JsonObject();
    for (const auto& [id, mod] : record.mods) {
        JsonValue entry = JsonObject({
            {"name", JsonString(mod.name)},
            {"version", JsonString(mod.version)},
            {"source", JsonString(mod.source)},
            {"enabled", JsonBool(mod.enabled)},
            {"installed_at", JsonNumber(static_cast<double>(mod.installed_at))},
            {"selected_submods", StringArrayJson(mod.selected_submods)},
            {"available_submods", StringArrayJson(mod.available_submods)},
            {"archive", JsonString(mod.archive)},
        });
        mods_obj.members.emplace_back(id, std::move(entry));
    }
    const JsonValue root = JsonObject({
        {"version", JsonNumber(1)},
        {"title_id", JsonString(record.title_id)},
        {"enabled", StringArrayJson(enabled)},
        {"mods", std::move(mods_obj)},
    });
    return WriteFileAtomic(title_dir / ENABLED_FILE, WriteJson(root));
}

bool SyncDisabledMarker(const fs::path& mod_dir, bool enabled) {
    std::error_code ec;
    const fs::path marker = mod_dir / DISABLED_MARKER;
    if (enabled) {
        fs::remove(marker, ec);
        return !ec || !fs::exists(marker, ec);
    }
    return WriteFileAtomic(marker, "disabled\n");
}

bool LooksLikeModDir(const fs::path& dir) {
    for (const fs::path& entry : ListDirectory(dir)) {
        const std::string name = PathToUtf8(entry.filename());
        if (EqualsNoCase(name, "romfs") || EqualsNoCase(name, "exefs") || EqualsNoCase(name, "patches") ||
            EqualsNoCase(name, "cheats") || HasExtensionNoCase(name, ".ips") || HasExtensionNoCase(name, ".pchtxt")) {
            return true;
        }
    }
    return false;
}

bool IsSafeArchiveRel(std::string_view rel) {
    if (!rel.starts_with(".archives/")) {
        return false;
    }
    const std::string_view leaf = rel.substr(std::strlen(".archives/"));
    return IsPlainName(leaf);
}

Status ExtractSelectedSubmods(const fs::path& archive, const ModArchiveInfo& info,
                              const std::vector<std::string>& selected_ids, const fs::path& staging_dir,
                              std::size_t& files_extracted, const std::function<bool()>& cancelled) {
    std::map<std::string, const ModSubmod*> by_id;
    for (const ModSubmod& sub : info.submods) {
        by_id[sub.id] = &sub;
    }
    std::vector<const ModSubmod*> chosen;
    std::set<std::string> seen;
    for (const std::string& id : selected_ids) {
        const auto it = by_id.find(id);
        if (it == by_id.end()) {
            return Status::Fail("unknown sub-mod selection: " + id);
        }
        if (seen.insert(id).second) {
            chosen.push_back(it->second);
        }
    }
    if (chosen.empty()) {
        return Status::Fail("select at least one sub-mod to install");
    }

    const std::unique_ptr<ArchiveReader> reader = ArchiveReader::Open(archive);
    if (!reader) {
        return Status::Fail("the mod archive could not be opened");
    }
    std::map<std::string, const ZipEntry*> entry_map;
    for (const ZipEntry& entry : reader->Entries()) {
        entry_map[entry.name] = &entry;
    }

    std::error_code ec;
    fs::remove_all(staging_dir, ec);
    fs::create_directories(staging_dir, ec);
    if (ec) {
        return Status::Fail("could not create staging folder for mod");
    }

    // Build extraction plan preserving selection order (later selection overrides earlier on collision).
    std::vector<std::pair<const ZipEntry*, std::string>> plan;
    std::uint64_t total_bytes = 0;
    for (const ModSubmod* sub : chosen) {
        for (const ModSubmodEntry& item : sub->entries) {
            if (!IsInnerPath(item.dest_path)) {
                fs::remove_all(staging_dir, ec);
                return Status::Fail("unsafe target path inside mod: " + item.dest_path);
            }
            const auto found = entry_map.find(item.archive_path);
            if (found == entry_map.end()) {
                fs::remove_all(staging_dir, ec);
                return Status::Fail("archive entry disappeared: " + item.archive_path);
            }
            const ZipEntry* entry = found->second;
            if (entry->symlink || entry->encrypted || !CanExtractArchiveEntry(*entry)) {
                fs::remove_all(staging_dir, ec);
                return Status::Fail("refused archive entry: " + entry->name);
            }
            total_bytes += entry->size;
            if (total_bytes > MAX_TITLE_MOD_BYTES || plan.size() >= MAX_TITLE_MOD_FILES) {
                fs::remove_all(staging_dir, ec);
                return Status::Fail("the selected mod files exceed the size or file-count limit");
            }
            plan.emplace_back(entry, item.dest_path);
        }
    }

    files_extracted = 0;
    for (const auto& [entry, dest_rel] : plan) {
        if (cancelled && cancelled()) {
            fs::remove_all(staging_dir, ec);
            return Status::Fail("cancelled");
        }
        const Result<fs::path> target = Target(staging_dir, dest_rel);
        if (!target) {
            fs::remove_all(staging_dir, ec);
            return target.status();
        }
        fs::create_directories(target.value().parent_path(), ec);
        if (ec) {
            fs::remove_all(staging_dir, ec);
            return Status::Fail("could not create mod subfolder");
        }
        fs::remove(target.value(), ec);
        const Status written = reader->Extract(*entry, target.value(), cancelled);
        if (!written.ok) {
            fs::remove_all(staging_dir, ec);
            return Status::Fail(entry->name + ": " + written.error);
        }
        ++files_extracted;
    }
    return {};
}

Status SwapStagingDir(const fs::path& staging_dir, const fs::path& mod_dir) {
    std::error_code ec;
    const fs::path backup_dir = mod_dir.parent_path() / (".bak-" + PathToUtf8(mod_dir.filename()));
    fs::remove_all(backup_dir, ec);
    const bool had_old = fs::exists(fs::symlink_status(mod_dir, ec));
    if (had_old) {
        fs::rename(mod_dir, backup_dir, ec);
        if (ec) {
            fs::remove_all(staging_dir, ec);
            return Status::Fail("could not replace existing mod folder (is the game running?)");
        }
    }
    fs::rename(staging_dir, mod_dir, ec);
    if (ec) {
        if (had_old) {
            std::error_code restore_ec;
            fs::rename(backup_dir, mod_dir, restore_ec);
        }
        fs::remove_all(staging_dir, ec);
        return Status::Fail("could not finalize mod installation");
    }
    if (had_old) {
        fs::remove_all(backup_dir, ec);
    }
    return {};
}

} // namespace

bool IsTitleModSystem(std::string_view system) {
    return system == "switch2" || system == "switch";
}

Result<std::string> NormalizeTitleId(std::string_view raw) {
    std::string_view value = raw;
    if (value.size() > 8 && EqualsNoCase(value.substr(0, 8), "switch2:")) {
        value = value.substr(8);
    } else if (value.size() > 7 && EqualsNoCase(value.substr(0, 7), "switch:")) {
        value = value.substr(7);
    }
    if (!IsHex16(value)) {
        return Status::Fail("title_id must be a 16-digit hex Switch/Switch 2 title ID");
    }
    return ToUpperHex(value);
}

bool IsModId(std::string_view mod_id) {
    if (mod_id.empty() || mod_id.size() > 80 || mod_id == "." || mod_id == "..") {
        return false;
    }
    const unsigned char first = static_cast<unsigned char>(mod_id.front());
    if (std::isalnum(first) == 0) {
        return false;
    }
    if (mod_id.back() == '.' || mod_id.back() == ' ') {
        return false;
    }
    return std::all_of(mod_id.begin(), mod_id.end(), [](char c) {
        const unsigned char u = static_cast<unsigned char>(c);
        return std::isalnum(u) != 0 || c == '.' || c == '-' || c == '_';
    });
}

Result<ModArchiveInfo> InspectModArchive(const fs::path& archive) {
    std::error_code ec;
    const fs::file_status st = fs::symlink_status(archive, ec);
    if (ec || !fs::is_regular_file(st)) {
        return Status::Fail("there is no such mod archive");
    }
    if (IsRarFile(archive)) {
        return Status::Fail("RAR archives are not supported yet; pick a .zip or .7z download");
    }
    const std::unique_ptr<ArchiveReader> reader = ArchiveReader::Open(archive);
    if (!reader) {
        return Status::Fail("the file is not a supported .zip or .7z archive");
    }

    struct RawItem {
        std::vector<std::string> group_parts;
        std::string archive_path;
        std::string dest_path;
        std::uint64_t size = 0;
        bool is_romfs = false;
        bool is_exefs = false;
        bool is_patches = false;
    };

    ModArchiveInfo info;
    info.format = IsSevenZip(archive) ? "7z" : "zip";
    std::vector<RawItem> matched;

    for (const ZipEntry& entry : reader->Entries()) {
        if (entry.symlink) {
            return Status::Fail("archive contains a symlink: " + entry.name);
        }
        if (entry.encrypted) {
            return Status::Fail("encrypted archives are not supported");
        }
        if (!CanExtractArchiveEntry(entry)) {
            return Status::Fail(ArchiveEntryRefusal(archive, entry));
        }
        if (!IsInnerPath(entry.name)) {
            return Status::Fail("archive contains an unsafe path: " + entry.name);
        }
        if (entry.size > MAX_ENTRY) {
            return Status::Fail(entry.name + " is too large");
        }
        const std::vector<std::string> parts = SplitSlash(entry.name);
        if (IsOsJunk(parts)) {
            continue;
        }

        // Case 1: Entry lies inside romfs/, exefs/, patches/, or exefs_patches/.
        std::optional<std::size_t> root_idx;
        std::string canonical_root;
        for (std::size_t i = 0; i + 1 < parts.size(); ++i) {
            if (EqualsNoCase(parts[i], "romfs")) {
                root_idx = i;
                canonical_root = "romfs";
                break;
            }
            if (EqualsNoCase(parts[i], "exefs")) {
                root_idx = i;
                canonical_root = "exefs";
                break;
            }
            if (EqualsNoCase(parts[i], "patches") || EqualsNoCase(parts[i], "exefs_patches")) {
                root_idx = i;
                canonical_root = "patches";
                break;
            }
            if (EqualsNoCase(parts[i], "cheats") &&
                (HasExtensionNoCase(parts.back(), ".txt") || HasExtensionNoCase(parts.back(), ".cht"))) {
                root_idx = i;
                canonical_root = "cheats";
                break;
            }
        }
        if (root_idx) {
            std::vector<std::string> prefix(parts.begin(), parts.begin() + static_cast<std::ptrdiff_t>(*root_idx));
            StripAtmosphereWrapper(prefix, info.detected_title_id);
            std::string dest;
            const std::string& leaf = parts.back();
            const bool is_patch_file = HasExtensionNoCase(leaf, ".ips") || HasExtensionNoCase(leaf, ".pchtxt");
            if (canonical_root == "patches" && is_patch_file && *root_idx + 2 < parts.size()) {
                // Atmosphere exefs_patches/<patch_name>/<build_id>.ips: flatten the patch file into
                // patches/<leaf> so emuden-switch2's non-recursive patch scanner always loads it,
                // while keeping <patch_name> as the sub-mod group if multiple variants exist.
                for (std::size_t j = *root_idx + 1; j + 1 < parts.size(); ++j) {
                    prefix.push_back(parts[j]);
                }
                dest = "patches/" + leaf;
            } else {
                dest = canonical_root + "/" + JoinSlash(parts, *root_idx + 1, parts.size());
            }
            if (!IsInnerPath(dest)) {
                return Status::Fail("archive contains an unsafe target path: " + entry.name);
            }
            RawItem item;
            item.group_parts = std::move(prefix);
            item.archive_path = entry.name;
            item.dest_path = dest;
            item.size = entry.size;
            item.is_romfs = canonical_root == "romfs";
            item.is_exefs = canonical_root == "exefs";
            item.is_patches = canonical_root == "patches";
            matched.push_back(std::move(item));
            continue;
        }

        // Case 2: Loose patch/executable files (.ips, .pchtxt, .nso, .npdm) outside romfs/exefs/patches.
        const std::string& leaf = parts.back();
        const bool is_patch = HasExtensionNoCase(leaf, ".ips") || HasExtensionNoCase(leaf, ".pchtxt");
        const bool is_exefs_bin = HasExtensionNoCase(leaf, ".nso") || HasExtensionNoCase(leaf, ".npdm");
        if (is_patch || is_exefs_bin) {
            std::vector<std::string> prefix(parts.begin(), parts.end() - 1);
            StripAtmosphereWrapper(prefix, info.detected_title_id);
            const std::string dest = std::string(is_exefs_bin ? "exefs/" : "patches/") + leaf;
            if (!IsInnerPath(dest)) {
                return Status::Fail("archive contains an unsafe target path: " + entry.name);
            }
            RawItem item;
            item.group_parts = std::move(prefix);
            item.archive_path = entry.name;
            item.dest_path = dest;
            item.size = entry.size;
            item.is_exefs = is_exefs_bin;
            item.is_patches = is_patch;
            matched.push_back(std::move(item));
        }
    }

    if (matched.empty()) {
        return Status::Fail("no Switch mod files (romfs, exefs, patches, .ips or .pchtxt) were found in the archive");
    }

    // If multiple distinct sub-mods share a single top-level wrapper folder (e.g.
    // "PackName/60fps/..." and "PackName/HUD/..."), strip the shared wrapper folder(s)
    // so users see clean variant names.
    auto distinct_keys = [&]() {
        std::set<std::string> keys;
        for (const RawItem& item : matched) {
            keys.insert(JoinSlash(item.group_parts, 0, item.group_parts.size()));
        }
        return keys;
    };
    while (true) {
        const std::set<std::string> keys = distinct_keys();
        if (keys.size() <= 1) {
            break;
        }
        bool all_have_prefix = true;
        std::string first;
        for (const RawItem& item : matched) {
            if (item.group_parts.size() < 2) {
                all_have_prefix = false;
                break;
            }
            if (first.empty()) {
                first = item.group_parts.front();
            } else if (!EqualsNoCase(first, item.group_parts.front())) {
                all_have_prefix = false;
                break;
            }
        }
        if (!all_have_prefix) {
            break;
        }
        for (RawItem& item : matched) {
            item.group_parts.erase(item.group_parts.begin());
        }
    }

    std::map<std::string, ModSubmod> grouped;
    for (const RawItem& item : matched) {
        const std::string raw_key = JoinSlash(item.group_parts, 0, item.group_parts.size());
        const std::string key = raw_key.empty() ? "default" : raw_key;
        ModSubmod& sub = grouped[key];
        if (sub.id.empty()) {
            sub.id = key;
            sub.name = CleanSubmodLabel(key);
        }
        sub.file_count += 1;
        sub.total_size += item.size;
        sub.has_romfs = sub.has_romfs || item.is_romfs;
        sub.has_exefs = sub.has_exefs || item.is_exefs;
        sub.has_patches = sub.has_patches || item.is_patches;
        sub.entries.push_back({item.archive_path, item.dest_path});
        info.total_files += 1;
        info.total_size += item.size;
    }

    if (grouped.size() > MAX_TITLE_SUBMODS) {
        return Status::Fail("the archive has too many sub-mods (limit is 128)");
    }
    if (info.total_files > MAX_TITLE_MOD_FILES || info.total_size > MAX_TITLE_MOD_BYTES) {
        return Status::Fail("the mod archive exceeds the file count or size limit");
    }

    for (auto& [key, sub] : grouped) {
        info.submods.push_back(std::move(sub));
    }
    return info;
}

Result<fs::path> TitleModStore::TitleDir(const std::string& system, const std::string& title_id) const {
    if (!IsTitleModSystem(system)) {
        return Status::Fail("unsupported console for title mods: " + system);
    }
    const Result<std::string> normalized = NormalizeTitleId(title_id);
    if (!normalized) {
        return normalized.status();
    }
    return root_ / PathFromUtf8(system) / PathFromUtf8(normalized.value());
}

Result<std::vector<InstalledTitleMod>> TitleModStore::ListInstalled(const std::string& system,
                                                                    const std::string& title_id) const {
    const Result<std::string> normalized = NormalizeTitleId(title_id);
    if (!normalized) {
        return normalized.status();
    }
    const Result<fs::path> dir = TitleDir(system, normalized.value());
    if (!dir) {
        return dir.status();
    }
    std::vector<InstalledTitleMod> out;
    if (!IsDirectory(dir.value())) {
        return out;
    }
    TitleRecord record = ReadTitleRecord(dir.value(), normalized.value());
    std::set<std::string> emitted;

    auto push_mod = [&](InstalledTitleMod mod) {
        const fs::path mod_dir = dir.value() / PathFromUtf8(mod.mod_id);
        if (!IsDirectory(mod_dir)) {
            return;
        }
        mod.can_change_mods = !mod.archive.empty() && IsSafeArchiveRel(mod.archive) &&
                              IsRegularFile(dir.value() / PathFromUtf8(mod.archive)) &&
                              mod.available_submods.size() > 1;
        out.push_back(std::move(mod));
    };

    for (const std::string& id : record.enabled_order) {
        const auto it = record.mods.find(id);
        if (it != record.mods.end() && emitted.insert(id).second) {
            push_mod(it->second);
        }
    }
    for (const auto& [id, mod] : record.mods) {
        if (emitted.insert(id).second) {
            push_mod(mod);
        }
    }

    // Surface manually-placed Atmosphere mod folders not yet tracked in enabled.json.
    std::vector<fs::path> entries = ListDirectory(dir.value());
    std::sort(entries.begin(), entries.end());
    for (const fs::path& entry : entries) {
        const std::string name = PathToUtf8(entry.filename());
        if (name.empty() || name.front() == '.' || !IsModId(name) || emitted.contains(name)) {
            continue;
        }
        if (IsDirectory(entry) && LooksLikeModDir(entry)) {
            InstalledTitleMod manual;
            manual.mod_id = name;
            manual.name = CleanSubmodLabel(name);
            manual.enabled = !IsRegularFile(entry / DISABLED_MARKER);
            manual.can_change_mods = false;
            out.push_back(std::move(manual));
        }
    }
    return out;
}

Result<TitleModInstallResult> TitleModStore::InstallArchive(const TitleModInstallOrder& order,
                                                            const std::function<bool()>& cancelled) {
    if (!IsTitleModSystem(order.system)) {
        return Status::Fail("unsupported console for title mods: " + order.system);
    }
    const Result<std::string> normalized = NormalizeTitleId(order.title_id);
    if (!normalized) {
        return normalized.status();
    }
    if (!IsModId(order.mod_id)) {
        return Status::Fail("mod_id must be 1 to 80 letters, digits, '.', '-' or '_'");
    }
    if (!IsShownModName(order.name)) {
        return Status::Fail("mod name is missing or invalid");
    }

    const Result<ModArchiveInfo> inspected = InspectModArchive(order.archive_path);
    if (!inspected) {
        return inspected.status();
    }
    const ModArchiveInfo& info = inspected.value();

    std::vector<std::string> available;
    available.reserve(info.submods.size());
    for (const ModSubmod& sub : info.submods) {
        available.push_back(sub.id);
    }
    std::vector<std::string> selected = order.selected_submods.empty() ? available : order.selected_submods;

    const fs::path title_dir = root_ / PathFromUtf8(order.system) / PathFromUtf8(normalized.value());
    std::error_code ec;
    fs::create_directories(title_dir / ARCHIVES_SUBDIR, ec);
    if (ec) {
        return Status::Fail("could not create title mods folder");
    }

    // Cache a copy of the archive so "Change mods" can re-extract other sub-mods later.
    const std::string ext = info.format == "7z" ? ".7z" : ".zip";
    const std::string archive_rel = std::string(ARCHIVES_SUBDIR) + "/" + order.mod_id + ext;
    const fs::path cached_archive = title_dir / PathFromUtf8(archive_rel);
    const fs::path archive_tmp = title_dir / ARCHIVES_SUBDIR / PathFromUtf8(".tmp-" + order.mod_id + ext);
    fs::copy_file(order.archive_path, archive_tmp, fs::copy_options::overwrite_existing, ec);
    if (ec) {
        fs::remove(archive_tmp, ec);
        return Status::Fail("could not cache mod archive");
    }
    fs::remove(cached_archive, ec);
    fs::rename(archive_tmp, cached_archive, ec);
    if (ec) {
        fs::remove(archive_tmp, ec);
        return Status::Fail("could not finalize cached mod archive");
    }

    const fs::path staging_dir = title_dir / PathFromUtf8(".tmp-" + order.mod_id);
    std::size_t files_extracted = 0;
    if (const Status extracted =
            ExtractSelectedSubmods(cached_archive, info, selected, staging_dir, files_extracted, cancelled);
        !extracted.ok) {
        return extracted;
    }

    const fs::path mod_dir = title_dir / PathFromUtf8(order.mod_id);
    if (const Status swapped = SwapStagingDir(staging_dir, mod_dir); !swapped.ok) {
        return swapped;
    }
    SyncDisabledMarker(mod_dir, true);

    // Deduplicate selected list in the recorded metadata.
    std::vector<std::string> clean_selected;
    std::set<std::string> seen_sel;
    for (const std::string& id : selected) {
        if (seen_sel.insert(id).second) {
            clean_selected.push_back(id);
        }
    }

    TitleRecord record = ReadTitleRecord(title_dir, normalized.value());
    InstalledTitleMod mod;
    mod.mod_id = order.mod_id;
    mod.name = order.name;
    mod.version = order.version;
    mod.source = order.source;
    mod.enabled = true;
    mod.installed_at = order.time;
    mod.selected_submods = clean_selected;
    mod.available_submods = available;
    mod.archive = archive_rel;
    record.mods[order.mod_id] = std::move(mod);
    if (std::find(record.enabled_order.begin(), record.enabled_order.end(), order.mod_id) ==
        record.enabled_order.end()) {
        record.enabled_order.push_back(order.mod_id);
    }
    if (!WriteTitleRecord(title_dir, record)) {
        return Status::Fail("could not write enabled.json");
    }

    TitleModInstallResult result;
    result.mod_id = order.mod_id;
    result.title_id = normalized.value();
    result.enabled = true;
    result.files_extracted = files_extracted;
    result.selected_submods = std::move(clean_selected);
    result.available_submods = std::move(available);
    return result;
}

Status TitleModStore::SetEnabled(const std::string& system, const std::string& title_id,
                                 const std::string& mod_id, bool enabled) {
    if (!IsModId(mod_id)) {
        return Status::Fail("invalid mod_id");
    }
    const Result<std::string> normalized = NormalizeTitleId(title_id);
    if (!normalized) {
        return normalized.status();
    }
    const Result<fs::path> title_dir = TitleDir(system, normalized.value());
    if (!title_dir) {
        return title_dir.status();
    }
    const fs::path mod_dir = title_dir.value() / PathFromUtf8(mod_id);
    if (!IsDirectory(mod_dir)) {
        return Status::Fail("that mod is not installed");
    }

    TitleRecord record = ReadTitleRecord(title_dir.value(), normalized.value());
    auto it = record.mods.find(mod_id);
    if (it == record.mods.end()) {
        // Track a previously unmanaged mod folder cleanly on first toggle.
        InstalledTitleMod manual;
        manual.mod_id = mod_id;
        manual.name = CleanSubmodLabel(mod_id);
        manual.enabled = enabled;
        record.mods[mod_id] = std::move(manual);
    } else {
        it->second.enabled = enabled;
    }

    if (enabled) {
        if (std::find(record.enabled_order.begin(), record.enabled_order.end(), mod_id) == record.enabled_order.end()) {
            record.enabled_order.push_back(mod_id);
        }
    } else {
        std::erase(record.enabled_order, mod_id);
    }

    if (!SyncDisabledMarker(mod_dir, enabled)) {
        return Status::Fail("could not update mod enabled state");
    }
    if (!WriteTitleRecord(title_dir.value(), record)) {
        return Status::Fail("could not write enabled.json");
    }
    return {};
}

Result<TitleModInstallResult> TitleModStore::UpdateSelection(const std::string& system, const std::string& title_id,
                                                             const std::string& mod_id,
                                                             const std::vector<std::string>& selected_submods,
                                                             const std::function<bool()>& cancelled) {
    if (!IsModId(mod_id)) {
        return Status::Fail("invalid mod_id");
    }
    if (selected_submods.empty()) {
        return Status::Fail("select at least one sub-mod");
    }
    const Result<std::string> normalized = NormalizeTitleId(title_id);
    if (!normalized) {
        return normalized.status();
    }
    const Result<fs::path> title_dir = TitleDir(system, normalized.value());
    if (!title_dir) {
        return title_dir.status();
    }
    TitleRecord record = ReadTitleRecord(title_dir.value(), normalized.value());
    auto it = record.mods.find(mod_id);
    if (it == record.mods.end()) {
        return Status::Fail("that mod is not installed");
    }
    if (it->second.archive.empty() || !IsSafeArchiveRel(it->second.archive)) {
        return Status::Fail("this mod has no cached archive for changing sub-mods");
    }
    const fs::path cached_archive = title_dir.value() / PathFromUtf8(it->second.archive);
    if (!IsRegularFile(cached_archive)) {
        return Status::Fail("the cached mod archive is missing; reinstall the mod to change sub-mods");
    }

    const Result<ModArchiveInfo> inspected = InspectModArchive(cached_archive);
    if (!inspected) {
        return inspected.status();
    }
    const ModArchiveInfo& info = inspected.value();

    const fs::path staging_dir = title_dir.value() / PathFromUtf8(".tmp-" + mod_id);
    std::size_t files_extracted = 0;
    if (const Status extracted =
            ExtractSelectedSubmods(cached_archive, info, selected_submods, staging_dir, files_extracted, cancelled);
        !extracted.ok) {
        return extracted;
    }

    const bool keep_enabled = it->second.enabled;
    if (!keep_enabled && !SyncDisabledMarker(staging_dir, false)) {
        std::error_code ec;
        fs::remove_all(staging_dir, ec);
        return Status::Fail("could not preserve disabled state");
    }

    const fs::path mod_dir = title_dir.value() / PathFromUtf8(mod_id);
    if (const Status swapped = SwapStagingDir(staging_dir, mod_dir); !swapped.ok) {
        return swapped;
    }

    std::vector<std::string> available;
    available.reserve(info.submods.size());
    for (const ModSubmod& sub : info.submods) {
        available.push_back(sub.id);
    }
    std::vector<std::string> clean_selected;
    std::set<std::string> seen_sel;
    for (const std::string& id : selected_submods) {
        if (seen_sel.insert(id).second) {
            clean_selected.push_back(id);
        }
    }

    it->second.selected_submods = clean_selected;
    it->second.available_submods = available;
    if (!WriteTitleRecord(title_dir.value(), record)) {
        return Status::Fail("could not write enabled.json");
    }

    TitleModInstallResult result;
    result.mod_id = mod_id;
    result.title_id = normalized.value();
    result.enabled = keep_enabled;
    result.files_extracted = files_extracted;
    result.selected_submods = std::move(clean_selected);
    result.available_submods = std::move(available);
    return result;
}

Status TitleModStore::Uninstall(const std::string& system, const std::string& title_id,
                                const std::string& mod_id) {
    if (!IsModId(mod_id)) {
        return Status::Fail("invalid mod_id");
    }
    const Result<std::string> normalized = NormalizeTitleId(title_id);
    if (!normalized) {
        return normalized.status();
    }
    const Result<fs::path> title_dir = TitleDir(system, normalized.value());
    if (!title_dir) {
        return title_dir.status();
    }
    TitleRecord record = ReadTitleRecord(title_dir.value(), normalized.value());

    std::error_code ec;
    if (const auto it = record.mods.find(mod_id); it != record.mods.end()) {
        if (!it->second.archive.empty() && IsSafeArchiveRel(it->second.archive)) {
            fs::remove(title_dir.value() / PathFromUtf8(it->second.archive), ec);
        }
        record.mods.erase(it);
    }
    std::erase(record.enabled_order, mod_id);

    // Clean up any cached archive matching mod_id even if metadata was missing.
    fs::remove(title_dir.value() / ARCHIVES_SUBDIR / PathFromUtf8(mod_id + ".zip"), ec);
    fs::remove(title_dir.value() / ARCHIVES_SUBDIR / PathFromUtf8(mod_id + ".7z"), ec);

    const fs::path mod_dir = title_dir.value() / PathFromUtf8(mod_id);
    if (fs::exists(fs::symlink_status(mod_dir, ec))) {
        fs::remove_all(mod_dir, ec);
        if (ec) {
            return Status::Fail("could not remove mod folder (is the game running?)");
        }
    }
    if (!WriteTitleRecord(title_dir.value(), record)) {
        return Status::Fail("could not update enabled.json");
    }
    // Remove empty .archives dir if nothing remains.
    fs::remove(title_dir.value() / ARCHIVES_SUBDIR, ec);
    return {};
}

} // namespace den::plugins::feature::mods

namespace den::plugins {

namespace {

namespace fs = std::filesystem;

bool IsHexDigitChar(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

void PutLe16(std::string& out, std::uint16_t v) {
    out.push_back(static_cast<char>(v & 0xffu));
    out.push_back(static_cast<char>((v >> 8) & 0xffu));
}

void PutLe32(std::string& out, std::uint32_t v) {
    PutLe16(out, static_cast<std::uint16_t>(v & 0xffffu));
    PutLe16(out, static_cast<std::uint16_t>((v >> 16) & 0xffffu));
}

struct StagedZipEntry {
    std::string name;
    std::uint32_t crc = 0;
    std::uint32_t size = 0;
    std::uint32_t offset = 0;
};

constexpr std::uint16_t ZIP_FLAG_UTF8 = 0x0800;

Status WriteStoredMemoryEntry(std::ofstream& out, std::uint64_t& cursor, const std::string& name,
                              std::string_view data, std::vector<StagedZipEntry>& central) {
    if (name.size() > 0xffffu || data.size() > 0xffffffffull || cursor > 0xffffffffull) {
        return Status::Fail("staged mod archive exceeds ZIP32 size limit");
    }
    const auto offset = static_cast<std::uint32_t>(cursor);
    const std::uint32_t size = static_cast<std::uint32_t>(data.size());
    const std::uint32_t crc = Crc32Update(0, data.data(), data.size());

    std::string header;
    header.reserve(30 + name.size());
    PutLe32(header, 0x04034b50u);
    PutLe16(header, 20);
    PutLe16(header, ZIP_FLAG_UTF8);
    PutLe16(header, 0); // stored
    PutLe32(header, 0); // dos time/date
    PutLe32(header, crc);
    PutLe32(header, size);
    PutLe32(header, size);
    PutLe16(header, static_cast<std::uint16_t>(name.size()));
    PutLe16(header, 0);
    header += name;

    out.write(header.data(), static_cast<std::streamsize>(header.size()));
    if (!data.empty()) {
        out.write(data.data(), static_cast<std::streamsize>(data.size()));
    }
    if (!out) {
        return Status::Fail("failed writing staged mod zip entry");
    }
    cursor += header.size() + data.size();
    central.push_back({name, crc, size, offset});
    return {};
}

Status WriteStoredFileEntry(std::ofstream& out, std::uint64_t& cursor, const std::string& name,
                            const fs::path& file, std::vector<StagedZipEntry>& central) {
    std::error_code ec;
    const std::uintmax_t file_size = fs::file_size(file, ec);
    if (ec || file_size > 0xffffffffull || name.size() > 0xffffu || cursor > 0xffffffffull) {
        return Status::Fail("cannot stage mod file: " + name);
    }
    const std::optional<std::uint32_t> crc = Crc32File(file);
    if (!crc) {
        return Status::Fail("cannot checksum mod file: " + name);
    }
    std::ifstream in(file, std::ios::binary);
    if (!in) {
        return Status::Fail("cannot open mod file: " + name);
    }

    const auto offset = static_cast<std::uint32_t>(cursor);
    const auto size = static_cast<std::uint32_t>(file_size);

    std::string header;
    header.reserve(30 + name.size());
    PutLe32(header, 0x04034b50u);
    PutLe16(header, 20);
    PutLe16(header, ZIP_FLAG_UTF8);
    PutLe16(header, 0); // stored
    PutLe32(header, 0);
    PutLe32(header, *crc);
    PutLe32(header, size);
    PutLe32(header, size);
    PutLe16(header, static_cast<std::uint16_t>(name.size()));
    PutLe16(header, 0);
    header += name;

    out.write(header.data(), static_cast<std::streamsize>(header.size()));
    std::vector<char> buffer(64u * 1024u);
    std::uint64_t copied = 0;
    while (in && copied < file_size) {
        const std::size_t want = static_cast<std::size_t>(
            std::min<std::uint64_t>(buffer.size(), file_size - copied));
        in.read(buffer.data(), static_cast<std::streamsize>(want));
        const std::streamsize got = in.gcount();
        if (got <= 0) {
            break;
        }
        out.write(buffer.data(), got);
        copied += static_cast<std::uint64_t>(got);
    }
    if (!out || copied != file_size) {
        return Status::Fail("failed streaming mod file into staged zip: " + name);
    }
    cursor += header.size() + copied;
    central.push_back({name, *crc, size, offset});
    return {};
}

Status FinalizeStoredZip(std::ofstream& out, std::uint64_t cursor,
                         const std::vector<StagedZipEntry>& central) {
    if (cursor > 0xffffffffull || central.size() > 0xffffu) {
        return Status::Fail("staged mod archive exceeds ZIP32 limits");
    }
    std::string cd;
    for (const StagedZipEntry& entry : central) {
        PutLe32(cd, 0x02014b50u);
        PutLe16(cd, 20);
        PutLe16(cd, 20);
        PutLe16(cd, ZIP_FLAG_UTF8);
        PutLe16(cd, 0);
        PutLe32(cd, 0);
        PutLe32(cd, entry.crc);
        PutLe32(cd, entry.size);
        PutLe32(cd, entry.size);
        PutLe16(cd, static_cast<std::uint16_t>(entry.name.size()));
        PutLe16(cd, 0);
        PutLe16(cd, 0);
        PutLe16(cd, 0);
        PutLe16(cd, 0);
        PutLe32(cd, 0);
        PutLe32(cd, entry.offset);
        cd += entry.name;
    }
    if (cd.size() > 0xffffffffull) {
        return Status::Fail("staged mod archive directory too large");
    }
    std::string eocd;
    eocd.reserve(22);
    PutLe32(eocd, 0x06054b50u);
    PutLe16(eocd, 0);
    PutLe16(eocd, 0);
    PutLe16(eocd, static_cast<std::uint16_t>(central.size()));
    PutLe16(eocd, static_cast<std::uint16_t>(central.size()));
    PutLe32(eocd, static_cast<std::uint32_t>(cd.size()));
    PutLe32(eocd, static_cast<std::uint32_t>(cursor));
    PutLe16(eocd, 0);

    out.write(cd.data(), static_cast<std::streamsize>(cd.size()));
    out.write(eocd.data(), static_cast<std::streamsize>(eocd.size()));
    out.flush();
    if (!out) {
        return Status::Fail("failed finalizing staged mod zip");
    }
    return {};
}

bool IsAtmosphereCodeLine(std::string_view line) {
    // Atmosphere cheat instructions are 1 to 4 space-separated 8-hex-digit 32-bit words.
    std::size_t pos = 0;
    int words = 0;
    while (pos < line.size()) {
        while (pos < line.size() && (line[pos] == ' ' || line[pos] == '\t')) {
            ++pos;
        }
        if (pos >= line.size()) {
            break;
        }
        const std::size_t start = pos;
        while (pos < line.size() && line[pos] != ' ' && line[pos] != '\t') {
            if (!IsHexDigitChar(line[pos])) {
                return false;
            }
            ++pos;
        }
        if (pos - start != 8) {
            return false;
        }
        ++words;
    }
    return words >= 1 && words <= 4;
}

std::string NormalizeHexLine(std::string_view line) {
    std::string out;
    std::size_t pos = 0;
    while (pos < line.size()) {
        while (pos < line.size() && (line[pos] == ' ' || line[pos] == '\t')) {
            ++pos;
        }
        if (pos >= line.size()) {
            break;
        }
        if (!out.empty()) {
            out.push_back(' ');
        }
        while (pos < line.size() && line[pos] != ' ' && line[pos] != '\t') {
            char c = line[pos++];
            if (c >= 'a' && c <= 'f') {
                c = static_cast<char>(c - 'a' + 'A');
            }
            out.push_back(c);
        }
    }
    return out;
}

} // namespace

std::string ExtractTitleIdHex(std::string_view raw) {
    if (const auto direct = feature::mods::NormalizeTitleId(raw); direct.ok()) {
        return direct.value();
    }
    for (std::size_t i = 0; i + 16 <= raw.size(); ++i) {
        if (i > 0 && IsHexDigitChar(raw[i - 1])) {
            continue;
        }
        if (i + 16 < raw.size() && IsHexDigitChar(raw[i + 16])) {
            continue;
        }
        const std::string_view candidate = raw.substr(i, 16);
        if (const auto norm = feature::mods::NormalizeTitleId(candidate); norm.ok()) {
            return norm.value();
        }
    }
    return {};
}

std::filesystem::path TitleModsRoot(const std::filesystem::path& data_dir) {
    if (const std::string env = GetEnv("EMUDEN_MODS_DIR"); !env.empty()) {
        return PathFromUtf8(env);
    }
    return data_dir / "mods";
}

std::size_t ActiveTitleModCount(const std::filesystem::path& data_dir, std::string_view system,
                                std::string_view title_id) {
    const std::string tid = ExtractTitleIdHex(title_id);
    if (tid.empty() || !feature::mods::IsTitleModSystem(system)) {
        return 0;
    }
    const feature::mods::TitleModStore store(TitleModsRoot(data_dir));
    const auto listed = store.ListInstalled(std::string(system), tid);
    if (!listed) {
        return 0;
    }
    std::size_t count = 0;
    for (const feature::mods::InstalledTitleMod& mod : listed.value()) {
        if (mod.enabled) {
            ++count;
        }
    }
    return count;
}

Result<std::filesystem::path> StageActiveSwitch2ModsZip(const std::filesystem::path& data_dir,
                                                        const std::filesystem::path& cache_dir,
                                                        std::string_view title_id,
                                                        std::string_view system) {
    const std::string tid = ExtractTitleIdHex(title_id);
    if (tid.empty()) {
        return fs::path{};
    }
    std::string effective_system = feature::mods::IsTitleModSystem(system) ? std::string(system) : std::string("switch2");
    const fs::path mods_root = TitleModsRoot(data_dir);
    const feature::mods::TitleModStore store(mods_root);

    auto collect_enabled = [&](const std::string& sys) {
        std::vector<feature::mods::InstalledTitleMod> active;
        if (const auto listed = store.ListInstalled(sys, tid); listed.ok()) {
            for (const feature::mods::InstalledTitleMod& mod : listed.value()) {
                if (mod.enabled) {
                    active.push_back(mod);
                }
            }
        }
        return active;
    };

    std::vector<feature::mods::InstalledTitleMod> enabled = collect_enabled(effective_system);
    if (enabled.empty() && effective_system == "switch2" && tid.starts_with("0100")) {
        auto sw1 = collect_enabled("switch");
        if (!sw1.empty()) {
            effective_system = "switch";
            enabled = std::move(sw1);
        }
    }

    const fs::path dest = cache_dir / PathFromUtf8("active_mods_" + tid + ".zip");
    std::error_code ec;
    if (enabled.empty()) {
        fs::remove(dest, ec);
        return fs::path{};
    }

    const Result<fs::path> title_dir = store.TitleDir(effective_system, tid);
    if (!title_dir || !IsDirectory(title_dir.value())) {
        fs::remove(dest, ec);
        return fs::path{};
    }

    fs::create_directories(cache_dir, ec);
    if (ec) {
        return Status::Fail("could not create cache directory for staged mods");
    }
    const fs::path tmp = cache_dir / PathFromUtf8(".active_mods_" + tid + ".zip.tmp");
    fs::remove(tmp, ec);

    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    if (!out) {
        return Status::Fail("could not create staged mods zip");
    }

    const std::string prefix = effective_system + "/" + tid + "/";
    std::uint64_t cursor = 0;
    std::vector<StagedZipEntry> central;

    // Synthesize a clean enabled.json listing ONLY the enabled mods in exact load order.
    JsonValue enabled_arr = JsonArray();
    JsonValue mods_obj = JsonObject();
    for (const feature::mods::InstalledTitleMod& mod : enabled) {
        enabled_arr.items.push_back(JsonString(mod.mod_id));
        mods_obj.members.emplace_back(
            mod.mod_id,
            JsonObject({
                {"name", JsonString(mod.name)},
                {"version", JsonString(mod.version)},
                {"source", JsonString(mod.source)},
                {"enabled", JsonBool(true)},
            }));
    }
    const std::string enabled_json = WriteJson(JsonObject({
        {"version", JsonNumber(1)},
        {"title_id", JsonString(tid)},
        {"enabled", std::move(enabled_arr)},
        {"mods", std::move(mods_obj)},
    }));
    if (const Status wrote = WriteStoredMemoryEntry(out, cursor, prefix + "enabled.json", enabled_json, central);
        !wrote.ok) {
        out.close();
        fs::remove(tmp, ec);
        return wrote;
    }

    std::size_t staged_files = 0;
    for (const feature::mods::InstalledTitleMod& mod : enabled) {
        const fs::path mod_dir = title_dir.value() / PathFromUtf8(mod.mod_id);
        if (!IsDirectory(mod_dir)) {
            continue;
        }
        std::vector<fs::path> files;
        for (fs::recursive_directory_iterator it(mod_dir, fs::directory_options::none, ec), end;
             !ec && it != end; it.increment(ec)) {
            std::error_code eec;
            if (it->is_symlink(eec) || eec) {
                it.disable_recursion_pending();
                continue;
            }
            const std::string fname = PathToUtf8(it->path().filename());
            if (fname.empty() || fname.front() == '.') {
                if (it->is_directory(eec)) {
                    it.disable_recursion_pending();
                }
                continue;
            }
            if (it->is_regular_file(eec) && !eec) {
                files.push_back(it->path());
            }
        }
        std::sort(files.begin(), files.end());
        for (const fs::path& file : files) {
            const fs::path rel = fs::relative(file, mod_dir, ec);
            if (ec) {
                continue;
            }
            const std::string rel_str = rel.generic_string();
            if (!feature::mods::IsInnerPath(rel_str)) {
                continue;
            }
            const std::string entry_name = prefix + mod.mod_id + "/" + rel_str;
            if (const Status wrote = WriteStoredFileEntry(out, cursor, entry_name, file, central); !wrote.ok) {
                out.close();
                fs::remove(tmp, ec);
                return wrote;
            }
            ++staged_files;
        }
    }

    if (staged_files == 0) {
        out.close();
        fs::remove(tmp, ec);
        fs::remove(dest, ec);
        return fs::path{};
    }

    if (const Status fin = FinalizeStoredZip(out, cursor, central); !fin.ok) {
        out.close();
        fs::remove(tmp, ec);
        return fin;
    }
    out.close();

    fs::remove(dest, ec);
    fs::rename(tmp, dest, ec);
    if (ec) {
        fs::remove(tmp, ec);
        return Status::Fail("could not finalize staged mods zip");
    }
    return dest;
}

Result<std::vector<AtmosphereCheat>> ParseAtmosphereCheats(std::string_view text) {
    std::vector<AtmosphereCheat> out;
    AtmosphereCheat current;
    bool in_section = false;

    auto flush = [&]() {
        if (in_section && !current.name.empty() && !current.code.empty()) {
            out.push_back(std::move(current));
        }
        current = {};
        in_section = false;
    };

    std::size_t start = 0;
    while (start < text.size()) {
        std::size_t end = text.find('\n', start);
        if (end == std::string_view::npos) {
            end = text.size();
        }
        std::string line = Trim(text.substr(start, end - start));
        start = end + 1;
        if (line.empty()) {
            continue;
        }
        // Strip UTF-8 BOM on the very first line if present.
        if (line.size() >= 3 && static_cast<unsigned char>(line[0]) == 0xEF &&
            static_cast<unsigned char>(line[1]) == 0xBB && static_cast<unsigned char>(line[2]) == 0xBF) {
            line.erase(0, 3);
            line = Trim(line);
            if (line.empty()) {
                continue;
            }
        }
        if (line.front() == '#' || line.starts_with("//") || line.front() == ';') {
            continue;
        }
        if (line.size() >= 3 && ((line.front() == '[' && line.back() == ']') ||
                                 (line.front() == '{' && line.back() == '}'))) {
            flush();
            current.name = Trim(std::string_view(line).substr(1, line.size() - 2));
            current.enabled = (line.front() == '{'); // {Master Code} enabled by default
            in_section = !current.name.empty();
            continue;
        }
        if (in_section && IsAtmosphereCodeLine(line)) {
            if (!current.code.empty()) {
                current.code.push_back('+');
            }
            current.code += NormalizeHexLine(line);
        }
    }
    flush();
    if (out.empty()) {
        return Status::Fail("No Atmosphere cheats found in this file.");
    }
    return out;
}

std::vector<AtmosphereCheat> ScanModCheats(const std::filesystem::path& data_dir,
                                           std::string_view system,
                                           std::string_view title_id) {
    std::vector<AtmosphereCheat> out;
    const std::string tid = ExtractTitleIdHex(title_id);
    if (tid.empty() || !feature::mods::IsTitleModSystem(system)) {
        return out;
    }
    const fs::path title_dir = TitleModsRoot(data_dir) / PathFromUtf8(std::string(system)) / PathFromUtf8(tid);
    if (!IsDirectory(title_dir)) {
        return out;
    }
    std::vector<fs::path> cheat_files;
    auto collect_from = [&](const fs::path& dir) {
        if (!IsDirectory(dir)) {
            return;
        }
        for (const fs::path& entry : ListDirectory(dir)) {
            if (IsRegularFile(entry) && EqualsNoCase(PathToUtf8(entry.extension()), ".txt")) {
                cheat_files.push_back(entry);
            }
        }
    };
    collect_from(title_dir / "cheats");
    for (const fs::path& sub : ListDirectory(title_dir)) {
        const std::string name = PathToUtf8(sub.filename());
        if (!name.empty() && name.front() != '.' && IsDirectory(sub)) {
            collect_from(sub / "cheats");
        }
    }
    std::sort(cheat_files.begin(), cheat_files.end());
    std::set<std::string> seen_codes;
    for (const fs::path& file : cheat_files) {
        const auto text = ReadTextFile(file);
        if (!text) {
            continue;
        }
        if (const auto parsed = ParseAtmosphereCheats(*text); parsed.ok()) {
            for (const AtmosphereCheat& cheat : parsed.value()) {
                if (seen_codes.insert(cheat.code).second) {
                    out.push_back(cheat);
                }
            }
        }
    }
    return out;
}

} // namespace den::plugins
