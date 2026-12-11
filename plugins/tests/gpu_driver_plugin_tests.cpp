// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>

#include <catch2/catch_test_macros.hpp>

#include "den/base/files.h"
#include "den/base/json.h"
#include "den/plugins/feature_manifest.h"
#include "den/plugins/index.h"
#include "den/plugins/signature.h"
#include "den/store/settings.h"
#include "feature/host_impl.h"
#include "feature_test_util.h"

using namespace den;
using namespace den::plugins;
using namespace den::plugins::testing;

namespace {

const char* const BASE = "https://raw.githubusercontent.com/tester/plugins/main/";

std::string DriverManifestJson(const std::string& id, const std::string& version,
                               const std::string& dl_sha, std::size_t dl_size,
                               const std::string& archive = "none",
                               const std::string& extra_dl = "") {
    std::string download =
        R"({"url":"https://example.org/turnip.zip","sha256":")" + dl_sha +
        R"(","size":)" + std::to_string(dl_size) + R"(,"archive":")" + archive + R"(")" +
        extra_dl + "}";
    return R"({"manifest_version":1,"id":")" + id + R"(","name":"Turnip Driver","version":")" +
           version +
           R"(","kind":"gpu-driver","publisher":"Tester","api":1,"needs":["kind.gpu-driver"],)"
           R"("components":[{"id":"turnip","type":"gpu-driver","name":"Mesa Turnip Gen8","version":"26.0",)"
           R"("downloads":{"android-arm64":)" +
           download + "}}]}";
}

} // namespace

TEST_CASE("ParseFeatureManifest validates gpu-driver plugins") {
    const std::string valid =
        DriverManifestJson("tester.turnip", "1.0.0", std::string(64, 'a'), 12345);
    CHECK(IsFeatureManifest(valid));
    Result<FeatureManifest> parsed = ParseFeatureManifest(valid);
    REQUIRE(parsed.ok());
    CHECK(parsed->kind == KIND_GPU_DRIVER);
    REQUIRE(parsed->drivers.size() == 1);
    CHECK(parsed->drivers[0].id == "turnip");
    CHECK(parsed->drivers[0].name == "Mesa Turnip Gen8");
    CHECK(parsed->drivers[0].downloads.contains("android-arm64"));
    CHECK(parsed->drivers[0].downloads.at("android-arm64").archive == "none");
    CHECK(CheckTrust(*parsed, FeaturePlugin::Trust::ThirdParty, "tester").ok);
    CHECK_FALSE(CheckTrust(*parsed, FeaturePlugin::Trust::ThirdParty, "other").ok);

    // Must use archive: "none"
    CHECK_FALSE(ParseFeatureManifest(
                    DriverManifestJson("tester.turnip", "1.0.0", std::string(64, 'a'), 12345, "zip"))
                    .ok());

    // Local developer file download is allowed only with developer = true.
    const std::string dev_manifest =
        R"({"id":"tester.turnip","name":"Turnip","version":"1.0.0","kind":"gpu-driver","api":1,
            "needs":["kind.gpu-driver"],"components":[{"id":"t","type":"gpu-driver","name":"T",
            "downloads":{"android-arm64":{"file":"turnip.zip","archive":"none"}}}]})";
    CHECK_FALSE(ParseFeatureManifest(dev_manifest, false).ok());
    CHECK(ParseFeatureManifest(dev_manifest, true).ok());
}

TEST_CASE("RealFeatureHost installs and removes gpu-driver plugins") {
    ScratchDir scratch;
    Jobs jobs{2};
    FakeWeb web;
    auto services = std::make_shared<FakeServices>();
    store::Settings settings(scratch.dir / "settings.json");

    std::array<std::uint8_t, 32> seed{};
    seed[7] = 3;
    const KeyPair key = KeyPairFromSeed(seed);
    const std::int64_t now = *ParseUtcTime("2026-11-13T00:00:00Z");

    const std::string driver_zip = StoredZipOf({
        {"meta.json", R"({"schemaVersion":1,"name":"Mesa Turnip 26","driverVersion":"26.0.1","libraryName":"vulkan.adreno.so","author":"Mesa"})"},
        {"vulkan.adreno.so", "ELF-DUMMY-TURNIP"},
    });
    const std::string driver_sha = HashOf(driver_zip);
    web.files["https://example.org/turnip.zip"] = driver_zip;

    const std::string id = "emuden.turnip";
    const std::string version = "1.0.0";
    const std::string manifest = DriverManifestJson(id, version, driver_sha, driver_zip.size());
    const std::string package = StoredZipOf({{"plugin.json", manifest}});
    const std::string pkg_path = "packages/" + id + "-" + version + ".emuplugin";
    web.files[std::string(BASE) + pkg_path] = package;

    const std::string index_text =
        R"({"index_version":1,"source":{"name":"EmuDEN"},"sequence":1,
            "generated":"2026-11-12T00:00:00Z","expires":"2027-01-12T00:00:00Z",
            "plugins":[{"id":")" + id + R"(","name":"Turnip Driver","version":")" + version +
        R"(","kind":"gpu-driver","publisher":"EmuDEN","summary":"Vulkan driver.",
            "api":1,"needs":["kind.gpu-driver"],"platforms":["android-arm64"],"code":"cores",
            "package":{"url":")" + pkg_path + R"(","sha256":")" + HashOf(package) +
        R"(","size":)" + std::to_string(package.size()) +
        R"(}}],"revoked":[],"blocked_sha256":[]})";
    const std::span<const std::uint8_t> bytes(
        reinterpret_cast<const std::uint8_t*>(index_text.data()), index_text.size());
    const std::array<std::string, 1> keys = {key.public_b64};
    Index verified;
    REQUIRE(VerifyIndex(index_text, SignEd25519(bytes, key), keys, 0, now, verified).check ==
            IndexCheck::Ok);

    FeatureConfig config;
    config.data_dir = scratch.dir / "data";
    config.jobs = &jobs;
    config.settings = &settings;
    config.app_version = "1.2.3";
    FeatureDeps deps;
    deps.http = web.Getter();
    deps.services = services;
    deps.downloads_dir = scratch.dir / "Downloads";
    deps.platform = "android-arm64";
    deps.now = [=] { return now; };
    deps.index = [&] { return std::optional<Index>(verified); };
    deps.index_url = std::string(BASE) + "index.json";
    deps.source_trust = FeaturePlugin::Trust::Official;
    deps.defaults = false;

    auto host = CreateFeatureHostWith(config, std::move(deps));
    const JobPtr install_job = host->Install(id, true);
    jobs.Wait(install_job);
    REQUIRE(install_job->State() == JobState::Done);

    const fs::path installed_zip =
        config.data_dir / "gpu_drivers" / "plugins" / id / "turnip.zip";
    const fs::path installed_json =
        config.data_dir / "gpu_drivers" / "plugins" / id / "turnip.json";
    CHECK(IsRegularFile(installed_zip));
    CHECK(IsRegularFile(installed_json));
    const auto sidecar_text = ReadTextFile(installed_json);
    REQUIRE(sidecar_text);
    const auto sidecar = ParseJson(*sidecar_text);
    REQUIRE(sidecar);
    CHECK(sidecar->String("id") == "plugin.emuden.turnip.turnip");
    CHECK(sidecar->String("libraryName") == "vulkan.adreno.so");
    CHECK(sidecar->String("source") == "plugin");

    CHECK_FALSE(host->Open(id).ok);

    const JobPtr remove_job = host->Remove(id, false, false, false);
    jobs.Wait(remove_job);
    REQUIRE(remove_job->State() == JobState::Done);
    CHECK_FALSE(IsRegularFile(installed_zip));
    CHECK_FALSE(IsRegularFile(installed_json));
}

TEST_CASE("RealFeatureHost installs gpu-driver plugins using platform_key when platform is OS") {
    ScratchDir scratch;
    Jobs jobs{2};
    FakeWeb web;
    auto services = std::make_shared<FakeServices>();
    store::Settings settings(scratch.dir / "settings.json");

    std::array<std::uint8_t, 32> seed{};
    seed[7] = 5;
    const KeyPair key = KeyPairFromSeed(seed);
    const std::int64_t now = *ParseUtcTime("2026-11-13T00:00:00Z");

    const std::string driver_zip = StoredZipOf({
        {"meta.json", R"({"schemaVersion":1,"name":"Mesa Turnip 26","driverVersion":"26.0.1","libraryName":"vulkan.adreno.so","author":"Mesa"})"},
        {"vulkan.adreno.so", "ELF-DUMMY-TURNIP"},
    });
    const std::string driver_sha = HashOf(driver_zip);
    web.files["https://example.org/turnip.zip"] = driver_zip;

    const std::string id = "emuden.turnip";
    const std::string version = "1.0.0";
    const std::string manifest = DriverManifestJson(id, version, driver_sha, driver_zip.size());
    const std::string package = StoredZipOf({{"plugin.json", manifest}});
    const std::string pkg_path = "packages/" + id + "-" + version + ".emuplugin";
    web.files[std::string(BASE) + pkg_path] = package;

    const std::string index_text =
        R"({"index_version":1,"source":{"name":"EmuDEN"},"sequence":1,
            "generated":"2026-11-12T00:00:00Z","expires":"2027-01-12T00:00:00Z",
            "plugins":[{"id":")" + id + R"(","name":"Turnip Driver","version":")" + version +
        R"(","kind":"gpu-driver","publisher":"EmuDEN","summary":"Vulkan driver.",
            "api":1,"needs":["kind.gpu-driver"],"platforms":["android-arm64"],"code":"cores",
            "package":{"url":")" + pkg_path + R"(","sha256":")" + HashOf(package) +
        R"(","size":)" + std::to_string(package.size()) +
        R"(}}],"revoked":[],"blocked_sha256":[]})";
    const std::span<const std::uint8_t> bytes(
        reinterpret_cast<const std::uint8_t*>(index_text.data()), index_text.size());
    const std::array<std::string, 1> keys = {key.public_b64};
    Index verified;
    REQUIRE(VerifyIndex(index_text, SignEd25519(bytes, key), keys, 0, now, verified).check ==
            IndexCheck::Ok);

    FeatureConfig config;
    config.data_dir = scratch.dir / "data";
    config.jobs = &jobs;
    config.settings = &settings;
    config.app_version = "1.2.3";
    FeatureDeps deps;
    deps.http = web.Getter();
    deps.services = services;
    deps.downloads_dir = scratch.dir / "Downloads";
    deps.platform = "android";
    deps.platform_key = "android-arm64";
    deps.now = [=] { return now; };
    deps.index = [&] { return std::optional<Index>(verified); };
    deps.index_url = std::string(BASE) + "index.json";
    deps.source_trust = FeaturePlugin::Trust::Official;
    deps.defaults = false;

    auto host = CreateFeatureHostWith(config, std::move(deps));
    const auto plugins = host->Plugins();
    REQUIRE(plugins.size() == 1);
    CHECK(plugins[0].id == id);

    const JobPtr install_job = host->Install(id, true);
    jobs.Wait(install_job);
    REQUIRE(install_job->State() == JobState::Done);

    CHECK(IsRegularFile(config.data_dir / "gpu_drivers" / "plugins" / id / "turnip.zip"));
    CHECK(IsRegularFile(config.data_dir / "gpu_drivers" / "plugins" / id / "turnip.json"));
}
