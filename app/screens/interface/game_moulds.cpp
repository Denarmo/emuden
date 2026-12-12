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
    Advance,      // GBA: narrower bottom strip and outward-flared top grip lip
    Card,         // Nintendo DS card: bottom narrower, top right corner notched
    Card3ds,      // the same with the 3DS's tab standing out at the top right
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
    // 60 x 34.5 x 7.5 mm Game Boy Advance cartridge.
    {"pocket_wide", "cartridge", 1.73f, 0.217f, {52, 54, 60, 255}, {0.11f, 0.24f, 0.78f, 0.61f}, "none",
     Outline::Advance, 0.03f, 0.02f, 0.026f, 0.16f, 0, 0, 0, false, false, false, true, 0, 0, false, false, 0.13f,
     false, false, false, false, false, true},
    // 57 x 65 x 8.2 mm translucent Game Boy Color cartridge.
    {"gbc", "cartridge", 0.877f, 0.126f, {58, 61, 68, 168}, {0.105f, 0.28f, 0.79f, 0.57f}, "paper",
     Outline::Rect, 0.045f, 0.02f, 0, 0, 0, 0, 0, false, false, false, true, 0, 0, false, false, 0, true, false,
     false, true},
    // 33 x 35 x 3.8 mm Nintendo DS game card.
    {"nds", "cartridge", 0.943f, 0.109f, {48, 50, 56, 255}, {0.09f, 0.08f, 0.82f, 0.68f}, "none", Outline::Card,
     0.035f, 0.03f, 0.03f, 0.2f, 0, 0, 0, false, false, false, true},
    // Nintendo 3DS game card with top-right lock tab.
    {"n3ds", "cartridge", 0.943f, 0.109f, {222, 224, 228, 255}, {0.09f, 0.08f, 0.82f, 0.68f}, "none",
     Outline::Card3ds, 0.035f, 0.03f, 0.03f, 0.2f, 0, 0, 0, false, false, false, true},
    // 21 x 31 x 3.8 mm Switch / Switch 2 game card.
    {"switch", "card", 0.677f, 0.123f, {46, 48, 54, 255}, {0.09f, 0.07f, 0.82f, 0.75f}, "none", Outline::SwitchCard,
     0.065f, 0.035f, 0.018f, 0.14f, 0, 0, 0, false, false, false, true},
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
        const float sx = 0.018f, sy = -0.5f + 0.11f, gy = 0.5f - m.cut_h, flare = m.cut_w;
        return Rounded({{-x + sx, -0.5f, rb},
                        {x - sx, -0.5f, rb},
                        {x - sx, sy, 0},
                        {x, sy + sx, 0},
                        {x, gy, 0},
                        {x + flare, gy + flare, 0},
                        {x + flare, 0.5f, rt},
                        {-x - flare, 0.5f, rt},
                        {-x - flare, gy + flare, 0},
                        {-x, gy, 0},
                        {-x, sy + sx, 0},
                        {-x + sx, sy, 0}});
    }
    case Outline::Card:
    case Outline::Card3ds: {
        const float sx = m.cut_w, sy = -0.5f + m.cut_h, notch = 0.1f;
        std::vector<Corner> c{{-x + sx, -0.5f, rb}, {x - sx, -0.5f, rb}, {x - sx, sy, 0}, {x, sy + sx, 0}};
        if (m.outline == Outline::Card3ds) {
            const float tab = 0.035f;
            c.push_back({x, 0.30f, 0});
            c.push_back({x + tab, 0.34f, 0});
            c.push_back({x + tab, 0.5f, rt});
        } else {
            c.push_back({x, 0.5f - notch, 0});
            c.push_back({x - notch, 0.5f, 0});
        }
        c.push_back({-x, 0.5f, rt});
        c.push_back({-x, sy + sx, 0});
        c.push_back({-x + sx, sy, 0});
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
    auto& shell = b.Shell(o);
    const Part part = ShellPart(o);
    const std::vector<Vec2> outline = OutlineOf(*m, a);

    // 1. Primary moulded body slab.
    gfx::SlabParts slab = All(part);
    gfx::AddSlab(shell, outline, d, std::min(0.013f, d * 0.22f), slab);

    // Parting seam dividing front and back injection-molded halves on solid cartridges.
    if (o.shape == "cartridge" && d >= 0.09f && !o.smoke) {
        gfx::AddSeamRing(b.solid, outline, 0.0038f, 0.0008f, 0.0f, Part::Dark, 0, 0, 0.36f);
    }

    // 2. Macro sculpted 3D contours (GBA flared lip, Jaguar top handle, GBC dome, SFC pillow).
    if (m->gba_lip) {
        // GBA's thicker ergonomic top grip lip protruding slightly on front & back.
        gfx::AddExtrudedRib(shell, RoundedOutline(a * 0.96f, 0.145f, 0.025f, 0.018f, 0, 4), 0.014f, 0.006f, part,
                            face - 0.001f, 0, 0.5f - 0.076f, 0.72f);
        gfx::AddExtrudedRib(shell, RoundedOutline(a * 0.96f, 0.145f, 0.025f, 0.018f, 0, 4), -0.010f, 0.005f, part,
                            -face + 0.001f, 0, 0.5f - 0.076f, 0.72f);
    }
    if (m->handle) {
        gfx::AddSlab(shell, RoundedOutline(a * 0.94f, 0.17f, 0.08f, 0.02f), d * 1.32f, 0.022f, All(part), d * 0.10f, 0,
                     0.5f - 0.085f, 3);
    }
    if (m->top_band > 0) {
        const float z_top = m->gba_lip ? face + 0.013f : face;
        gfx::AddRecessPocket(shell, RoundedOutline(a * 0.68f, m->top_band * 0.88f, 0.022f, 0.022f, 0, 5), 0.0045f,
                             0.015f, part, part, z_top, 0, 0.5f - 0.028f - m->top_band * 0.5f, 0.58f);
    }
    if (m->top_bulge) {
        // GBC iconic raised convex domed oval along the top.
        gfx::AddDomedCap(shell, RoundedOutline(a * 0.66f, 0.135f, 0.062f, 0.062f, 0, 8), 0.022f, part, face - 0.001f, 0,
                         0.5f - 0.102f, 0.74f, 5);
    }
    if (m->sfc_dome) {
        // PAL SNES / Super Famicom smooth subtle pillow dome on upper shell + side finger pads.
        gfx::AddDomedCap(shell, RoundedOutline(a * 0.86f, 0.24f, 0.08f, 0.05f, 0, 8), 0.018f, part, face - 0.002f, 0,
                         0.33f, 0.82f, 4);
        for (const float side : {-1.0f, 1.0f}) {
            gfx::AddRecessPocket(shell, RoundedOutline(0.10f, 0.28f, 0.03f, 0.03f, 0, 4), 0.003f, 0.012f, part, part,
                                 face, side * (a * 0.5f - 0.095f), -0.22f, 0.68f);
        }
    }
    if (m->ridge) {
        gfx::AddExtrudedRib(shell, RoundedOutline(a * 0.86f, 0.048f, 0.018f, 0.018f, 0, 4), 0.011f, 0.0045f, part,
                            face - 0.001f, 0, 0.5f - 0.055f, 0.65f);
    }

    // 3. True 3D recessed label well + laminated vinyl sticker.
    AddLabelWell(shell, o, face, part);
    AddSticker(b.solid, o, face);

    // 4. Console-specific sculpted front details (NES fluted channel, SNES lock pockets, N64 indents, ribs).
    const gfx::Rect& l = o.label;
    const Vec2 lc = Centre(o, l);
    const float label_top = 0.5f - l.y, label_bottom = 0.5f - (l.y + l.h);
    const float low = m->band > 0 ? -0.5f + m->band + 0.02f : -0.5f + 0.04f + std::max(0.0f, m->contacts);
    const float high = 0.5f - 0.04f - std::max(0.0f, -m->contacts) - (m->ridge || m->handle ? 0.12f : 0) -
                       (m->top_band > 0 ? m->top_band + 0.03f : 0) - (m->top_bulge ? 0.14f : 0);
    const bool below = label_bottom - low >= high - label_top;
    const float free_top = below ? label_bottom - 0.04f : high;
    float free_bottom = below ? low : label_top + 0.04f;
    const float side_left = -a * 0.5f + 0.05f, side_right = lc.x - l.w * a * 0.5f - 0.035f;

    if (m->nes_front) {
        // NES asymmetric left stepped fluted channel + upper thumb pocket + 9 real extruded louvers.
        const float ch_x = -a * 0.5f + 0.145f;
        gfx::AddRecessPocket(shell, RoundedOutline(0.175f, 0.84f, 0.016f, 0.016f, 0, 4), 0.006f, 0.012f, part, part,
                             face, ch_x, 0.02f, 0.54f);
        gfx::AddRecessPocket(shell, RoundedOutline(0.14f, 0.19f, 0.014f, 0.014f, 0, 4), 0.005f, 0.011f, part,
                             Part::Dark, face + 0.001f, ch_x, 0.325f, 0.48f);
        for (int i = 0; i < 9; ++i) {
            gfx::AddExtrudedRib(shell, RoundedOutline(0.132f, 0.020f, 0.004f, 0.004f, 0, 2), 0.0085f, 0.003f, part,
                                face + 0.001f, ch_x, 0.16f - static_cast<float>(i) * 0.056f, 0.56f);
        }
    }
    if (m->lock_pockets) {
        // NA SNES protruding twin side pillars + deep twin bottom-front lock pockets.
        for (const float side : {-1.0f, 1.0f}) {
            gfx::AddExtrudedRib(shell, RoundedOutline(0.135f, 0.82f, 0.024f, 0.024f, 0, 4), 0.018f, 0.008f, part,
                                face - 0.001f, side * (a * 0.5f - 0.095f), 0.06f, 0.68f);
            gfx::AddRecessPocket(shell, RoundedOutline(0.135f, 0.095f, 0.014f, 0.014f, 0, 4), 0.0055f, 0.014f, part,
                                 Part::Dark, face, side * a * 0.27f, -0.355f, 0.44f);
        }
    }
    if (m->side_grips) {
        if (m->outline == Outline::ArchTop) {
            // N64 deep curved side finger wells + lower edge micro-grip ridges.
            for (const float side : {-1.0f, 1.0f}) {
                gfx::AddRecessPocket(shell, RoundedOutline(a * 0.17f, 0.66f, 0.068f, 0.028f, 0, 6), 0.005f, 0.016f,
                                     part, part, face, side * a * 0.355f, -0.02f, 0.60f);
                for (int i = 0; i < 5; ++i) {
                    gfx::AddExtrudedRib(shell, RoundedOutline(0.088f, 0.011f, 0.003f, 0.003f, 0, 2), 0.0065f, 0.0025f,
                                        part, face, side * a * 0.425f, -0.40f + static_cast<float>(i) * 0.032f, 0.58f);
                }
            }
        } else {
            // GBC upper left/right extruded tactile grip ribs.
            for (const float side : {-1.0f, 1.0f}) {
                for (int i = 0; i < 5; ++i) {
                    gfx::AddExtrudedRib(shell, RoundedOutline(0.105f, 0.011f, 0.003f, 0.003f, 0, 2), 0.0065f, 0.0025f,
                                        part, face, side * a * 0.415f, 0.27f + static_cast<float>(i) * 0.032f, 0.58f);
                }
            }
        }
    }
    if (m->flutes > 0 && side_right - side_left > 0.04f) {
        const float pitch = (side_right - side_left) / m->flutes;
        for (int i = 0; i < m->flutes; ++i) {
            for (const float side : {-1.0f, 1.0f}) {
                const float x = side * (side_left + pitch * (i + 0.5f));
                gfx::AddExtrudedRib(shell, RoundedOutline(pitch * 0.42f, l.h, 0.005f, 0.005f, 0, 2), 0.006f, 0.0022f,
                                    part, face, x, lc.y, 0.62f);
            }
        }
    }
    if (m->ribs > 0 && side_right - side_left > 0.04f) {
        const float pitch = l.h / m->ribs, w = side_right - side_left;
        for (int i = 0; i < m->ribs; ++i) {
            const float y = label_top - pitch * (i + 0.5f);
            for (const float side : {-1.0f, 1.0f}) {
                gfx::AddExtrudedRib(shell, RoundedOutline(w, pitch * 0.38f, 0.005f, 0.005f, 0, 2), 0.007f, 0.0025f,
                                    part, face, side * (side_left + w * 0.5f), y, 0.60f);
            }
        }
    }

    float free_y = free_top;
    if (m->slot) {
        gfx::AddRecessPocket(shell, RoundedOutline(a * 0.60f, 0.042f, 0.018f, 0.018f, 0, 5), 0.0045f, 0.014f, part,
                             Part::Dark, face, 0, free_y - 0.04f, 0.46f);
        free_y -= 0.10f;
    }
    if (m->arrow && free_y - free_bottom > 0.08f) {
        const float ay = below ? free_bottom + 0.05f : free_y - 0.05f;
        const float dir = below ? 1.0f : -1.0f;
        const float ax = m->nes_front ? lc.x : 0.0f;
        const std::vector<Vec2> tri = {{ax, ay - 0.026f * dir}, {ax + 0.048f, ay + 0.020f * dir},
                                       {ax - 0.048f, ay + 0.020f * dir}};
        gfx::AddRecessPocket(shell, tri, 0.0032f, 0.010f, part, part, face, 0, 0, 0.62f);
        if (below) {
            free_bottom += 0.1f;
        } else {
            free_y -= 0.1f;
        }
    }
    if (m->grips > 0 && free_y - free_bottom > 0.06f) {
        const float span = std::min(free_y - free_bottom, 0.05f * m->grips + 0.02f);
        const float top = below ? free_y : free_bottom + span, gap = span / m->grips;
        for (int i = 0; i < m->grips; ++i) {
            const float h = std::min(0.017f, gap * 0.45f);
            gfx::AddExtrudedRib(shell, RoundedOutline(a * 0.52f, h, h * 0.42f, h * 0.42f, 0, 2), 0.007f, 0.0025f, part,
                                face, 0, top - gap * (i + 0.5f), 0.60f);
        }
    }
    if (m->screws) {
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
    if (m->contacts != 0) {
        AddContacts(b.solid, o, m->contacts, face);
    }
    if (m->band > 0) {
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
    if (o.shape == "cartridge" || (o.shape == "card" && m->contacts == 0)) {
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
