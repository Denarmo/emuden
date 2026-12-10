// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "den/base/files.h"
#include "den/base/json.h"
#include "den/store/settings.h"
#include "den/system/gpu_drivers.h"
#include "zip_writer.h"

using namespace den;
using system::GPU_DRIVER_KEY;
using system::Scope;
namespace fs = std::filesystem;

namespace {

fs::path FreshDir() {
    const auto dir = fs::temp_directory_path() / "emuden-gpu-drivers-test";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    return dir;
}

void WriteBytes(const fs::path& path, const std::string& bytes) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    REQUIRE(out);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    REQUIRE(out);
}

std::string MakeMetaJson(const std::string& name, const std::string& version,
                         const std::string& library_name, const std::string& author = "Mesa") {
    return WriteJson(JsonObject({
        {"schemaVersion", JsonNumber(1)},
        {"name", JsonString(name)},
        {"driverVersion", JsonString(version)},
        {"libraryName", JsonString(library_name)},
        {"author", JsonString(author)},
    }));
}

} // namespace

TEST_CASE("GPU driver ID and library filename safety checks") {
    CHECK(system::IsSafeDriverId("abc123._-"));
    CHECK(system::IsSafeDriverId("plugin.emuden.turnip.turnip"));
    CHECK_FALSE(system::IsSafeDriverId(""));
    CHECK_FALSE(system::IsSafeDriverId("."));
    CHECK_FALSE(system::IsSafeDriverId(".."));
    CHECK_FALSE(system::IsSafeDriverId("a:b"));
    CHECK_FALSE(system::IsSafeDriverId("a/b"));

    CHECK(system::IsSafeLibraryFilename("vulkan.adreno.so"));
    CHECK_FALSE(system::IsSafeLibraryFilename(""));
    CHECK_FALSE(system::IsSafeLibraryFilename("../evil.so"));
    CHECK_FALSE(system::IsSafeLibraryFilename("sub/vulkan.so"));
    CHECK_FALSE(system::IsSafeLibraryFilename("vulkan.txt"));
}

TEST_CASE("ImportDriverZip validates, stores, resolves by layer, and removes drivers") {
    const fs::path root = FreshDir();
    const fs::path data_dir = root / "data";
    const fs::path zip_path = root / "turnip.zip";
    WriteBytes(zip_path,
               den::test::StoredZipFiles({
                   {"meta.json", MakeMetaJson("Turnip Gen8", "26.0.0", "vulkan.turnip.so")},
                   {"vulkan.turnip.so", "ELF-DUMMY-SO"},
               }));

    auto imported = system::ImportDriverZip(data_dir, zip_path);
    REQUIRE(imported.ok());
    CHECK(imported->id.size() == 64);
    CHECK(imported->name == "Turnip Gen8");
    CHECK(imported->driver_version == "26.0.0");
    CHECK(imported->library_name == "vulkan.turnip.so");
    CHECK(imported->source == "imported");
    CHECK(IsRegularFile(imported->zip_path));

    const auto listed = system::ListInstalledDrivers(data_dir);
    REQUIRE(listed.size() == 1);
    CHECK(listed[0].id == imported->id);

    store::Settings global(root / "settings.json");
    system::SettingsStore settings(&global, root / "settings-overrides.json");
    const Scope game = Scope::Game("switch2", "zelda");
    const Scope console = Scope::Console("switch2");

    CHECK_FALSE(system::ResolveDriver(data_dir, settings, game).has_value());

    settings.Set(GPU_DRIVER_KEY, imported->id);
    const auto resolved_global = system::ResolveDriver(data_dir, settings, game);
    REQUIRE(resolved_global.has_value());
    CHECK(resolved_global->id == imported->id);

    settings.Set(GPU_DRIVER_KEY, std::string(system::SYSTEM_GPU_DRIVER_ID), console);
    CHECK_FALSE(system::ResolveDriver(data_dir, settings, game).has_value());

    settings.Set(GPU_DRIVER_KEY, imported->id, game);
    const auto resolved_game = system::ResolveDriver(data_dir, settings, game);
    REQUIRE(resolved_game.has_value());
    CHECK(resolved_game->id == imported->id);

    CHECK(system::RemoveImportedDriver(data_dir, imported->id).ok);
    CHECK(system::ListInstalledDrivers(data_dir).empty());
    CHECK_FALSE(system::ResolveDriver(data_dir, settings, game).has_value());
}

TEST_CASE("ListInstalledDrivers discovers plugin-installed GPU drivers") {
    const fs::path root = FreshDir();
    const fs::path data_dir = root / "data";
    const fs::path plugin_dir = system::GpuDriversRoot(data_dir) / "plugins" / "emuden.turnip";
    fs::create_directories(plugin_dir);

    WriteBytes(plugin_dir / "turnip.zip",
               den::test::StoredZipFiles({
                   {"meta.json", MakeMetaJson("Mesa Turnip", "26.1.0", "vulkan.adreno.so")},
                   {"vulkan.adreno.so", "ELF-PLUGIN-SO"},
               }));
    REQUIRE(WriteFileAtomic(
        plugin_dir / "turnip.json",
        WriteJson(JsonObject({
            {"id", JsonString("plugin.emuden.turnip.turnip")},
            {"name", JsonString("Mesa Turnip")},
            {"driverVersion", JsonString("26.1.0")},
            {"libraryName", JsonString("vulkan.adreno.so")},
            {"author", JsonString("Mesa")},
            {"source", JsonString("plugin")},
            {"pluginId", JsonString("emuden.turnip")},
        }))));

    const auto listed = system::ListInstalledDrivers(data_dir);
    REQUIRE(listed.size() == 1);
    CHECK(listed[0].id == "plugin.emuden.turnip.turnip");
    CHECK(listed[0].source == "plugin");
    CHECK(listed[0].plugin_id == "emuden.turnip");

    // Removing via RemoveImportedDriver must not delete plugin-managed drivers.
    CHECK_FALSE(system::RemoveImportedDriver(data_dir, listed[0].id).ok);
    CHECK(system::ListInstalledDrivers(data_dir).size() == 1);
}

TEST_CASE("InspectDriverZip rejects malformed and path-traversal archives") {
    const fs::path root = FreshDir();

    const fs::path missing_meta = root / "missing_meta.zip";
    WriteBytes(missing_meta, den::test::StoredZipFiles({{"vulkan.adreno.so", "SO"}}));
    CHECK_FALSE(system::InspectDriverZip(missing_meta).ok());

    const fs::path missing_so = root / "missing_so.zip";
    WriteBytes(missing_so,
               den::test::StoredZipFiles({{"meta.json", MakeMetaJson("Bad", "1.0", "vulkan.missing.so")}}));
    CHECK_FALSE(system::InspectDriverZip(missing_so).ok());

    const fs::path unsafe_lib = root / "unsafe_lib.zip";
    WriteBytes(unsafe_lib, den::test::StoredZipFiles({
                               {"meta.json", MakeMetaJson("Bad", "1.0", "../evil.so")},
                               {"../evil.so", "SO"},
                           }));
    CHECK_FALSE(system::InspectDriverZip(unsafe_lib).ok());

    const fs::path unsafe_entry = root / "unsafe_entry.zip";
    WriteBytes(unsafe_entry, den::test::StoredZipFiles({
                                 {"meta.json", MakeMetaJson("Bad", "1.0", "vulkan.good.so")},
                                 {"vulkan.good.so", "SO"},
                                 {"../escape.txt", "BAD"},
                             }));
    CHECK_FALSE(system::InspectDriverZip(unsafe_entry).ok());
}
