// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Interface presentation & PC streaming (pcstream) tab/case integration tests.

#include <algorithm>
#include <filesystem>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "den/base/files.h"
#include "den/base/json.h"
#include "interface_spec.h"

using namespace den;
using namespace den::app;
namespace fs = std::filesystem;

namespace {

bool SameColor(gfx::Color a, gfx::Color b) {
    return a.r == b.r && a.g == b.g && a.b == b.b && a.a == b.a;
}

// Mirrors CarouselHome::BuildTabs() color selection for paired PC tabs so unthemed
// interface plugins never fall back to muted slate grey.
gfx::Color ResolvePairedPcTabColor(const InterfaceSpec& spec) {
    const bool has_pc_theme = spec.consoles.contains("pcstream") || spec.consoles.contains("group:pc");
    const ConsoleLook look = spec.LookFor("pcstream", "pc");
    const bool visible = look.color.a >= 180 &&
                         (static_cast<int>(look.color.r) + look.color.g + look.color.b) >= 60;
    return (has_pc_theme && visible) ? look.color : gfx::Color{38, 174, 214, 255};
}

} // namespace

TEST_CASE("pcstream resolves as a tall case (never a cartridge) across all interface layouts") {
    const fs::path dir = PathFromUtf8("/plugins/test_iface");
    const auto& moulds = MouldNames();
    CHECK(std::find(moulds.begin(), moulds.end(), "pcstream") == moulds.end());

    for (const char* layout : {"carousel", "shelf3d", "grid", "list", "wheel", "hero"}) {
        INFO(layout);
        const std::string manifest = std::string(R"({"id":"test.iface","interface":{"layout":")") + layout +
                                     R"(","consoles":{"*":{"color":"#5b6178","object":{"shape":"case"}}}}})";
        auto spec = ParseInterface(manifest, dir, moulds);
        REQUIRE(spec.ok());

        const ConsoleLook look = spec->LookFor("pcstream", "pc");
        CHECK(look.object.shape == "case");
        CHECK(look.object.shape != "cartridge");
        CHECK(look.object.shape != "card");
        CHECK_FALSE(look.object.box);
        CHECK_FALSE(look.object.disc);

        // Unthemed interface plugins fall back cleanly to crisp PC cyan rather than muted '*' grey.
        CHECK(SameColor(ResolvePairedPcTabColor(*spec), gfx::Color{38, 174, 214, 255}));
    }
}

TEST_CASE("themed pcstream or group:pc uses visible plugin color and falls back when dark") {
    const fs::path dir = PathFromUtf8("/plugins/test_iface");
    auto themed = ParseInterface(R"({"id":"test.themed","interface":{"layout":"shelf3d","consoles":{
        "pcstream":{"color":"#1899cc","object":{"shape":"case","aspect":0.75}}
    }}})",
                                 dir, MouldNames());
    REQUIRE(themed.ok());
    CHECK(SameColor(ResolvePairedPcTabColor(*themed), gfx::Color{0x18, 0x99, 0xcc, 255}));
    CHECK(themed->LookFor("pcstream", "pc").object.shape == "case");

    auto too_dark = ParseInterface(R"({"id":"test.dark","interface":{"layout":"carousel","consoles":{
        "group:pc":{"color":"#080a0c"}
    }}})",
                                   dir, MouldNames());
    REQUIRE(too_dark.ok());
    CHECK(SameColor(ResolvePairedPcTabColor(*too_dark), gfx::Color{38, 174, 214, 255}));
}

#ifdef DEN_EMUDEN_PLUGINS_DIR
TEST_CASE("bundled shelf, home-layouts, and artemis plugins keep pcstream as a case") {
    const fs::path plugins_dir = PathFromUtf8(DEN_EMUDEN_PLUGINS_DIR) / "plugins";

    {
        const fs::path shelf_dir = plugins_dir / "emuden.shelf";
        const auto text = ReadTextFile(shelf_dir / "plugin.json");
        REQUIRE(text);
        auto spec = ParseInterface(*text, shelf_dir, MouldNames());
        REQUIRE(spec.ok());
        const ConsoleLook pc_look = spec->LookFor("pcstream", "pc");
        CHECK(pc_look.object.shape == "case");
        CHECK_FALSE(pc_look.object.disc);
        CHECK_FALSE(pc_look.object.box);
        CHECK(SameColor(ResolvePairedPcTabColor(*spec), gfx::Color{38, 174, 214, 255}));
    }

    {
        const fs::path layouts_dir = plugins_dir / "emuden.home-layouts";
        const auto text = ReadTextFile(layouts_dir / "plugin.json");
        REQUIRE(text);
        auto specs = ParseInterfaces(*text, layouts_dir, MouldNames());
        REQUIRE(specs.ok());
        REQUIRE(specs->size() == 4);
        for (const InterfaceSpec& spec : *specs) {
            INFO(spec.layout);
            CHECK(spec.LookFor("pcstream", "pc").object.shape == "case");
            CHECK(SameColor(ResolvePairedPcTabColor(spec), gfx::Color{38, 174, 214, 255}));
        }
    }

    {
        const fs::path artemis_manifest = plugins_dir / "emuden.artemis" / "plugin.json";
        if (IsRegularFile(artemis_manifest)) {
            const auto text = ReadTextFile(artemis_manifest);
            REQUIRE(text);
            const auto json = ParseJson(*text);
            REQUIRE(json);
            const JsonValue* systems = json->Find("systems");
            REQUIRE(systems != nullptr);
            REQUIRE(!systems->items.empty());
            const JsonValue& sys = systems->items.front();
            CHECK(sys.String("id") == "pcstream");
            CHECK(sys.String("group") == "pc");
            const JsonValue* pres = sys.Find("presentation");
            REQUIRE(pres != nullptr);
            const JsonValue* media = pres->Find("media");
            REQUIRE(media != nullptr);
            CHECK(media->String("shape") == "case");
        }
    }
}
#endif
