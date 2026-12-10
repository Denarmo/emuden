// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <atomic>
#include <optional>
#include <system_error>

#include "den/base/files.h"
#include "den/base/json.h"
#include "den/base/sha256.h"
#include "den/base/zip.h"
#include "den/system/gpu_drivers.h"

namespace den::system {

namespace fs = std::filesystem;

namespace {

bool IsSafeZipPath(std::string_view name) {
    if (name.empty() || name.front() == '/' || name.front() == '\\' ||
        name.find('\\') != std::string_view::npos || name.find(':') != std::string_view::npos) {
        return false;
    }
    std::size_t pos = 0;
    while (pos <= name.size()) {
        const std::size_t slash = name.find('/', pos);
        const std::string_view segment =
            slash == std::string_view::npos ? name.substr(pos) : name.substr(pos, slash - pos);
        if (segment == "..") {
            return false;
        }
        if (slash == std::string_view::npos) {
            break;
        }
        pos = slash + 1;
    }
    return true;
}

std::optional<GpuDriverInfo> ReadDriverSidecar(const fs::path& json_path, const fs::path& zip_path,
                                               std::string fallback_id, std::string default_source,
                                               std::string default_plugin_id) {
    if (!IsRegularFile(json_path) || !IsRegularFile(zip_path)) {
        return std::nullopt;
    }
    const auto text = ReadTextFile(json_path);
    if (!text) {
        return std::nullopt;
    }
    const auto root = ParseJson(*text);
    if (!root || root->kind != JsonValue::Kind::Object) {
        return std::nullopt;
    }
    GpuDriverInfo info;
    info.id = root->String("id");
    if (info.id.empty()) {
        info.id = std::move(fallback_id);
    }
    if (!IsSafeDriverId(info.id) || info.id == SYSTEM_GPU_DRIVER_ID) {
        return std::nullopt;
    }
    info.library_name = root->String("libraryName");
    if (!IsSafeLibraryFilename(info.library_name)) {
        return std::nullopt;
    }
    info.name = root->String("name");
    if (info.name.empty()) {
        info.name = info.library_name;
    }
    info.driver_version = root->String("driverVersion");
    info.author = root->String("author");
    info.source = root->String("source");
    if (info.source.empty()) {
        info.source = std::move(default_source);
    }
    info.plugin_id = root->String("pluginId");
    if (info.plugin_id.empty()) {
        info.plugin_id = std::move(default_plugin_id);
    }
    info.zip_path = zip_path;
    return info;
}

JsonValue MakeSidecarJson(const GpuDriverInfo& info) {
    return JsonObject({
        {"id", JsonString(info.id)},
        {"name", JsonString(info.name)},
        {"driverVersion", JsonString(info.driver_version)},
        {"libraryName", JsonString(info.library_name)},
        {"author", JsonString(info.author)},
        {"source", JsonString(info.source)},
        {"pluginId", JsonString(info.plugin_id)},
    });
}

} // namespace

bool IsSafeDriverId(std::string_view id) {
    if (id.empty() || id.size() > 128 || id == "." || id == ".." ||
        id.find("..") != std::string_view::npos) {
        return false;
    }
    return std::all_of(id.begin(), id.end(), [](unsigned char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
               (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
    });
}

bool IsSafeLibraryFilename(std::string_view name) {
    if (name.empty() || name.size() > 128 || name == "." || name == ".." ||
        name.find("..") != std::string_view::npos || !name.ends_with(".so")) {
        return false;
    }
    return std::all_of(name.begin(), name.end(), [](unsigned char c) {
        return c >= 0x20U && c != 0x7FU && c != '/' && c != '\\' && c != ':';
    });
}

fs::path GpuDriversRoot(const fs::path& data_dir) {
    return data_dir / "gpu_drivers";
}

Result<GpuDriverMeta> InspectDriverZip(const fs::path& zip_path) {
    if (!IsRegularFile(zip_path)) {
        return Status::Fail("GPU driver archive does not exist.");
    }
    const auto entries = ListZip(zip_path);
    if (!entries) {
        return Status::Fail("GPU driver archive is not a valid zip file.");
    }
    const ZipEntry* meta_entry = nullptr;
    for (const ZipEntry& entry : *entries) {
        if (!IsSafeZipPath(entry.name)) {
            return Status::Fail("GPU driver archive contains an unsafe path.");
        }
        if (entry.name == "meta.json") {
            meta_entry = &entry;
        }
    }
    if (meta_entry == nullptr) {
        return Status::Fail("GPU driver archive is missing meta.json.");
    }
    if (!CanExtractZipEntry(*meta_entry) || meta_entry->size > (1u << 20)) {
        return Status::Fail("Cannot read meta.json from GPU driver archive.");
    }

    static std::atomic<unsigned long long> counter{0};
    std::error_code ec;
    const fs::path temp_meta =
        fs::temp_directory_path(ec) /
        ("emuden-gpu-meta-" + std::to_string(counter.fetch_add(1)) + ".json");
    const Status extracted = ExtractZipEntry(zip_path, *meta_entry, temp_meta, {});
    const auto text = extracted.ok ? ReadTextFile(temp_meta) : std::nullopt;
    fs::remove(temp_meta, ec);
    if (!extracted.ok) {
        return Status::Fail(extracted.error);
    }
    if (!text) {
        return Status::Fail("Failed to read extracted meta.json.");
    }

    const auto root = ParseJson(*text);
    if (!root || root->kind != JsonValue::Kind::Object) {
        return Status::Fail("meta.json is not a valid JSON object.");
    }
    GpuDriverMeta meta;
    meta.library_name = root->String("libraryName");
    if (!IsSafeLibraryFilename(meta.library_name)) {
        return Status::Fail("meta.json has an invalid libraryName.");
    }
    bool found_lib = false;
    for (const ZipEntry& entry : *entries) {
        if (entry.name == meta.library_name) {
            if (!CanExtractZipEntry(entry)) {
                return Status::Fail("GPU driver library is packed in an unsupported format.");
            }
            found_lib = true;
            break;
        }
    }
    if (!found_lib) {
        return Status::Fail("GPU driver archive is missing " + meta.library_name + ".");
    }
    meta.name = root->String("name");
    if (meta.name.empty()) {
        meta.name = meta.library_name;
    }
    meta.driver_version = root->String("driverVersion");
    meta.author = root->String("author");
    return meta;
}

Result<GpuDriverInfo> ImportDriverZip(const fs::path& data_dir, const fs::path& zip_path) {
    Result<GpuDriverMeta> meta = InspectDriverZip(zip_path);
    if (!meta) {
        return meta.status();
    }
    const auto sha = Sha256File(zip_path);
    if (!sha || !IsSafeDriverId(*sha)) {
        return Status::Fail("Failed to compute checksum of GPU driver archive.");
    }

    const fs::path imported_dir = GpuDriversRoot(data_dir) / "imported";
    std::error_code ec;
    fs::create_directories(imported_dir, ec);
    if (ec) {
        return Status::Fail("Failed to create GPU drivers folder.");
    }

    const fs::path dest_zip = imported_dir / PathFromUtf8(*sha + ".zip");
    const fs::path temp_zip = imported_dir / PathFromUtf8(*sha + ".zip.tmp");
    fs::remove(temp_zip, ec);
    fs::copy_file(zip_path, temp_zip, fs::copy_options::overwrite_existing, ec);
    if (ec) {
        fs::remove(temp_zip, ec);
        return Status::Fail("Failed to copy GPU driver archive.");
    }
    fs::rename(temp_zip, dest_zip, ec);
    if (ec) {
        fs::remove(temp_zip, ec);
        return Status::Fail("Failed to save GPU driver archive.");
    }

    GpuDriverInfo info;
    info.id = *sha;
    info.name = std::move(meta->name);
    info.driver_version = std::move(meta->driver_version);
    info.library_name = std::move(meta->library_name);
    info.author = std::move(meta->author);
    info.source = "imported";
    info.zip_path = dest_zip;

    const fs::path dest_json = imported_dir / PathFromUtf8(*sha + ".json");
    if (!WriteFileAtomic(dest_json, WriteJson(MakeSidecarJson(info)))) {
        fs::remove(dest_zip, ec);
        return Status::Fail("Failed to save GPU driver metadata.");
    }
    return info;
}

std::vector<GpuDriverInfo> ListInstalledDrivers(const fs::path& data_dir) {
    std::vector<GpuDriverInfo> out;
    const fs::path root = GpuDriversRoot(data_dir);

    for (const fs::path& entry : ListDirectory(root / "imported")) {
        if (entry.extension() != ".json" || !IsRegularFile(entry)) {
            continue;
        }
        const std::string stem = PathToUtf8(entry.stem());
        const fs::path zip_path = entry.parent_path() / PathFromUtf8(stem + ".zip");
        if (auto info = ReadDriverSidecar(entry, zip_path, stem, "imported", "")) {
            out.push_back(std::move(*info));
        }
    }

    for (const fs::path& plugin_dir : ListDirectory(root / "plugins")) {
        if (!IsDirectory(plugin_dir)) {
            continue;
        }
        const std::string plugin_id = PathToUtf8(plugin_dir.filename());
        for (const fs::path& entry : ListDirectory(plugin_dir)) {
            if (entry.extension() != ".json" || !IsRegularFile(entry)) {
                continue;
            }
            const std::string comp_id = PathToUtf8(entry.stem());
            const fs::path zip_path = plugin_dir / PathFromUtf8(comp_id + ".zip");
            if (auto info = ReadDriverSidecar(entry, zip_path,
                                              "plugin." + plugin_id + "." + comp_id,
                                              "plugin", plugin_id)) {
                out.push_back(std::move(*info));
            }
        }
    }

    std::sort(out.begin(), out.end(), [](const GpuDriverInfo& a, const GpuDriverInfo& b) {
        if (a.name != b.name) {
            return a.name < b.name;
        }
        return a.id < b.id;
    });
    return out;
}

Status RemoveImportedDriver(const fs::path& data_dir, std::string_view driver_id) {
    if (!IsSafeDriverId(driver_id) || driver_id == SYSTEM_GPU_DRIVER_ID) {
        return Status::Fail("Invalid GPU driver identifier.");
    }
    const fs::path imported_dir = GpuDriversRoot(data_dir) / "imported";
    const fs::path zip_path = imported_dir / PathFromUtf8(std::string(driver_id) + ".zip");
    const fs::path json_path = imported_dir / PathFromUtf8(std::string(driver_id) + ".json");
    const bool had_any = IsRegularFile(zip_path) || IsRegularFile(json_path);
    std::error_code ec;
    fs::remove(zip_path, ec);
    fs::remove(json_path, ec);
    if (!had_any) {
        return Status::Fail("GPU driver is not installed.");
    }
    return {};
}

std::optional<GpuDriverInfo> ResolveDriver(const fs::path& data_dir,
                                           const SettingsStore& settings,
                                           const Scope& scope) {
    const std::string id = settings.Get(GPU_DRIVER_KEY, scope);
    if (id.empty() || id == SYSTEM_GPU_DRIVER_ID || !IsSafeDriverId(id)) {
        return std::nullopt;
    }
    for (GpuDriverInfo& info : ListInstalledDrivers(data_dir)) {
        if (info.id == id && IsRegularFile(info.zip_path)) {
            return info;
        }
    }
    return std::nullopt;
}

} // namespace den::system
