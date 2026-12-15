// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "den/app/game_objects.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <format>
#include <map>

#include "den/app/registry.h"
#include "den/gfx/mesh_shapes.h"
#include "object_build.h"

namespace den::app {

namespace {

using gfx::Part;
using gfx::RoundedOutline;
using gfx::SlabParts;

struct ShapeDefaults {
    const char* shape;
    float aspect, depth;
    gfx::Color shell;
    gfx::Rect label;
    float radius, notch;
    int grip;
};

constexpr ShapeDefaults SHAPES[] = {
    {"cartridge", 0.9f, 0.16f, {143, 144, 150, 255}, {0.1f, 0.1f, 0.8f, 0.6f}, 0.03f, 0, 4},
    {"card", 0.86f, 0.07f, {58, 59, 66, 255}, {0.07f, 0.17f, 0.86f, 0.76f}, 0.06f, 0.08f, 0},
    {"case", 0.7f, 0.075f, {18, 18, 22, 255}, {0, 0, 1, 1}, 0.025f, 0, 0},
    {"jewel", 1.12f, 0.072f, {16, 16, 20, 255}, {0, 0, 1, 1}, 0.011f, 0, 0},
    {"disc", 1.0f, 0.012f, {200, 204, 212, 255}, {0, 0, 1, 1}, 0, 0, 0},
};

struct StyleDefaults {
    const char* style;
    float aspect, depth;
    gfx::Rect label;
    int grip;
    const char* label_edge;
};

constexpr StyleDefaults STYLES[] = {
    {"pocket", 0.877f, 0.126f, {0.125f, 0.285f, 0.750f, 0.580f}, 5, "foil"},
};

gfx::Rect ClampStickerRect(gfx::Rect r) {
    if (r.y < 0.018f) {
        const float trim = 0.018f - r.y;
        r.y = 0.018f;
        r.h = std::max(0.05f, r.h - trim);
    }
    if (r.y + r.h > 0.982f) {
        r.h = std::max(0.05f, 0.982f - r.y);
    }
    return r;
}

std::vector<gfx::Vec2> PocketOutline(float a) {
    const float x = a * 0.5f, rt = 0.028f, rb = 0.018f;
    // Real Game Boy DMG top-right power-switch notch (~9.5% wide, ~4.8% tall).
    const float notch_x = x - 0.095f * a, notch_y = 0.452f;
    constexpr float PI = 3.14159265f;
    std::vector<gfx::Vec2> pts;
    const auto arc = [&](float cx, float cy, float r, float from, float to, int steps) {
        for (int i = 0; i <= steps; ++i) {
            const float ang = from + (to - from) * static_cast<float>(i) / steps;
            pts.push_back({cx + std::cos(ang) * r, cy + std::sin(ang) * r});
        }
    };
    arc(x - rb, -0.5f + rb, rb, -PI * 0.5f, 0.0f, 5);
    pts.push_back({x, notch_y});
    pts.push_back({notch_x, notch_y});
    pts.push_back({notch_x, 0.5f});
    arc(-x + rt, 0.5f - rt, rt, PI * 0.5f, PI, 5);
    arc(-x + rb, -0.5f + rb, rb, PI, PI * 1.5f, 5);
    return pts;
}

// Sticker / label-well outline: matches DS/3DS bottom-left 45-degree chamfer or rounded rect.
std::vector<gfx::Vec2> StickerOutline(const GameObject& o, float w, float h, float r) {
    if (o.style != "nds" && o.style != "n3ds") {
        return RoundedOutline(w, h, r, r, 0, 5);
    }
    const float x = w * 0.5f, y = h * 0.5f;
    const float rr = std::clamp(r, 0.0f, std::min(x, y) * 0.4f);
    const float clip = std::min(w, h) * 0.115f;
    constexpr float PI = 3.14159265f;
    std::vector<gfx::Vec2> pts;
    const auto arc = [&](float cx, float cy, float rad, float from, float to) {
        if (rad <= 0.0f) {
            pts.push_back({cx, cy});
            return;
        }
        for (int i = 0; i <= 4; ++i) {
            const float ang = from + (to - from) * static_cast<float>(i) / 4.0f;
            pts.push_back({cx + std::cos(ang) * rad, cy + std::sin(ang) * rad});
        }
    };
    pts.push_back({-x + clip, -y});
    arc(x - rr, -y + rr, rr, -PI * 0.5f, 0.0f);
    arc(x - rr, y - rr, rr, 0.0f, PI * 0.5f);
    arc(-x + rr, y - rr, rr, PI * 0.5f, PI);
    pts.push_back({-x, -y + clip});
    return pts;
}

} // namespace

SlabParts All(Part part) {
    return SlabParts{part, part, part, part, part};
}

Part ShellPart(const GameObject& o) {
    return o.smoke ? Part::Smoke : Part::Shell;
}

gfx::Vec2 Centre(const GameObject& o, const gfx::Rect& r) {
    return {(r.x + r.w * 0.5f - 0.5f) * o.aspect, 0.5f - (r.y + r.h * 0.5f)};
}

void AddLabelWell(std::vector<gfx::MeshVertex>& out, const GameObject& o, float z, Part part) {
    const float a = o.aspect;
    const gfx::Rect& l = o.label;
    const gfx::Vec2 lc = Centre(o, l);
    const float margin = 0.015f;
    const float well_top = std::min(0.486f, 0.5f - l.y + margin);
    const float well_bottom = std::max(-0.486f, 0.5f - (l.y + l.h) - margin);
    const float well_w = std::min(a - 0.030f, l.w * a + 2.0f * margin);
    const float well_h = std::max(0.06f, well_top - well_bottom);
    const float wy = (well_top + well_bottom) * 0.5f;
    const float r = (o.style == "pocket_wide") ? 0.044f : 0.022f;
    const Part relief = o.photo ? Part::Photo : part;
    const float photo_w = o.photo ? a : 0.0f;
    const float gw = o.photo ? 0.0080f : 0.0110f;
    const float gz = z + (o.photo ? 0.0009f : 0.0014f);
    gfx::AddGroove(out, StickerOutline(o, well_w, well_h, r), gw, gz, lc.x, wy, relief, false, photo_w);
}

void AddSticker(std::vector<gfx::MeshVertex>& out, const GameObject& o, float z) {
    const float a = o.aspect;
    const gfx::Rect c = ClampStickerRect(o.CoverRect());
    const gfx::Vec2 cc = Centre(o, c);
    const float r = (o.style == "pocket_wide") ? 0.036f : 0.012f;
    if (o.label_edge.empty() || o.label_edge == "none") {
        SlabParts parts = All(Part::Paper);
        parts.front = Part::Label;
        gfx::AddSlab(out, StickerOutline(o, c.w * a, c.h, r), 0.0028f, 0.0009f, parts, z + 0.0014f, cc.x, cc.y, 2);
        return;
    }
    const Part edge = o.label_edge == "foil" ? Part::Steel : Part::Paper;
    const gfx::Rect lbl = ClampStickerRect(o.label);
    const gfx::Vec2 sc = Centre(o, lbl);
    gfx::AddSlab(out, StickerOutline(o, lbl.w * a, lbl.h, r), 0.0028f, 0.0009f, All(edge), z + 0.0014f, sc.x, sc.y, 2);
    gfx::AddSlab(out, RoundedOutline(c.w * a, c.h, 0.003f, 0.003f, 0, 2), 0.0012f, 0, All(Part::Label), z + 0.0034f,
                 cc.x, cc.y, 0);
}

void PaintFrom(std::vector<gfx::MeshVertex>& out, std::size_t from, gfx::Color color) {
    for (std::size_t i = from; i < out.size(); ++i) {
        out[i].u = static_cast<float>(color.r * 256 + color.g);
        out[i].v = static_cast<float>(color.b);
        out[i].part = static_cast<float>(Part::Paint);
    }
}

void AddHackSticker(std::vector<gfx::MeshVertex>& out, const GameObject& o, float z) {
    const float w = std::clamp(o.aspect * 0.32f, 0.16f, 0.3f), h = w * 104.0f / 256.0f;
    const gfx::Rect& l = o.label;
    const float x = (l.x + l.w - 0.5f) * o.aspect - w * 0.38f, y = 0.5f - l.y - h * 0.3f;
    SlabParts parts = All(Part::Steel);
    parts.front = Part::Sticker;
    const std::size_t from = out.size();
    gfx::AddSlab(out, RoundedOutline(w, h, 0, 0), 0.003f, 0, parts, 0, 0, 0, 0);
    const float c = std::cos(-0.12f), s = std::sin(-0.12f);
    for (std::size_t i = from; i < out.size(); ++i) {
        gfx::MeshVertex& v = out[i];
        const float vx = v.x, vy = v.y, nx = v.nx, ny = v.ny;
        v.x = vx * c - vy * s + x;
        v.y = vx * s + vy * c + y;
        v.z += z + 0.009f;
        v.nx = nx * c - ny * s;
        v.ny = nx * s + ny * c;
    }
}

// Detailed internal PCB visible inside translucent cartridges (GBC, WSC, PokeMini).
void AddBoard(std::vector<gfx::MeshVertex>& out, const GameObject& o, bool wide) {
    const float a = o.aspect, z = -o.depth * 0.10f;
    SlabParts board = All(Part::Board);
    board.side = Part::Dark;
    gfx::AddSlab(out, RoundedOutline(a * 0.86f, 0.89f, 0.012f, 0.012f, 0, 3), 0.011f, 0, board, z, 0, -0.03f, 0);
    // Exposed bottom PCB gold edge-connector fingers visible through the lower translucent shell.
    constexpr int FINGERS = 18;
    const float pitch = a * 0.72f / FINGERS;
    for (int i = 0; i < FINGERS; ++i) {
        gfx::AddBox(out, pitch * 0.56f, 0.095f, 0.014f, Part::Metal, -a * 0.36f + pitch * (i + 0.5f), -0.43f, z);
    }
    // Primary ROM IC + mapper/SRAM IC with metallic gull-wing pin rows.
    const float rom_x = -a * 0.16f, rom_y = wide ? 0.08f : -0.06f;
    const float rom_w = a * 0.30f, rom_h = 0.17f;
    gfx::AddBox(out, rom_w, rom_h, 0.016f, Part::Dark, rom_x, rom_y, z + 0.012f, 0.72f);
    for (int p = 0; p < 7; ++p) {
        const float py = rom_y - rom_h * 0.42f + rom_h * 0.84f * (static_cast<float>(p) / 6.0f);
        gfx::AddBox(out, 0.016f, 0.008f, 0.006f, Part::Steel, rom_x - rom_w * 0.5f - 0.008f, py, z + 0.008f);
        gfx::AddBox(out, 0.016f, 0.008f, 0.006f, Part::Steel, rom_x + rom_w * 0.5f + 0.008f, py, z + 0.008f);
    }
    const float mbc_x = a * 0.21f, mbc_y = wide ? -0.14f : -0.20f;
    const float mbc_w = a * 0.18f, mbc_h = 0.12f;
    gfx::AddBox(out, mbc_w, mbc_h, 0.014f, Part::Dark, mbc_x, mbc_y, z + 0.011f, 0.72f);
    for (int p = 0; p < 5; ++p) {
        const float px = mbc_x - mbc_w * 0.40f + mbc_w * 0.80f * (static_cast<float>(p) / 4.0f);
        gfx::AddBox(out, 0.008f, 0.014f, 0.005f, Part::Steel, px, mbc_y + mbc_h * 0.5f + 0.007f, z + 0.008f);
        gfx::AddBox(out, 0.008f, 0.014f, 0.005f, Part::Steel, px, mbc_y - mbc_h * 0.5f - 0.007f, z + 0.008f);
    }
    // Tiny SMD capacitors & resistors on the board.
    for (int i = 0; i < 4; ++i) {
        gfx::AddBox(out, 0.022f, 0.012f, 0.008f, Part::Metal, -a * 0.30f + static_cast<float>(i) * 0.048f, 0.18f,
                    z + 0.009f);
    }
    if (!wide) {
        // Coin-cell save battery + diagonal brushed-steel retainer clip tab!
        const float bx = a * 0.16f, by = 0.26f;
        const std::size_t from = out.size();
        gfx::AddBeveledRing(out, 0.0f, 0.125f, 0.020f, 0.004f, Part::Steel, Part::Steel, Part::Steel, z + 0.016f, 36);
        for (std::size_t i = from; i < out.size(); ++i) {
            out[i].x += bx;
            out[i].y += by;
        }
        gfx::AddBox(out, 0.042f, 0.28f, 0.006f, Part::Metal, bx, by, z + 0.027f);
    }
    // Internal molded screw post boss.
    gfx::AddRing(out, 0.012f, 0.036f, o.depth * 0.65f, Part::Dark, Part::Dark, 0.0f, 18);
}

// Open recessed bottom edge connector slot showing PCB card edge and gold fingers.
void AddBottomConnector(std::vector<gfx::MeshVertex>& out, const GameObject& o) {
    const float a = o.aspect, d = o.depth;
    const float slot_w = a * 0.72f;
    const float slot_d = d * 0.54f;
    // Recessed dark mouth along the bottom face (y = -0.5).
    gfx::AddBox(out, slot_w, 0.006f, slot_d, Part::Dark, 0, -0.499f, 0, 0.28f);
    // Green PCB card edge seated inside the bottom opening.
    gfx::AddBox(out, slot_w * 0.92f, 0.007f, 0.014f, Part::Board, 0, -0.498f, 0, 0.62f);
    // Gleaming gold connector pins visible along the PCB edge.
    constexpr int PINS = 14;
    const float pitch = slot_w * 0.84f / PINS;
    for (int i = 0; i < PINS; ++i) {
        gfx::AddBox(out, pitch * 0.55f, 0.008f, 0.018f, Part::Metal, -slot_w * 0.42f + pitch * (i + 0.5f), -0.498f, 0,
                    0.82f);
    }
}

// Authentic back: recessed screw wells with metallic screws, recessed molded caution panel,
// and (on cards) plastic pin-divider combs over gleaming gold contact pads.
void AddBack(std::vector<gfx::MeshVertex>& out, const GameObject& o, bool screw, int screw_count) {
    const float a = o.aspect, d = o.depth;
    const float back_z = -d * 0.5f;
    const Part shell_p = o.smoke ? Part::Dark : Part::Shell;

    const bool is_card = o.shape == "card" || o.style == "nds" || o.style == "n3ds";
    // Recessed rectangular back caution/info label mold panel (traditional cartridges, not flat game cards).
    if (o.shape == "cartridge" && !is_card && !o.smoke && a > 0.6f) {
        gfx::AddRecessPocket(out, RoundedOutline(a * 0.66f, 0.44f, 0.022f, 0.022f, 0, 4), 0.0032f, 0.012f, shell_p,
                             Part::BackPanel, back_z, 0, 0.06f, 0.68f, true);
    }

    if (screw) {
        std::vector<gfx::Vec2> spots;
        if (screw_count >= 3) {
            spots = {{0.0f, 0.36f}, {-a * 0.34f, -0.34f}, {a * 0.34f, -0.34f}};
        } else if (screw_count == 2) {
            spots = {{-a * 0.36f, -0.30f}, {a * 0.36f, -0.30f}};
        } else {
            spots = {{0.0f, -0.02f}};
        }
        for (const gfx::Vec2& sp : spots) {
            gfx::AddRecessPocket(out, RoundedOutline(0.052f, 0.052f, 0.024f, 0.024f, 0, 6), 0.0035f, 0.011f, shell_p,
                                 Part::Dark, back_z, sp.x, sp.y, 0.38f, true);
            const std::size_t from = out.size();
            gfx::AddRing(out, 0.0f, 0.015f, 0.003f, Part::Steel, Part::Steel, back_z - 0.0015f, 16);
            for (std::size_t i = from; i < out.size(); ++i) {
                out[i].x += sp.x;
                out[i].y += sp.y;
            }
        }
    }

    // Rear exposed gold contact pads with plastic pin-divider ribs (especially visible on DS/3DS/Switch cards).
    const float strip_h = is_card ? 0.145f : 0.068f;
    const float strip_y = -0.5f + strip_h * 0.5f + 0.032f;
    const float strip_x = (o.style == "nds" || o.style == "n3ds") ? a * 0.022f : 0.0f;
    const float strip_w = is_card ? a * 0.70f : a * 0.76f;
    gfx::AddBox(out, strip_w, strip_h, 0.005f, Part::Dark, strip_x, strip_y, back_z - 0.001f, 0.42f);
    const int contacts = is_card ? 10 : 14;
    const float pitch = (strip_w - 0.04f) / contacts;
    for (int i = 0; i < contacts; ++i) {
        const float px = strip_x - (strip_w - 0.04f) * 0.5f + pitch * (i + 0.5f);
        gfx::AddBox(out, pitch * 0.58f, strip_h * 0.82f, 0.0025f, Part::Metal, px, strip_y, back_z - 0.0035f);
        if (is_card && i + 1 < contacts) {
            // Iconic vertical plastic guide fins separating contacts on DS/3DS/Switch cards.
            gfx::AddBox(out, pitch * 0.24f, strip_h * 1.04f, 0.008f, shell_p, px + pitch * 0.5f, strip_y,
                        back_z - 0.003f, 0.86f);
        }
    }
}

namespace {

void BuildCartridge(Built& b, const GameObject& o) {
    const float a = o.aspect, d = o.depth, front = d * 0.5f;
    auto& shell = b.Shell(o);
    const Part part = ShellPart(o);
    const Part relief = o.photo ? Part::Photo : part;
    const float photo_w = o.photo ? a : 0.0f;
    const auto outline = RoundedOutline(a, 1, o.radius, 0.03f, o.notch);
    SlabParts slab = All(part);
    if (o.photo) {
        slab.front = Part::Photo;
        slab.bevel = Part::Photo;
        slab.back = Part::Back;
    }
    gfx::AddSlab(shell, outline, d, std::min(0.016f, d * 0.25f), slab);
    if (!o.smoke) {
        gfx::AddSeamRing(b.solid, outline, 0.0038f, 0.0008f, 0.0f, Part::Dark, 0, 0, 0.36f);
    }
    AddLabelWell(shell, o, front, part);
    if (!o.photo) {
        AddSticker(b.solid, o, front);
    }

    const float top = 0.5f - (o.label.y + o.label.h) - 0.05f, bottom = -0.5f + 0.05f;
    const int ridges = std::clamp(o.grip, 0, 8);
    if (ridges > 0 && top - bottom > 0.05f) {
        const float gap = (top - bottom) / ridges;
        for (int i = 0; i < ridges; ++i) {
            const float h = std::min(0.018f, gap * 0.45f);
            gfx::AddGroove(shell, RoundedOutline(a * 0.56f, h, h * 0.42f, h * 0.42f, 0, 2), h * 0.48f,
                           front + (o.photo ? 0.0009f : 0.0014f), 0, top - gap * (i + 0.5f), relief, false, photo_w);
        }
    }
    if (o.smoke) {
        AddBoard(b.solid, o, false);
    }
    AddBottomConnector(b.solid, o);
    if (!o.has_back_photo) {
        AddBack(b.solid, o, true);
    }
}

// Game Boy DMG cartridge after the real mould: crisp top-right power-switch notch (~4.8% tall),
// 5 upper side grip grooves, sunken Nintendo GAME BOY oval pill, flush recessed label well,
// downward insertion arrow, parting seam, bottom PCB connector slot and sculpted back.
void BuildPocket(Built& b, const GameObject& o) {
    const float a = o.aspect, d = o.depth, face = d * 0.5f;
    auto& shell = b.Shell(o);
    const Part part = ShellPart(o);
    const Part relief = o.photo ? Part::Photo : part;
    const float photo_w = o.photo ? a : 0.0f;
    const float gz = face + (o.photo ? 0.0009f : 0.0014f);
    const auto outline = PocketOutline(a);
    SlabParts slab = All(part);
    if (o.photo) {
        slab.front = Part::Photo;
        slab.bevel = Part::Photo;
        slab.back = Part::Back;
    }
    gfx::AddSlab(shell, outline, d, std::min(0.012f, d * 0.20f), slab);
    if (!o.smoke) {
        gfx::AddSeamRing(b.solid, outline, 0.0036f, 0.0007f, 0.0f, Part::Dark, 0, 0, 0.36f);
    }

    const gfx::Rect& l = o.label;
    const gfx::Vec2 lc = Centre(o, l);
    const float margin = 0.016f, label_top = 0.5f - l.y, label_bottom = 0.5f - (l.y + l.h);
    const float well_top = label_top + margin, well_bottom = label_bottom - margin;
    // Recessed label well matching the real DMG sticker surround.
    gfx::AddGroove(shell, RoundedOutline(l.w * a + 2 * margin, well_top - well_bottom, 0.022f, 0.022f, 0, 5),
                   o.photo ? 0.008f : 0.011f, gz, lc.x, (well_top + well_bottom) * 0.5f, relief, false, photo_w);
    // Recessed downward insertion triangle centered below the label well.
    const float ay = (well_bottom + (-0.5f)) * 0.5f;
    gfx::AddGroove(shell, {{0, ay - 0.028f}, {0.054f, ay + 0.022f}, {-0.054f, ay + 0.022f}},
                   o.photo ? 0.008f : 0.012f, gz, 0, 0, relief, false, photo_w);
    // Sunken oval Nintendo GAME BOY pill along the top.
    const float pill_top = 0.448f, pill_bot = 0.264f;
    const float pill_h = pill_top - pill_bot, pill_r = pill_h * 0.5f;
    gfx::AddGroove(shell, RoundedOutline(a * 0.78f, pill_h, pill_r, pill_r, 0, 10), o.photo ? 0.010f : 0.014f, gz,
                   -a * 0.015f, (pill_top + pill_bot) * 0.5f, relief, false, photo_w);
    // 5 crisp horizontal grip grooves flanking the pill on upper left & right edges.
    const int ridges = std::clamp(o.grip, 0, 8);
    const float rw = a * 0.105f;
    for (int i = 0; i < ridges; ++i) {
        const float y = 0.420f - static_cast<float>(i) * 0.029f;
        for (const float side : {-1.0f, 1.0f}) {
            gfx::AddGroove(shell, RoundedOutline(rw, 0.010f, 0.003f, 0.003f, 0, 2), 0.0045f, gz,
                           side * (a * 0.5f - rw * 0.5f - 0.006f), y, relief, false, photo_w);
        }
    }
    if (!o.photo) {
        AddSticker(b.solid, o, face);
    }
    if (o.smoke) {
        AddBoard(b.solid, o, false);
    }
    AddBottomConnector(b.solid, o);
    if (!o.has_back_photo) {
        AddBack(b.solid, o, true);
    }
}

void BuildCard(std::vector<gfx::MeshVertex>& out, const GameObject& o) {
    const float a = o.aspect, d = o.depth;
    SlabParts slab = All(Part::Shell);
    if (o.photo) {
        slab.front = Part::Photo;
        slab.bevel = Part::Photo;
        slab.back = Part::Back;
    }
    gfx::AddSlab(out, RoundedOutline(a, 1, o.radius, o.radius, o.notch), d, std::min(0.012f, d * 0.30f), slab);
    AddLabelWell(out, o, d * 0.5f, Part::Shell);
    if (!o.photo) {
        AddSticker(out, o, d * 0.5f);
    }
    gfx::AddGroove(out, RoundedOutline(a * 0.52f, 0.020f, 0.009f, 0.009f, 0, 3), 0.007f,
                   d * 0.5f + (o.photo ? 0.0009f : 0.0014f), 0, 0.5f - o.label.y * 0.5f,
                   o.photo ? Part::Photo : Part::Shell, true, o.photo ? a : 0.0f);
    if (!o.has_back_photo) {
        AddBack(out, o, false);
    }
}

void BuildPhoto(Built& b, const GameObject& o) {
    const float a = o.aspect, d = o.depth;
    SlabParts parts = All(Part::Shell);
    parts.front = Part::Photo;
    parts.bevel = Part::Photo;
    parts.back = Part::Back;
    const std::optional<std::vector<gfx::Vec2>> mould = MouldOutline(o);
    const std::vector<gfx::Vec2> outline =
        mould                 ? *mould
        : o.style == "pocket" ? PocketOutline(a)
                              : RoundedOutline(a, 1, o.radius, std::max(0.02f, o.radius), o.notch);
    gfx::AddSlab(b.solid, outline, d, std::min(0.012f, d * 0.2f), parts);
}

void BuildDisc(Built& b, float depth, bool hack, bool mini, bool dark, bool blue, bool dvd) {
    const float r_hole = mini ? 0.094f : 0.0625f;
    const float r_hub = mini ? 0.23f : 0.165f;
    const Part data_side = dark ? Part::DiscDataDark
                         : blue ? Part::DiscDataBlue
                         : dvd  ? Part::DiscDataDvd
                                : Part::DiscData;
    const float bevel = std::min(0.0032f, depth * 0.28f);
    // Main optical disc body with bevelled outer rim catching bright specular gleam.
    gfx::AddBeveledRing(b.solid, r_hub, 0.497f, depth, bevel, Part::DiscPrint, data_side, Part::Steel, 0.0f, 72);
    // Translucent bright polycarbonate outer edge collar.
    gfx::AddBeveledRing(b.clear, 0.493f, 0.500f, depth * 1.02f, bevel, Part::AcrylicEdge, Part::AcrylicEdge,
                        Part::AcrylicEdge, 0.0f, 72);
    // Clear polycarbonate inner clamping hub + physical raised stacking ring!
    gfx::AddBeveledRing(b.clear, r_hole, r_hub + 0.004f, depth * 1.06f, bevel * 0.8f, Part::DiscHub, Part::DiscHub,
                        Part::AcrylicEdge, 0.0f, 56);
    const float r_stack = r_hub * 0.84f;
    gfx::AddBeveledRing(b.clear, r_stack - 0.011f, r_stack + 0.011f, depth * 1.55f, 0.002f, Part::AcrylicEdge,
                        Part::AcrylicEdge, Part::AcrylicEdge, 0.0f, 48);
    if (hack) {
        GameObject spot;
        spot.aspect = 1;
        spot.label = {0.3f, 0.06f, 0.4f, 0.4f};
        AddHackSticker(b.solid, spot, depth * 0.5f - 0.007f);
    }
}

std::unique_ptr<gfx::Mesh3D> Upload(const std::vector<gfx::MeshVertex>& vertices) {
    if (vertices.empty()) {
        return nullptr;
    }
    auto mesh = std::make_unique<gfx::Mesh3D>();
    mesh->Set(vertices);
    return mesh;
}

struct Meshes {
    std::unique_ptr<gfx::Mesh3D> solid, clear;
    std::uint64_t used = 0;
};

constexpr std::size_t MESH_CACHE_SIZE = 160;
std::map<std::string, Meshes> g_meshes;
Meshes g_disc_meshes[32];
Meshes g_umd;
std::uint64_t g_frame = 0;

void TrimMeshes() {
    ++g_frame;
    while (g_meshes.size() > MESH_CACHE_SIZE) {
        const auto oldest = std::min_element(g_meshes.begin(), g_meshes.end(),
                                             [](const auto& a, const auto& b) { return a.second.used < b.second.used; });
        if (oldest->second.used + 1 >= g_frame) {
            break;
        }
        g_meshes.erase(oldest);
    }
}

DEN_REGISTER_FRAME(TrimMeshes);
DEN_REGISTER_TRIM([](bool aggressive) {
    if (!aggressive) {
        return;
    }
    g_meshes.clear();
    for (Meshes& m : g_disc_meshes) {
        m = {};
    }
    g_umd = {};
});
DEN_REGISTER_SHUTDOWN([] {
    g_meshes.clear();
    for (Meshes& m : g_disc_meshes) {
        m = {};
    }
    g_umd = {};
});

const Meshes& MeshesFor(const GameObject& o) {
    const std::string key = std::format(
        "{} {} {} {} {} {} {} {} {} {} {} {} {} {} {} {:.3f} {:.3f} {:.3f} {:.3f} {:.3f} {:.3f} {:.3f} {:.3f} {} {}",
        o.shape, o.style, o.label_edge, o.smoke, o.photo, o.has_back_photo, o.case_box, o.full_inlay, o.pal_jewel,
        o.interior_tray, o.clear_case, o.mini_disc, o.dark_disc, o.blue_disc, o.dvd_disc, o.aspect, o.depth, o.label.x,
        o.label.y, o.label.w, o.label.h, o.radius, o.notch, o.grip, o.hack);
    Meshes& meshes = g_meshes[key];
    meshes.used = g_frame;
    if (!meshes.solid) {
        Built b;
        if (o.shape == "carton") {
            BuildCarton(b.solid, o);
        } else if (o.shape == "disc") {
            BuildDisc(b, o.depth, o.hack, o.mini_disc, o.dark_disc, o.blue_disc, o.dvd_disc);
        } else if (BuildMould(b, o)) {
        } else if (o.shape == "cartridge" && o.style != "plain") {
            BuildPocket(b, o);
        } else if (o.photo) {
            BuildPhoto(b, o);
        } else if (o.shape == "cartridge") {
            BuildCartridge(b, o);
        } else if (o.shape == "card") {
            BuildCard(b.solid, o);
        } else if (o.shape == "jewel") {
            BuildJewel(b, o);
        } else {
            BuildCase(b, o);
        }
        if (o.hack && (o.shape == "cartridge" || o.shape == "card")) {
            AddHackSticker(b.solid, o, o.depth * 0.5f);
        }
        meshes.solid = Upload(b.solid);
        meshes.clear = Upload(b.clear);
    }
    return meshes;
}

} // namespace

GameObject Resolve(const ObjectLook& look) {
    const ShapeDefaults* shape = &SHAPES[2];
    for (const ShapeDefaults& s : SHAPES) {
        shape = look.shape == s.shape ? &s : shape;
    }
    GameObject o;
    o.shape = shape->shape;
    o.aspect = shape->aspect;
    o.depth = shape->depth;
    o.label = shape->label;
    o.grip = shape->grip;
    o.style = "plain";
    o.label_edge = "none";
    const std::optional<gfx::Color> mould_shell = ApplyMould(o, look.style);
    for (const StyleDefaults& s : STYLES) {
        if (o.shape == "cartridge" && look.style == s.style) {
            o.style = s.style;
            o.aspect = s.aspect;
            o.depth = s.depth;
            o.label = s.label;
            o.grip = s.grip;
            o.label_edge = s.label_edge;
        }
    }
    if (look.style == "pcstream") {
        // Modern dark-slate PC streaming tall keep-case (never a cartridge).
        o.shape = "case";
        o.style = "pcstream";
        o.aspect = 0.75f;
        o.depth = 0.075f;
        o.shell = gfx::Color{20, 26, 36, 255};
        o.label = {0, 0, 1, 1};
        o.grip = 0;
    }
    o.aspect = look.aspect > 0 ? look.aspect : o.aspect;
    o.depth = look.depth > 0 ? look.depth : o.depth;
    o.shell = look.has_shell ? look.shell : mould_shell.value_or(shape->shell);
    o.smoke = o.shell.a < 250 && (o.shape == "cartridge" || o.shape == "card" || o.shape == "case" || o.shape == "jewel");
    o.shell.a = o.smoke ? std::max<std::uint8_t>(o.shell.a, 60) : 255;
    o.label = look.label.w > 0 ? look.label : o.label;
    o.label_edge = look.label_edge.empty() ? o.label_edge : look.label_edge;
    o.radius = look.radius >= 0 ? look.radius : shape->radius;
    o.notch = look.notch >= 0 ? look.notch : shape->notch;
    o.grip = look.grip >= 0 ? look.grip : o.grip;
    o.disc = look.disc && (o.shape == "case" || o.shape == "jewel");
    o.umd = o.disc && look.umd;
    o.interior_tray = o.smoke && o.shape == "case";
    const bool cart = o.shape == "cartridge" || o.shape == "card";
    o.box = look.box && cart;
    o.box_aspect = look.box_aspect;
    return o;
}

GameObject GameObject::Carton(float cover_aspect) const {
    GameObject o;
    const float raw_aspect = cover_aspect > 0 ? cover_aspect : box_aspect;
    if (style == "nds" || style == "n3ds") {
        o.shape = "case";
        o.case_box = true;
        o.aspect = std::round(std::clamp(raw_aspect, 0.9f, 1.25f) * 100.0f) / 100.0f;
        o.depth = 0.095f;
        o.radius = 0.024f;
        o.shell = style == "n3ds" ? gfx::Color{240, 240, 244, 255} : gfx::Color{40, 42, 48, 255};
        return o;
    }
    if (style == "switch") {
        o.shape = "case";
        o.case_box = true;
        o.aspect = std::round(std::clamp(raw_aspect, 0.55f, 0.72f) * 100.0f) / 100.0f;
        o.depth = 0.068f;
        o.radius = 0.024f;
        o.interior_tray = true;
        // Switch 2 cards are red (translucent red case); Switch 1 cards are dark grey (clear crystal case).
        if (shell.r > 140 && shell.r > shell.g + 50) {
            o.shell = gfx::Color{205, 34, 46, 168};
            o.smoke = true;
        } else {
            o.shell = gfx::Color{228, 234, 244, 118};
            o.smoke = true;
            o.clear_case = true;
        }
        return o;
    }
    if (style == "megadrive" || style == "mastersystem" || style == "32x") {
        o.shape = "case";
        o.case_box = true;
        o.aspect = std::round(std::clamp(raw_aspect, 0.62f, 0.85f) * 100.0f) / 100.0f;
        o.depth = 0.145f;
        o.radius = 0.022f;
        o.shell = gfx::Color{24, 25, 30, 255};
        return o;
    }
    o.shape = "carton";
    o.aspect = std::round(std::clamp(raw_aspect, 0.4f, 2.0f) * 100.0f) / 100.0f;
    if (style == "nes" || style == "atari" || style == "atari5200" || style == "jaguar" ||
        style == "colecovision" || style == "intellivision" || style == "vectrex") {
        o.depth = 0.135f;
    } else if (style == "snes" || style == "sfc" || style == "n64" || style == "virtualboy" || style == "famicom") {
        o.depth = 0.23f;
    } else {
        o.depth = 0.18f;
    }
    o.shell = gfx::Color{236, 234, 228, 255};
    return o;
}

GameObject GameObject::WithPhoto(gfx::Color plastic, float photo_aspect) const {
    GameObject o = *this;
    o.photo = true;
    o.smoke = false;
    o.shell = plastic;
    o.shell.a = 255;
    o.aspect = std::clamp(photo_aspect, aspect * 0.8f, aspect * 1.25f);
    return o;
}

GameObject GameObject::WithCover(float cover_aspect) const {
    GameObject o = *this;
    if (shape == "jewel") {
        if (cover_aspect < 0.80f) {
            const float wanted = cover_aspect + 0.065f;
            o.aspect = std::round(std::clamp(wanted, 0.58f, 1.30f) * 100.0f) / 100.0f;
            o.depth = 0.09f;
            o.full_inlay = false;
            o.pal_jewel = false;
        } else {
            o.full_inlay = cover_aspect >= 1.06f;
            const float wanted = o.full_inlay ? cover_aspect + 0.03f : cover_aspect + 0.095f;
            o.aspect = std::round(std::clamp(wanted, 0.58f, 1.30f) * 100.0f) / 100.0f;
        }
        return o;
    }
    o.aspect = std::round(std::clamp(cover_aspect, aspect * 0.82f, aspect * 1.2f) * 100.0f) / 100.0f;
    return o;
}

gfx::Rect GameObject::CoverRect() const {
    if (label_edge.empty() || label_edge == "none") {
        return label;
    }
    const float side = label.w * 0.09f, top = label.h * 0.035f, bottom = label.h * 0.03f;
    return gfx::Rect{label.x + side, label.y + top, label.w - 2 * side, label.h - top - bottom};
}

const gfx::Mesh3D& GameObject::Mesh() const {
    return *MeshesFor(*this).solid;
}

const gfx::Mesh3D* GameObject::ClearMesh() const {
    return MeshesFor(*this).clear.get();
}

namespace {

const Meshes& DiscMeshes(const GameObject& o) {
    const std::size_t idx = (o.hack ? 1u : 0u) | (o.mini_disc ? 2u : 0u) | (o.dark_disc ? 4u : 0u) |
                            (o.blue_disc ? 8u : 0u) | (o.dvd_disc ? 16u : 0u);
    Meshes& meshes = g_disc_meshes[idx];
    if (!meshes.solid) {
        Built b;
        BuildDisc(b, 0.012f, o.hack, o.mini_disc, o.dark_disc, o.blue_disc, o.dvd_disc);
        meshes.solid = Upload(b.solid);
        meshes.clear = Upload(b.clear);
    }
    return meshes;
}

const Meshes& Umd() {
    if (!g_umd.solid) {
        std::vector<gfx::MeshVertex> solid, clear;
        BuildUmdShell(solid, clear);
        g_umd.solid = Upload(solid);
        g_umd.clear = Upload(clear);
    }
    return g_umd;
}

} // namespace

const gfx::Mesh3D* GameObject::DiscMesh() const {
    return disc ? DiscMeshes(*this).solid.get() : nullptr;
}

const gfx::Mesh3D* GameObject::DiscClearMesh() const {
    return disc ? DiscMeshes(*this).clear.get() : nullptr;
}

const gfx::Mesh3D* GameObject::UmdMesh() const {
    return umd ? Umd().solid.get() : nullptr;
}

const gfx::Mesh3D* GameObject::UmdClearMesh() const {
    return umd ? Umd().clear.get() : nullptr;
}

} // namespace den::app
