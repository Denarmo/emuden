// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>

#include <catch2/catch_test_macros.hpp>

#include "face_images.h"

using namespace den::app;
using namespace den::gfx;

namespace {

ImageData MakeImage(int w, int h, Color fill) {
    ImageData im;
    im.width = w;
    im.height = h;
    im.rgba.resize(static_cast<std::size_t>(w) * h * 4);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const std::size_t i = (static_cast<std::size_t>(y) * w + x) * 4;
            im.rgba[i] = fill.r;
            im.rgba[i + 1] = fill.g;
            im.rgba[i + 2] = fill.b;
            im.rgba[i + 3] = fill.a;
        }
    }
    return im;
}

void SetPixel(ImageData& im, int x, int y, Color c) {
    const std::size_t i = (static_cast<std::size_t>(y) * im.width + x) * 4;
    im.rgba[i] = c.r;
    im.rgba[i + 1] = c.g;
    im.rgba[i + 2] = c.b;
    im.rgba[i + 3] = c.a;
}

std::uint8_t AlphaAt(const ImageData& im, int x, int y) {
    return im.rgba[(static_cast<std::size_t>(y) * im.width + x) * 4 + 3];
}

} // namespace

TEST_CASE("CleanFace clears outer ground and center spindle hole on discs") {
    ImageData im = MakeImage(96, 96, {255, 255, 255, 255});
    const float cx = 48.0f, cy = 48.0f;
    for (int y = 0; y < 96; ++y) {
        for (int x = 0; x < 96; ++x) {
            const float r = std::hypot(static_cast<float>(x) + 0.5f - cx, static_cast<float>(y) + 0.5f - cy);
            if (r >= 9.0f && r <= 38.0f) {
                SetPixel(im, x, y, {30, 110, 210, 255});
            }
        }
    }
    REQUIRE(CleanFace(im, FaceKind::Disc));
    CHECK(im.width == im.height);
    CHECK(AlphaAt(im, 0, 0) == 0);
    CHECK(AlphaAt(im, im.width / 2, im.height / 2) == 0);
    CHECK(AlphaAt(im, im.width / 2 + im.width / 4, im.height / 2) == 255);
}

TEST_CASE("CleanFace UmdDisc extracts the circular disc from a PSP UMD caddy") {
    // Caddy photo on white ground: rounded top, squared bottom caddy corners, central white hub boss.
    ImageData caddy = MakeImage(120, 120, {255, 255, 255, 255});
    for (int y = 10; y < 110; ++y) {
        for (int x = 10; x < 110; ++x) {
            const float d = std::hypot(static_cast<float>(x) - 60.0f, static_cast<float>(y) - 57.0f);
            if (y >= 57 || d <= 50.0f) {
                SetPixel(caddy, x, y, {205, 208, 212, 255}); // opaque white/silver caddy shell
            }
            if (d <= 36.0f && d >= 10.0f) {
                SetPixel(caddy, x, y, {190, 50, 40, 255}); // printed UMD disc area
            }
        }
    }
    REQUIRE(CleanFace(caddy, FaceKind::UmdDisc));
    CHECK(caddy.width == caddy.height);
    CHECK(AlphaAt(caddy, 0, caddy.height - 1) == 0);
    CHECK(AlphaAt(caddy, caddy.width / 2, caddy.height / 2) == 0);
    CHECK(AlphaAt(caddy, caddy.width / 2 + caddy.width / 4, caddy.height / 2) == 255);

    // Bare round disc (corners outside circle are transparent): keeps disc and clears spindle hole.
    ImageData bare = MakeImage(96, 96, {255, 255, 255, 255});
    for (int y = 0; y < 96; ++y) {
        for (int x = 0; x < 96; ++x) {
            const float d = std::hypot(static_cast<float>(x) + 0.5f - 48.0f, static_cast<float>(y) + 0.5f - 48.0f);
            if (d >= 8.0f && d <= 38.0f) {
                SetPixel(bare, x, y, {50, 160, 90, 255});
            }
        }
    }
    REQUIRE(CleanFace(bare, FaceKind::UmdDisc));
    CHECK(bare.width == bare.height);
    CHECK(AlphaAt(bare, bare.width / 2, bare.height / 2) == 0);
    CHECK(AlphaAt(bare, bare.width / 2 + bare.width / 4, bare.height / 2) == 255);
}

TEST_CASE("CleanFace crops margins and turns horizontal spines upright") {
    ImageData spine = MakeImage(120, 40, {255, 255, 255, 255});
    for (int y = 6; y < 34; ++y) {
        for (int x = 10; x < 110; ++x) {
            SetPixel(spine, x, y, {40, 60, 140, 255});
        }
    }
    REQUIRE(CleanFace(spine, FaceKind::Spine));
    CHECK(spine.height > spine.width);
    CHECK(spine.height == 100);
    CHECK(spine.width == 28);
}

TEST_CASE("ReadCart separates full cartridge photos from bare full-bleed label scans") {
    ImageData cart = MakeImage(100, 80, {90, 92, 96, 255});
    for (int y = 14; y < 56; ++y) {
        for (int x = 18; x < 82; ++x) {
            SetPixel(cart, x, y, {220, 40, 40, 255});
        }
    }
    const CartReading full = ReadCart(cart);
    CHECK_FALSE(full.label_only);
    CHECK(full.label.w > 0.5f);
    CHECK(full.plastic.r >= 90);

    ImageData label_scan = MakeImage(100, 80, {0, 0, 0, 255});
    for (int y = 0; y < 80; ++y) {
        for (int x = 0; x < 100; ++x) {
            const std::uint8_t r = static_cast<std::uint8_t>((x * 255) / 99);
            const std::uint8_t g = static_cast<std::uint8_t>((y * 255) / 79);
            const std::uint8_t b = static_cast<std::uint8_t>(255 - (x * 255) / 99);
            SetPixel(label_scan, x, y, {r, g, b, 255});
        }
    }
    const CartReading sticker = ReadCart(label_scan);
    CHECK(sticker.label_only);

    // Wide uniform-background bare GBA sticker scan (like Radical Red: 2:1, no plastic border).
    ImageData gba_sticker = MakeImage(200, 100, {180, 22, 18, 255});
    for (int y = 30; y < 70; ++y) {
        for (int x = 60; x < 140; ++x) {
            SetPixel(gba_sticker, x, y, {245, 220, 40, 255});
        }
    }
    CHECK(ReadCart(gba_sticker).label_only);
}

TEST_CASE("ClassifyCartShell preserves canonical grey and detects custom colored, gold, and black shells") {
    const Color grey{140, 142, 148, 255};
    // Minor warm/cool photo white-balance drift stays canonical grey.
    CHECK_FALSE(ClassifyCartShell({154, 148, 138, 255}, grey, "snes").custom);
    CHECK_FALSE(ClassifyCartShell({118, 124, 134, 255}, grey, "n64").custom);

    // Saturated custom cartridge colours (Pokémon Red, DK64 Yellow).
    const ShellChoice red = ClassifyCartShell({205, 36, 42, 255}, grey, "gb");
    CHECK(red.custom);
    CHECK_FALSE(red.metallic_gold);
    CHECK(red.color.r > 190);

    // Metallic gold shell (Zelda NES/N64).
    const ShellChoice gold = ClassifyCartShell({198, 162, 64, 255}, grey, "n64");
    CHECK(gold.custom);
    CHECK(gold.metallic_gold);

    // Distinct jet-black cart on a grey console (Killer Instinct / Turok 2).
    const ShellChoice black = ClassifyCartShell({36, 38, 42, 255}, grey, "n64");
    CHECK(black.custom);
    CHECK(black.color.r < 45);

    // Translucent GBA jewel shell (Pokémon Emerald).
    const ShellChoice emerald = ClassifyCartShell({28, 148, 72, 255}, {52, 54, 60, 255}, "gba");
    CHECK(emerald.custom);
    CHECK(emerald.translucent);
    CHECK(emerald.color.a < 240);

    // Translucent GBC shell stays translucent on neutral drift and tints on custom crystal blue.
    const Color gbc{58, 61, 68, 168};
    const ShellChoice gbc_std = ClassifyCartShell({70, 72, 78, 255}, gbc, "gbc");
    CHECK_FALSE(gbc_std.custom);
    CHECK(gbc_std.translucent);
    const ShellChoice crystal = ClassifyCartShell({110, 168, 212, 255}, gbc, "gbc");
    CHECK(crystal.custom);
    CHECK(crystal.translucent);
    CHECK(crystal.color.a == gbc.a);
}

TEST_CASE("DetectRegion parses standard USA, Europe and Japan ROM tags") {
    CHECK(DetectRegion("Super Mario World (USA)") == GameRegion::Usa);
    CHECK(DetectRegion("Super Mario World (Europe) (En,Fr,De)") == GameRegion::Europe);
    CHECK(DetectRegion("Final Fantasy VII (Spain) (Disc 1)") == GameRegion::Europe);
    CHECK(DetectRegion("Chrono Trigger (Japan)") == GameRegion::Japan);
    CHECK(DetectRegion("Sonic the Hedgehog (USA, Europe)") == GameRegion::Usa);
    CHECK(DetectRegion("Homebrew Demo") == GameRegion::Default);
}

TEST_CASE("DrawCartFace draws a front that reads like a cartridge photograph") {
    const Color plastic{160, 159, 168, 255};
    const Rect label{0.125f, 0.285f, 0.75f, 0.58f};
    const ImageData face = DrawCartFace(plastic, 0.877f, label, false, 256);
    REQUIRE(face.height == 256);
    CHECK(face.width == 225);
    CHECK(face.rgba.size() == static_cast<std::size_t>(face.width) * face.height * 4);
    CHECK(AlphaAt(face, 0, 0) == 255);
    CHECK(AlphaAt(face, face.width - 1, face.height - 1) == 255);

    // Read back as a photograph would be: the same plastic, proportions and label.
    const CartReading reading = ReadCart(face);
    CHECK_FALSE(reading.label_only);
    CHECK(std::fabs(reading.aspect - 0.877f) < 0.01f);
    CHECK(std::abs(static_cast<int>(reading.plastic.r) - plastic.r) <= 24);
    CHECK(std::abs(static_cast<int>(reading.plastic.b) - plastic.b) <= 24);
    CHECK(std::fabs(reading.label.x - label.x) < 0.03f);
    CHECK(std::fabs(reading.label.y - label.y) < 0.03f);
    CHECK(std::fabs(reading.label.w - label.w) < 0.03f);
    CHECK(std::fabs(reading.label.h - label.h) < 0.03f);

    // The same inputs draw the same face (it is cached by them).
    CHECK(DrawCartFace(plastic, 0.877f, label, false, 256).rgba == face.rgba);

    // Console-specific pocket (Game Boy DMG) relief: crisp grip grooves, oval pill bevel, foil border, arrow.
    const ImageData gb = DrawCartFace(plastic, 0.877f, label, true, 256, "pocket");
    const CartReading gb_reading = ReadCart(gb);
    CHECK_FALSE(gb_reading.label_only);
    CHECK(std::fabs(gb_reading.aspect - 0.877f) < 0.01f);
    const auto luma_at = [&](const ImageData& im, float u, float v) {
        const int x = std::clamp(static_cast<int>(u * im.width), 0, im.width - 1);
        const int y = std::clamp(static_cast<int>(v * im.height), 0, im.height - 1);
        const std::size_t i = (static_cast<std::size_t>(y) * im.width + x) * 4;
        return 0.299f * im.rgba[i] + 0.587f * im.rgba[i + 1] + 0.114f * im.rgba[i + 2];
    };
    // Grip groove trough at v=0.080 is noticeably darker than smooth plastic right next to the label.
    CHECK(luma_at(gb, 0.05f, 0.080f) + 12.0f < luma_at(gb, 0.06f, 0.35f));
    // Sunken oval pill top inner wall shadows darker than its lit bottom inner wall.
    CHECK(luma_at(gb, 0.485f, 0.060f) + 10.0f < luma_at(gb, 0.485f, 0.228f));

    // Switch / Switch 2 card relief: recessed label well and bottom insertion arrow.
    const Rect sw_label{0.085f, 0.105f, 0.830f, 0.770f};
    const ImageData sw = DrawCartFace({200, 40, 50, 255}, 0.677f, sw_label, false, 256, "switch");
    CHECK(sw.height == 256);
    CHECK(sw.width == 173);
    CHECK(luma_at(sw, 0.50f, 0.925f) < luma_at(sw, 0.20f, 0.93f));
}

TEST_CASE("EmbossMask sinks lettering into the plastic in its own colour") {
    ImageData im = MakeImage(40, 20, {150, 150, 150, 255});
    const ImageData before = im;
    TextBitmap empty;
    EmbossMask(im, empty, 20, 10);
    CHECK(im.rgba == before.rgba);

    TextBitmap mask;
    mask.width = 10;
    mask.height = 6;
    mask.alpha.assign(60, std::uint8_t{255});
    EmbossMask(im, mask, 20, 10); // covers x 15..24, y 7..12
    const auto red = [&](int x, int y) { return im.rgba[(static_cast<std::size_t>(y) * im.width + x) * 4]; };
    CHECK(red(2, 2) == 150);
    CHECK(red(19, 9) < 150);            // the letters' floor
    CHECK(red(15, 7) < red(19, 9));     // the wall away from the light
    CHECK(red(24, 12) > 150);           // the wall facing it
    const std::size_t i = (static_cast<std::size_t>(9) * im.width + 19) * 4;
    CHECK(im.rgba[i] == im.rgba[i + 1]);
    CHECK(im.rgba[i + 1] == im.rgba[i + 2]);
    CHECK(im.rgba[i + 3] == 255);
}
