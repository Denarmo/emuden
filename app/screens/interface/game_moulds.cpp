// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// The cartridges and cards of particular consoles, shaped after the real physical hardware:
// true 3D outlines, extruded grip ribs and flutes, recessed label wells and pockets with
// baked cavity AO, domed headers (GBC, PAL/SFC SNES), shell parting seams, open bottom PCB
// connector cavities, and the frosted translucent PSP UMD caddy with rear read shutter.

#include <algorithm>
#include <cmath>
#include <string_view>

#include "object_build.h"

namespace den::app {

namespace {

using gfx::Part;
using gfx::RoundedOutline;
using gfx::Vec2;

constexpr float PI = 3.14159265f;

enum class Outline {
    Rect,         // rounded top and bottom corners
    StepBottom,   // the sides step in near the bottom (the end that goes in)
    ArchTop,      // smooth curved arch across the top (Nintendo 64, Mega Drive, PAL/SFC SNES)
    Chamfer,      // both top corners cut off at 45 degrees
    Advance,      // GBA: straight lower sides, flared top ears, smooth curved arch crown
    Gbc,          // Game Boy Color: symmetric rounded top with subtle arched crown (no notch)
    Card,         // Nintendo DS card: flat top, bottom-left 45-degree chamfer
    Card3ds,      // Nintendo 3DS card: bottom-left chamfer + top-right lock tab
    SwitchCard,   // Nintendo Switch / Switch 2 game card: rounded top, stepped bottom
    MasterSystem, // slight upward taper
};

struct Mould {
    std::string_view name, shape;
    float aspect, depth;
    gfx::Color shell;
    gfx::Rect label;
    std::string_view label_edge;
    Outline outline = Outline::Rect;
    float r_top = 0.03f, r_bottom = 0.02f;
    float cut_w = 0, cut_h = 0; // step, arch height, or chamfer's size
    int flutes = 0;             // vertical grooves beside the label
    int ribs = 0;               // horizontal ribs beside the label
    int grips = 0;              // horizontal grooves in the free part of the front
    bool slot = false;          // a long recessed channel under the label
    bool lock_pockets = false;  // NA SNES twin side pillars + bottom-front lock pockets
    bool screws = false;        // two front screws low on the shell
    bool arrow = false;         // sculpted insertion arrow pointing the way in
    float contacts = 0;         // exposed front gold contacts strip: bottom (> 0) or top (< 0)
    float band = 0;             // a darker molded band this tall across the bottom
    bool handle = false;        // protruding finger handle along the top (Jaguar)
    bool ridge = false;         // protruding ridge bar along the top
    float top_band = 0;         // recessed logo band along the top (GBA)
    bool top_bulge = false;     // GBC raised convex domed oval header
    bool nes_front = false;     // asymmetric NES left stepped fluted channel + thumb pocket
    bool md_notch = false;      // Mega Drive left-edge lock notch
    bool side_grips = false;    // N64/GBC sculpted side grip relief
    bool sfc_dome = false;      // PAL/Super Famicom smooth domed upper pillow & center seam
    bool gba_lip = false;       // GBA ergonomic thicker top grip lip
};

// Proportions are the front's width over its height; depth and label in heights.
constexpr Mould MOULDS[] = {
    // 60 x 34.5 x 7.5 mm Game Boy Advance cartridge: curved arch crown + flared ears + straight sides.
    {"pocket_wide", "cartridge", 1.742f, 0.217f, {52, 54, 60, 255}, {0.130f, 0.225f, 0.740f, 0.650f}, "none",
     Outline::Advance, 0.028f, 0.022f, 0.032f, 0.195f, 0, 0, 0, false, false, false, true, 0, 0, false, false, 0.115f,
     false, false, false, false, false, false},
    // 57 x 65 x 8.2 mm translucent Game Boy Color cartridge: smooth arched top + convex brow.
    {"gbc", "cartridge", 0.877f, 0.126f, {58, 61, 68, 168}, {0.125f, 0.320f, 0.750f, 0.575f}, "paper",
     Outline::Gbc, 0.058f, 0.022f, 0, 0.016f, 0, 0, 0, false, false, false, false, 0, 0, false, false, 0, true, false,
     false, true},
    // 33 x 35 x 3.8 mm Nintendo DS game card: flat top, bottom-left 45-degree chamfer.
    {"nds", "cartridge", 0.935f, 0.109f, {48, 50, 56, 255}, {0.088f, 0.045f, 0.824f, 0.835f}, "none", Outline::Card,
     0.028f, 0.024f, 0.012f, 0.14f, 0, 0, 0, false, false, false, true},
    // Nintendo 3DS game card: bottom-left chamfer + top-right lock tab.
    {"n3ds", "cartridge", 0.960f, 0.109f, {222, 224, 228, 255}, {0.080f, 0.045f, 0.785f, 0.835f}, "none",
     Outline::Card3ds, 0.028f, 0.024f, 0.012f, 0.14f, 0, 0, 0, false, false, false, true},
    // 21 x 31 x 3.8 mm Switch / Switch 2 game card.
    {"switch", "card", 0.677f, 0.123f, {46, 48, 54, 255}, {0.085f, 0.105f, 0.830f, 0.770f}, "none", Outline::SwitchCard,
     0.068f, 0.025f, 0.016f, 0.11f, 0, 0, 0, false, false, false, true},
    // 120 x 133 x 20 mm 72-pin NA/PAL NES cartridge.
    {"nes", "cartridge", 0.902f, 0.150f, {134, 136, 140, 255}, {0.29f, 0.0f, 0.59f, 0.65f}, "none",
     Outline::StepBottom, 0.015f, 0.018f, 0.032f, 0.095f, 0, 0, 0, false, false, false, true, 0, 0, false, false, 0,
     false, true},
    // 109 x 70 x 17 mm Japanese Famicom compact cartridge.
    {"famicom", "cartridge", 1.56f, 0.24f, {196, 48, 52, 255}, {0.07f, 0.16f, 0.86f, 0.66f}, "none", Outline::Rect,
     0.045f, 0.02f, 0, 0, 0, 0, 3, false, false, false, false, 0, 0, false, true},
    // 136 x 85 x 20 mm NA SNES cartridge.
    {"snes", "cartridge", 1.58f, 0.23f, {166, 167, 173, 255}, {0.17f, 0.0f, 0.66f, 0.48f}, "none",
     Outline::StepBottom, 0.05f, 0.025f, 0.035f, 0.26f, 0, 0, 0, true, true},
    // 127 x 85 x 20 mm PAL SNES / Japanese Super Famicom rounded pebble cartridge.
    {"sfc", "cartridge", 1.49f, 0.235f, {168, 170, 176, 255}, {0.14f, 0.12f, 0.72f, 0.62f}, "none", Outline::ArchTop,
     0.08f, 0.03f, 0, 0.11f, 0, 0, 0, false, false, false, false, 0, 0, false, false, 0, false, false, false, false,
     true},
    // 116 x 74 x 19 mm Nintendo 64 cartridge.
    {"n64", "cartridge", 1.568f, 0.25f, {132, 135, 142, 255}, {0.29f, 0.12f, 0.42f, 0.76f}, "none", Outline::ArchTop,
     0.06f, 0.03f, 0, 0.15f, 0, 0, 0, false, false, false, false, 0, 0, false, false, 0, false, false, false, true},
    // 109 x 70 x 16.5 mm Mega Drive / Genesis cartridge.
    {"megadrive", "cartridge", 1.55f, 0.23f, {24, 24, 27, 255}, {0.09f, 0.0f, 0.82f, 0.72f}, "none", Outline::ArchTop,
     0.05f, 0.02f, 0, 0.065f, 0, 0, 0, false, false, false, false, 0, 0, false, false, 0, false, false, true},
    {"32x", "cartridge", 1.54f, 0.24f, {30, 30, 34, 255}, {0.10f, 0.10f, 0.80f, 0.62f}, "none",
     Outline::StepBottom, 0.04f, 0.02f, 0.04f, 0.28f, 0, 0, 0, false, false, false, false, 0, 0, false, true},
    {"gamegear", "cartridge", 1.10f, 0.195f, {32, 32, 36, 255}, {0.09f, 0.22f, 0.82f, 0.62f}, "none", Outline::Rect,
     0.09f, 0.03f, 0, 0, 0, 0, 3, false, false, false, false, 0, 0, false, true},
    // 109 x 69 x 16 mm Sega Master System landscape cartridge.
    {"mastersystem", "cartridge", 1.56f, 0.22f, {22, 22, 25, 255}, {0.10f, 0.0f, 0.80f, 0.64f}, "none",
     Outline::MasterSystem, 0.035f, 0.02f, 0.028f, 0, 0, 0, 0, true},
    {"atari", "cartridge", 0.835f, 0.196f, {32, 32, 34, 255}, {0.09f, 0.08f, 0.82f, 0.72f}, "none",
     Outline::StepBottom, 0.025f, 0.02f, 0.055f, 0.18f, 0, 0, 3},
    {"atari5200", "cartridge", 1.05f, 0.20f, {28, 28, 30, 255}, {0.10f, 0.07f, 0.80f, 0.60f}, "none", Outline::Chamfer,
     0.02f, 0.02f, 0.10f, 0.10f, 0, 0, 4},
    {"jaguar", "cartridge", 1.30f, 0.24f, {36, 37, 42, 255}, {0.08f, 0.24f, 0.84f, 0.58f}, "none", Outline::Rect,
     0.04f, 0.02f, 0, 0, 0, 0, 0, false, false, false, false, 0, 0, true},
    {"lynx", "card", 1.35f, 0.05f, {46, 47, 52, 255}, {0.05f, 0.18f, 0.90f, 0.62f}, "none", Outline::Rect, 0.04f,
     0.03f, 0, 0, 0, 0, 0, false, false, false, false, 0.11f},
    {"vectrex", "cartridge", 0.90f, 0.18f, {28, 28, 30, 255}, {0.10f, 0.46f, 0.80f, 0.42f}, "none", Outline::Rect,
     0.03f, 0.02f, 0, 0, 0, 0, 2, false, false, false, true},
    {"colecovision", "cartridge", 0.83f, 0.18f, {26, 26, 28, 255}, {0.08f, 0.07f, 0.84f, 0.68f}, "none",
     Outline::StepBottom, 0.03f, 0.02f, 0.05f, 0.14f, 0, 0, 2},
    {"intellivision", "cartridge", 0.72f, 0.16f, {24, 24, 26, 255}, {0.10f, 0.82f, 0.80f, 0.12f}, "none",
     Outline::Rect, 0.03f, 0.02f, 0, 0, 0, 0, 6},
    {"neogeopocket", "cartridge", 1.15f, 0.12f, {56, 57, 62, 255}, {0.09f, 0.16f, 0.82f, 0.52f}, "none",
     Outline::Chamfer, 0.02f, 0.03f, 0.07f, 0.07f, 0, 0, 2, false, false, false, true},
    {"wonderswan", "cartridge", 1.62f, 0.18f, {198, 199, 204, 255}, {0.05f, 0.06f, 0.90f, 0.60f}, "none",
     Outline::Rect, 0.03f, 0.02f, 0, 0, 0, 0, 0, false, false, false, false, 0.15f},
    {"pokemini", "cartridge", 1.10f, 0.13f, {232, 233, 238, 150}, {0.06f, 0.42f, 0.88f, 0.50f}, "none", Outline::Rect,
     0.05f, 0.30f, 0, 0, 0, 0, 3},
    {"virtualboy", "cartridge", 0.98f, 0.17f, {140, 146, 156, 255}, {0.10f, 0.06f, 0.80f, 0.60f}, "none", Outline::Rect,
     0.05f, 0.02f, 0, 0, 0, 0, 0, false, false, false, true, 0, 0.17f},
    // 54 x 85.6 x 2.2 mm PC Engine HuCard.
    {"hucard", "card", 0.631f, 0.026f, {240, 238, 234, 255}, {0.06f, 0.05f, 0.88f, 0.60f}, "none", Outline::Rect,
     0.04f, 0.04f, 0, 0, 0, 0, 0, false, false, false, false, 0, 0.26f},
    {"mycard", "card", 0.66f, 0.025f, {236, 233, 226, 255}, {0.06f, 0.04f, 0.88f, 0.60f}, "none", Outline::Rect,
     0.04f, 0.04f, 0, 0, 0, 0, 0, false, false, false, false, 0.32f},
};

const Mould* Find(std::string_view style) {
    for (const Mould& m : MOULDS) {
        if (m.name == style) {
            return &m;
        }
    }
    return nullptr;
}

struct Corner {
    float x, y, r;
};
std::vector<Vec2> Rounded(const std::vector<Corner>& corners) {
    std::vector<Vec2> out;
    const std::size_t n = corners.size();
    for (std::size_t i = 0; i < n; ++i) {
        const Corner& p = corners[(i + n - 1) % n];
        const Corner& c = corners[i];
        const Corner& q = corners[(i + 1) % n];
        if (c.r <= 0) {
            out.push_back({c.x, c.y});
            continue;
        }
        const float la = std::hypot(p.x - c.x, p.y - c.y), lb = std::hypot(q.x - c.x, q.y - c.y);
        const float d = std::min({c.r, la * 0.45f, lb * 0.45f});
        const Vec2 a{c.x + (p.x - c.x) / la * d, c.y + (p.y - c.y) / la * d};
        const Vec2 b{c.x + (q.x - c.x) / lb * d, c.y + (q.y - c.y) / lb * d};
        constexpr int STEPS = 5;
        for (int k = 0; k <= STEPS; ++k) {
            const float t = static_cast<float>(k) / STEPS, u = 1 - t;
            out.push_back({u * u * a.x + 2 * u * t * c.x + t * t * b.x, u * u * a.y + 2 * u * t * c.y + t * t * b.y});
        }
    }
    return out;
}

std::vector<Vec2> OutlineOf(const Mould& m, float a) {
    const float x = a * 0.5f, rt = m.r_top, rb = m.r_bottom;
    switch (m.outline) {
    case Outline::StepBottom: {
        const float sx = m.cut_w, sy = -0.5f + m.cut_h;
        return Rounded({{-x + sx, -0.5f, rb},
                        {x - sx, -0.5f, rb},
                        {x - sx, sy, 0},
                        {x, sy + sx, 0},
                        {x, 0.5f, rt},
                        {-x, 0.5f, rt},
                        {-x, sy + sx, 0},
                        {-x + sx, sy, 0}});
    }
    case Outline::ArchTop: {
        std::vector<Corner> c{{-x, -0.5f, rb}, {x, -0.5f, rb}};
        constexpr int ARCH_STEPS = 16;
        for (int k = 0; k <= ARCH_STEPS; ++k) {
            const float t = PI * static_cast<float>(k) / ARCH_STEPS;
            c.push_back({x * std::cos(t), (0.5f - m.cut_h) + m.cut_h * std::sin(t), 0});
        }
        if (m.md_notch) {
            c.push_back({-x, 0.06f, 0});
            c.push_back({-x + 0.025f, 0.04f, 0});
            c.push_back({-x + 0.025f, -0.12f, 0});
            c.push_back({-x, -0.14f, 0});
        }
        return Rounded(c);
    }
    case Outline::Chamfer:
        return Rounded({{-x, -0.5f, rb},
                        {x, -0.5f, rb},
                        {x, 0.5f - m.cut_h, 0.018f},
                        {x - m.cut_w, 0.5f, 0.018f},
                        {-x + m.cut_w, 0.5f, 0.018f},
                        {-x, 0.5f - m.cut_h, 0.018f}});
    case Outline::Advance: {
        // Real GBA cart: straight lower walls at +/-(x - flare), flared top ears reaching +/-x,
        // and a graceful arched crown across the top reaching y = +0.500 at the center.
        const float flare = m.cut_w * a;
        const float bx = x - flare;
        const float gy = 0.5f - m.cut_h;
        const float shoulder_y = gy + 0.032f;
        const float crown_base = 0.456f;
        const float crown_h = 0.5f - crown_base;
        std::vector<Corner> c{{-bx, -0.5f, rb}, {bx, -0.5f, rb}, {bx, gy, 0.006f}, {x, shoulder_y, 0.008f},
                              {x, crown_base, rt}};
        constexpr int ARCH_STEPS = 12;
        for (int k = 1; k < ARCH_STEPS; ++k) {
            const float t = PI * static_cast<float>(k) / ARCH_STEPS;
            c.push_back({(x - rt) * std::cos(t), crown_base + crown_h * std::sin(t), 0});
        }
        c.push_back({-x, crown_base, rt});
        c.push_back({-x, shoulder_y, 0.008f});
        c.push_back({-bx, gy, 0.006f});
        return Rounded(c);
    }
    case Outline::Gbc: {
        // Real GBC cart: symmetric straight sides, rounded corners, subtle smooth arched top crown.
        const float arch_h = std::max(0.010f, m.cut_h);
        const float shoulder = 0.5f - arch_h;
        std::vector<Corner> c{{-x, -0.5f, rb}, {x, -0.5f, rb}, {x, shoulder, rt}};
        constexpr int ARCH_STEPS = 10;
        for (int k = 1; k < ARCH_STEPS; ++k) {
            const float t = PI * static_cast<float>(k) / ARCH_STEPS;
            c.push_back({(x - rt) * std::cos(t), shoulder + arch_h * std::sin(t), 0});
        }
        c.push_back({-x, shoulder, rt});
        return Rounded(c);
    }
    case Outline::Card:
    case Outline::Card3ds: {
        // Real DS/3DS cart: flat top, 45-degree diagonal chamfer at BOTTOM-LEFT, subtle bottom rail step.
        const float sx = m.cut_w, sy = -0.5f + m.cut_h, notch = 0.115f;
        const float tab = m.outline == Outline::Card3ds ? 0.055f * a : 0.0f;
        const float rx = x - tab;
        std::vector<Corner> c{{-x + notch, -0.5f, 0.012f}, {rx - sx, -0.5f, rb}, {rx - sx, sy, 0},
                              {rx, sy + 0.016f, 0}};
        if (m.outline == Outline::Card3ds) {
            // Top-right locking tab that distinguishes a 3DS cartridge from a DS cartridge.
            c.push_back({rx, 0.32f, 0});
            c.push_back({x, 0.36f, 0});
            c.push_back({x, 0.5f, rt});
        } else {
            c.push_back({rx, 0.5f, rt});
        }
        c.push_back({-x, 0.5f, rt});
        c.push_back({-x, -0.5f + notch, 0.012f});
        return Rounded(c);
    }
    case Outline::SwitchCard: {
        const float sx = m.cut_w, sy = -0.5f + m.cut_h;
        return Rounded({{-x + sx, -0.5f, rb},
                        {x - sx, -0.5f, rb},
                        {x - sx, sy, 0},
                        {x, sy + sx, 0},
                        {x, 0.5f, rt},
                        {-x, 0.5f, rt},
                        {-x, sy + sx, 0},
                        {-x + sx, sy, 0}});
    }
    case Outline::MasterSystem:
        return Rounded({{-x, -0.5f, rb},
                        {x, -0.5f, rb},
                        {x - m.cut_w, 0.5f, rt},
                        {-x + m.cut_w, 0.5f, rt}});
    case Outline::Rect:
        break;
    }
    return RoundedOutline(a, 1, rt, rb);
}

void AddContacts(std::vector<gfx::MeshVertex>& out, const GameObject& o, float h, float z) {
    const float a = o.aspect, tall = std::fabs(h);
    const float cy = h > 0 ? -0.5f + tall * 0.5f + 0.015f : 0.5f - tall * 0.5f - 0.015f;
    const std::size_t from = out.size();
    gfx::AddBox(out, a * 0.88f, tall, 0.005f, Part::Paint, 0, cy, z + 0.002f, 0.55f);
    PaintFrom(out, from, gfx::Color{20, 20, 22, 255});
    const int count = std::clamp(static_cast<int>(a * 22), 10, 40);
    const float pitch = a * 0.8f / count;
    for (int i = 0; i < count; ++i) {
        gfx::AddBox(out, pitch * 0.55f, tall * 0.62f, 0.0035f, Part::Metal, -a * 0.4f + pitch * (i + 0.5f),
                    cy + (h > 0 ? -tall * 0.1f : tall * 0.1f), z + 0.0055f);
    }
}

} // namespace

std::optional<gfx::Color> ApplyMould(GameObject& o, const std::string& style) {
    const Mould* m = Find(style);
    if (m == nullptr) {
        return std::nullopt;
    }
    o.shape = std::string(m->shape);
    o.style = style;
    o.aspect = m->aspect;
    o.depth = m->depth;
    o.label = m->label;
    o.label_edge = std::string(m->label_edge);
    o.grip = 0;
    return m->shell;
}

std::optional<std::vector<Vec2>> MouldOutline(const GameObject& o) {
    const Mould* m = Find(o.style);
    if (m == nullptr) {
        return std::nullopt;
    }
    return OutlineOf(*m, o.aspect);
}

bool BuildMould(Built& b, const GameObject& o) {
    const Mould* m = Find(o.style);
    if (m == nullptr) {
        return false;
    }
    const float a = o.aspect, d = o.depth, face = d * 0.5f;
    const float gz = face + (o.photo ? 0.0009f : 0.0014f);
    auto& shell = b.Shell(o);
    const Part part = ShellPart(o);
    const Part relief = o.photo ? Part::Photo : part;
    const float photo_w = o.photo ? a : 0.0f;
    const std::vector<Vec2> outline = OutlineOf(*m, a);

    // 1. Primary moulded body slab (photo-textured across front & front bevel when o.photo).
    gfx::SlabParts slab = All(part);
    if (o.photo) {
        slab.front = Part::Photo;
        slab.bevel = Part::Photo;
        slab.back = Part::Back;
    }
    gfx::AddSlab(shell, outline, d, std::min(0.012f, d * 0.20f), slab);

    // Parting seam dividing front and back injection-molded halves on solid cartridges.
    if (o.shape == "cartridge" && d >= 0.09f && !o.smoke) {
        gfx::AddSeamRing(b.solid, outline, 0.0038f, 0.0008f, 0.0f, Part::Dark, 0, 0, 0.36f);
    }

    // 2. Macro sculpted 3D contours (Jaguar handle, GBA crescent brow, GBC convex dome, SFC pillow).
    if (m->handle && !o.photo) {
        gfx::AddSlab(shell, RoundedOutline(a * 0.94f, 0.17f, 0.08f, 0.02f), d * 1.32f, 0.022f, All(part), d * 0.10f, 0,
                     0.5f - 0.085f, 3);
    }
    if (m->top_band > 0 && !o.photo) {
        // Sleek recessed GAME BOY ADVANCE crescent brow under the curved top arch (untextured fallback).
        gfx::AddGroove(shell, RoundedOutline(a * 0.66f, m->top_band * 0.92f, 0.052f, 0.022f, 0, 6), 0.013f, gz, 0,
                       0.5f - 0.052f - m->top_band * 0.5f, part, false, 0.0f);
    }
    if (m->top_bulge) {
        // GBC iconic raised convex upper brow pillow — photo-UV-mapped so the GAME BOY COLOR
        // logo curves smoothly in 3D and catches an arched highlight across the photograph.
        gfx::AddDomedCap(shell, RoundedOutline(a * 0.72f, 0.185f, 0.048f, 0.042f, 0, 8), o.photo ? 0.011f : 0.016f,
                         relief, face - 0.0008f, 0, 0.318f, o.photo ? 0.88f : 0.76f, 5, photo_w);
    }
    if (m->sfc_dome) {
        // PAL SNES / Super Famicom smooth subtle pillow dome on upper shell.
        gfx::AddDomedCap(shell, RoundedOutline(a * 0.86f, 0.24f, 0.08f, 0.05f, 0, 8), o.photo ? 0.012f : 0.018f,
                         relief, face - 0.0015f, 0, 0.33f, 0.86f, 4, photo_w);
        if (!o.photo) {
            for (const float side : {-1.0f, 1.0f}) {
                gfx::AddGroove(shell, RoundedOutline(0.10f, 0.28f, 0.03f, 0.03f, 0, 4), 0.011f, gz,
                               side * (a * 0.5f - 0.095f), -0.22f, part, false, 0.0f);
            }
        }
    }
    if (m->ridge) {
        gfx::AddGroove(shell, RoundedOutline(a * 0.86f, 0.048f, 0.018f, 0.018f, 0, 4), o.photo ? 0.009f : 0.012f, gz,
                       0, 0.5f - 0.055f, relief, true, photo_w);
    }

    // 3. Flush recessed label well groove + laminated vinyl sticker (when no full cart photo).
    AddLabelWell(shell, o, face, part);
    if (!o.photo) {
        AddSticker(b.solid, o, face);
    }

    // 4. Console-specific sculpted front details (photo-UV-mapped when o.photo).
    const gfx::Rect& l = o.label;
    const Vec2 lc = Centre(o, l);
    const float label_top = 0.5f - l.y, label_bottom = 0.5f - (l.y + l.h);
    const float low = m->band > 0 ? -0.5f + m->band + 0.02f : -0.5f + 0.025f + std::max(0.0f, m->contacts);
    const float high = 0.5f - 0.04f - std::max(0.0f, -m->contacts) - (m->ridge || m->handle ? 0.12f : 0) -
                       (m->top_band > 0 ? m->top_band + 0.03f : 0) - (m->top_bulge ? 0.18f : 0);
    const bool below = label_bottom - low >= high - label_top;
    const float free_top = below ? label_bottom - 0.02f : high;
    float free_bottom = below ? low : label_top + 0.04f;
    const float side_left = -a * 0.5f + 0.05f, side_right = lc.x - l.w * a * 0.5f - 0.035f;

    if (m->nes_front) {
        // NES asymmetric left stepped fluted channel + upper thumb pocket + 9 horizontal louvers.
        const float ch_x = -a * 0.5f + 0.145f;
        gfx::AddGroove(shell, RoundedOutline(0.155f, 0.20f, 0.014f, 0.014f, 0, 4), 0.011f, gz, ch_x, 0.335f, relief,
                       false, photo_w);
        for (int i = 0; i < 9; ++i) {
            if (o.photo) {
                gfx::AddGroove(shell, RoundedOutline(0.135f, 0.020f, 0.004f, 0.004f, 0, 2), 0.007f, gz, ch_x,
                               0.16f - static_cast<float>(i) * 0.056f, relief, false, photo_w);
            } else {
                gfx::AddExtrudedRib(shell, RoundedOutline(0.132f, 0.020f, 0.004f, 0.004f, 0, 2), 0.008f, 0.003f, part,
                                    face, ch_x, 0.16f - static_cast<float>(i) * 0.056f, 0.58f);
            }
        }
    }
    if (m->lock_pockets) {
        // NA SNES twin raised side pillars + twin bottom-front lock pockets.
        for (const float side : {-1.0f, 1.0f}) {
            gfx::AddExtrudedRib(shell, RoundedOutline(0.130f, 0.80f, 0.024f, 0.024f, 0, 4), o.photo ? 0.009f : 0.016f,
                                o.photo ? 0.005f : 0.007f, relief, face - 0.0005f, side * (a * 0.5f - 0.095f), 0.06f,
                                o.photo ? 0.84f : 0.70f, photo_w);
            gfx::AddGroove(shell, RoundedOutline(0.130f, 0.090f, 0.012f, 0.012f, 0, 4), 0.010f, gz, side * a * 0.27f,
                           -0.355f, relief, false, photo_w);
        }
    }
    if (m->side_grips) {
        if (m->outline == Outline::ArchTop) {
            // N64 deep curved side finger wells + lower edge micro-grip ridges.
            for (const float side : {-1.0f, 1.0f}) {
                gfx::AddGroove(shell, RoundedOutline(a * 0.17f, 0.66f, 0.068f, 0.028f, 0, 6), 0.012f, gz,
                               side * a * 0.355f, -0.02f, relief, false, photo_w);
                for (int i = 0; i < 5; ++i) {
                    gfx::AddGroove(shell, RoundedOutline(0.088f, 0.011f, 0.003f, 0.003f, 0, 2), 0.0045f, gz,
                                   side * a * 0.425f, -0.40f + static_cast<float>(i) * 0.032f, relief, false, photo_w);
                }
            }
        } else {
            // GBC 5 short crisp horizontal grip ticks along upper outer rails.
            const float rw = a * 0.055f;
            for (const float side : {-1.0f, 1.0f}) {
                for (int i = 0; i < 5; ++i) {
                    gfx::AddGroove(shell, RoundedOutline(rw, 0.010f, 0.003f, 0.003f, 0, 2), 0.0042f, gz,
                                   side * (a * 0.5f - rw * 0.5f - 0.005f), 0.370f - static_cast<float>(i) * 0.028f,
                                   relief, false, photo_w);
                }
            }
        }
    }
    if (m->flutes > 0 && side_right - side_left > 0.04f) {
        const float pitch = (side_right - side_left) / m->flutes;
        for (int i = 0; i < m->flutes; ++i) {
            for (const float side : {-1.0f, 1.0f}) {
                const float x = side * (side_left + pitch * (i + 0.5f));
                gfx::AddGroove(shell, RoundedOutline(pitch * 0.42f, l.h, 0.005f, 0.005f, 0, 2), pitch * 0.16f, gz, x,
                               lc.y, relief, false, photo_w);
            }
        }
    }
    if (m->ribs > 0 && side_right - side_left > 0.04f) {
        const float pitch = l.h / m->ribs, w = side_right - side_left;
        for (int i = 0; i < m->ribs; ++i) {
            const float y = label_top - pitch * (i + 0.5f);
            for (const float side : {-1.0f, 1.0f}) {
                gfx::AddGroove(shell, RoundedOutline(w, pitch * 0.38f, 0.005f, 0.005f, 0, 2), pitch * 0.15f, gz,
                               side * (side_left + w * 0.5f), y, relief, false, photo_w);
            }
        }
    }

    float free_y = free_top;
    if (m->slot) {
        gfx::AddGroove(shell, RoundedOutline(a * 0.60f, 0.042f, 0.018f, 0.018f, 0, 5), 0.011f, gz, 0, free_y - 0.04f,
                       relief, false, photo_w);
        free_y -= 0.10f;
    }
    if (m->arrow && free_y - free_bottom > 0.03f) {
        const float ay = below ? (free_top + free_bottom) * 0.5f : free_y - 0.05f;
        const float dir = below ? 1.0f : -1.0f;
        const float ax = m->nes_front ? lc.x : 0.0f;
        const bool is_gba = (o.style == "pocket_wide");
        const bool is_card = (o.style == "nds" || o.style == "n3ds" || o.style == "switch");
        const float hw = is_gba ? 0.105f : (is_card ? 0.040f : 0.050f);
        const float hh = is_gba ? 0.022f : (is_card ? 0.014f : 0.024f);
        const std::vector<Vec2> tri = {{ax, ay - hh * dir}, {ax + hw, ay + hh * dir}, {ax - hw, ay + hh * dir}};
        gfx::AddGroove(shell, tri, is_card ? 0.006f : 0.009f, gz, 0, 0, relief, false, photo_w);
        if (below) {
            free_bottom += 0.08f;
        } else {
            free_y -= 0.08f;
        }
    }
    if (m->grips > 0 && free_y - free_bottom > 0.06f) {
        const float span = std::min(free_y - free_bottom, 0.05f * m->grips + 0.02f);
        const float top = below ? free_y : free_bottom + span, gap = span / m->grips;
        for (int i = 0; i < m->grips; ++i) {
            const float h = std::min(0.017f, gap * 0.45f);
            gfx::AddGroove(shell, RoundedOutline(a * 0.52f, h, h * 0.42f, h * 0.42f, 0, 2), h * 0.45f, gz, 0,
                           top - gap * (i + 0.5f), relief, false, photo_w);
        }
    }
    if (m->screws && !o.photo) {
        for (const float side : {-1.0f, 1.0f}) {
            const float sx = side * a * 0.38f, sy = -0.5f + m->cut_h * 0.5f + 0.04f;
            gfx::AddRecessPocket(b.solid, RoundedOutline(0.046f, 0.046f, 0.022f, 0.022f, 0, 6), 0.0035f, 0.010f, part,
                                 Part::Dark, face, sx, sy, 0.40f);
            const std::size_t from = b.solid.size();
            gfx::AddRing(b.solid, 0.0f, 0.014f, 0.003f, Part::Steel, Part::Steel, face + 0.0015f, 16);
            for (std::size_t i = from; i < b.solid.size(); ++i) {
                b.solid[i].x += sx;
                b.solid[i].y += sy;
            }
        }
    }
    if (m->contacts != 0 && !o.photo) {
        AddContacts(b.solid, o, m->contacts, face);
    }
    if (m->band > 0 && !o.photo) {
        const std::size_t from = b.solid.size();
        gfx::AddBox(b.solid, a * 0.97f, m->band, 0.006f, Part::Paint, 0, -0.5f + m->band * 0.5f + 0.012f,
                    face + 0.001f);
        PaintFrom(b.solid, from, gfx::Color{28, 30, 34, 255});
    }

    // 5. Internal PCB inside translucent shells + open bottom edge connector + authentic back.
    if (o.smoke) {
        AddBoard(b.solid, o, a > 1.2f);
    }
    if (o.shape == "cartridge" && m->contacts == 0 && d >= 0.11f) {
        AddBottomConnector(b.solid, o);
    }
    if (!o.has_back_photo && (o.shape == "cartridge" || (o.shape == "card" && m->contacts == 0))) {
        const int screw_count = (o.style == "nes") ? 3 : (o.style == "snes" || o.style == "sfc" || o.style == "n64" ||
                                                          o.style == "megadrive")
                                                             ? 2
                                                             : 1;
        AddBack(b.solid, o, o.shape == "cartridge" && o.style != "nds" && o.style != "n3ds", screw_count);
    }
    return true;
}

void BuildUmdShell(std::vector<gfx::MeshVertex>& solid, std::vector<gfx::MeshVertex>& clear) {
    // 65 x 64 x 4.2 mm PSP UMD caddy around a 1.0-unit disc: frosted translucent polycarbonate
    // shell, circular viewing bezel, side grip notches, rear sliding read-shutter opening,
    // and central brushed-steel magnetic clamping hub.
    constexpr float R = 0.545f, BOTTOM = -0.528f;
    std::vector<Vec2> outline;
    outline.push_back({-R + 0.095f, BOTTOM});
    outline.push_back({R - 0.125f, BOTTOM});
    outline.push_back({R, BOTTOM + 0.125f});
    for (int k = 0; k <= 28; ++k) {
        const float t = PI * static_cast<float>(k) / 28;
        outline.push_back({R * std::cos(t), R * std::sin(t)});
    }
    outline.push_back({-R, BOTTOM + 0.095f});

    // Translucent frosted rear shell with recessed dark read-shutter window on the back.
    gfx::AddSlab(clear, outline, 0.022f, 0.007f, All(Part::Frosted), -0.022f, 0, 0, 3);
    // Rear shutter slot frame (visible when inspecting the UMD from behind!).
    gfx::AddRecessPocket(solid, RoundedOutline(0.32f, 0.44f, 0.03f, 0.03f, 0, 5), 0.005f, 0.018f, Part::Dark,
                         Part::DiscData, -0.033f, 0.14f, -0.10f, 0.42f, true);

    // Outer frosted translucent retaining bezel ring around the disc perimeter.
    gfx::AddBeveledRing(clear, 0.488f, 0.544f, 0.038f, 0.006f, Part::Frosted, Part::Frosted, Part::AcrylicEdge, 0.0f,
                        56);

    // Sculpted lower frosted retaining lip + side grip notches.
    gfx::AddSlab(clear, RoundedOutline(2 * R - 0.055f, 0.145f, 0.012f, 0.062f, 0, 5), 0.044f, 0.009f,
                 All(Part::Frosted), 0.0f, 0, BOTTOM + 0.082f, 3);
    for (const float side : {-1.0f, 1.0f}) {
        gfx::AddBox(solid, 0.016f, 0.07f, 0.020f, Part::Dark, side * (R - 0.005f), -0.18f, 0.0f, 0.45f);
    }

    // Central magnetic clamping ring: white inner collar + brushed steel magnetic hub ring.
    gfx::AddBeveledRing(solid, 0.036f, 0.096f, 0.011f, 0.003f, Part::Paper, Part::Paper, Part::Paper, 0.013f, 32);
    gfx::AddBeveledRing(solid, 0.020f, 0.058f, 0.006f, 0.002f, Part::Steel, Part::Steel, Part::Steel, 0.018f, 28);

    // Crystal-clear polycarbonate viewing window across the front opening.
    gfx::AddSlab(clear, outline, 0.005f, 0.0025f, All(Part::Clear), 0.023f, 0, 0, 2);
}

} // namespace den::app
