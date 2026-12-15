// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Console-authentic 3D boxes and cases:
// - Folded satin cardboard boxes with top/bottom tuck-flap lips and thumb-pull notches
// - Two-half sculpted plastic keep cases (opening seam, thumb cutout, spine hinge creases,
//   heat-sealed clear vinyl sleeve, translucent Switch/PSP/PAL-DS interior trays)
// - CD jewel cases (refractive acrylic perimeter rim walls, 4 molded booklet retainer tabs,
//   extruded vertical spine ribs, clear hinge barrels, PAL thick double-height cases)

#include <algorithm>
#include <cmath>

#include "object_build.h"

namespace den::app {

using gfx::Part;
using gfx::RoundedOutline;
using gfx::SlabParts;

namespace {

// Molded interior tray visible through translucent keep cases (PSP UMD cradle, Switch/DS card bay).
void AddCaseInterior(Built& b, const GameObject& o) {
    const float a = o.aspect, d = o.depth;
    const Part tray = o.clear_case ? Part::Frosted : Part::Dark;
    if (o.umd) {
        // PSP UMD recessed circular snap cradle + lower finger notch inside the clear case.
        gfx::AddRing(b.clear, 0.25f, 0.30f, d * 0.22f, Part::Frosted, Part::Frosted, -d * 0.08f, 36);
        gfx::AddRing(b.solid, 0.0f, 0.055f, d * 0.26f, Part::Dark, Part::Dark, -d * 0.06f, 20);
        // Left manual clip tabs.
        for (const float sy : {-0.24f, 0.24f}) {
            gfx::AddBox(b.clear, 0.045f, 0.025f, d * 0.24f, Part::Frosted, -a * 0.26f, sy, d * 0.05f, 0.85f);
        }
        return;
    }
    // Switch / Switch 2 / PAL DS inner game-card snap cradle + manual clip nubs.
    const float bay_w = std::min(a * 0.36f, 0.24f);
    const float bay_h = bay_w * 1.32f;
    auto outer = RoundedOutline(bay_w, bay_h, 0.015f, 0.015f, 0, 4);
    auto inner = RoundedOutline(bay_w - 0.032f, bay_h - 0.032f, 0.010f, 0.010f, 0, 4);
    auto& dst = (tray == Part::Frosted) ? b.clear : b.solid;
    gfx::AddWindowFrame(dst, outer, inner, d * 0.28f, 0.004f, tray, tray, -d * 0.05f, a * 0.08f, -0.02f, 0.65f);
    for (const float sy : {-0.26f, 0.26f}) {
        gfx::AddBox(dst, 0.04f, 0.022f, d * 0.22f, tray, -a * 0.22f, sy, d * 0.06f, 0.80f);
    }
}

} // namespace

void BuildCarton(std::vector<gfx::MeshVertex>& out, const GameObject& o) {
    const float a = o.aspect, d = o.depth;
    const float r = o.radius > 0 ? o.radius : 0.005f;
    SlabParts parts = All(Part::Cardboard);
    parts.front = Part::Print;
    parts.back = Part::CartonBack;
    parts.spine = Part::CartonSpine;
    parts.side = Part::CartonSpine;
    parts.top_bottom = Part::Cardboard;
    parts.bevel = Part::Cardboard;
    const float bevel = std::min(0.0045f + r * 0.18f, d * 0.22f);
    gfx::AddSlab(out, RoundedOutline(a, 1.0f, r, r), d, bevel, parts, 0, 0, 0, r > 0.01f ? 4 : 3);

    // Folded top and bottom tuck-flap lids: subtle raised cardboard thickness step + crease shadow
    // along the tucked seam + semicircular thumb-pull cutout on the top tuck lip.
    const float flap_w = std::max(0.08f, a - 0.022f);
    const float flap_d = std::max(0.02f, d * 0.84f);
    const float flap_h = 0.0042f;
    for (const float sy : {1.0f, -1.0f}) {
        const float y_edge = sy * 0.5f;
        // Tuck lip sitting flush along the top/bottom flap.
        gfx::AddBox(out, flap_w, flap_h, flap_d, Part::Cardboard, 0, y_edge + sy * (flap_h * 0.42f), 0, 0.96f);
        // Dark folded seam crease where the tuck tab slips inside the front/back edge.
        gfx::AddBox(out, flap_w * 0.98f, 0.0032f, 0.0045f, Part::Dark, 0, y_edge + sy * 0.001f, d * 0.40f, 0.44f);
        gfx::AddBox(out, flap_w * 0.98f, 0.0028f, 0.004f, Part::Dark, 0, y_edge + sy * 0.001f, -d * 0.40f, 0.48f);
        // Subtle tuck-tab thumb cutout notch on the top flap's back opening edge.
        if (sy > 0) {
            gfx::AddBox(out, std::min(0.09f, flap_w * 0.16f), 0.0048f, 0.012f, Part::Dark, 0, y_edge + 0.0022f,
                        -d * 0.36f, 0.38f);
        }
    }
    // Crisp fold-crease lines along the spine front/back vertical corners.
    gfx::AddBox(out, 0.0022f, 0.985f, 0.0022f, Part::Dark, -a * 0.5f + 0.004f, 0, d * 0.5f - 0.002f, 0.60f);
    gfx::AddBox(out, 0.0022f, 0.985f, 0.0022f, Part::Dark, -a * 0.5f + 0.004f, 0, -d * 0.5f + 0.002f, 0.60f);
}

void BuildCase(Built& b, const GameObject& o) {
    const float a = o.aspect, d = o.depth;
    const float r = o.radius > 0 ? o.radius : 0.024f;
    const float bevel = std::min(0.011f, d * 0.24f);
    const float half_gap = 0.0045f; // crisp recessed opening seam between front and back halves
    const float half_d = std::max(0.012f, (d - half_gap) * 0.5f);
    const auto shell_outline = RoundedOutline(a, 1.0f, r, r, 0, 6);

    if (o.smoke || o.clear_case) {
        const Part p = o.clear_case ? Part::Clear : Part::Smoke;
        const Part edge = o.clear_case ? Part::AcrylicEdge : Part::Smoke;
        SlabParts sp = All(p);
        sp.side = edge;
        sp.top_bottom = edge;
        gfx::AddSlab(b.clear, shell_outline, half_d, bevel * 0.72f, sp, +(half_d + half_gap) * 0.5f, 0, 0, 3);
        gfx::AddSlab(b.clear, shell_outline, half_d, bevel * 0.72f, sp, -(half_d + half_gap) * 0.5f, 0, 0, 3);
        // Subtle connecting spine bridge along the left edge so the two halves hinge cleanly.
        gfx::AddBox(b.clear, 0.016f, 0.97f, d * 0.86f, edge, -a * 0.5f + 0.009f, 0, 0, 0.85f);
        if (o.interior_tray) {
            AddCaseInterior(b, o);
        }
    } else {
        // Two-half sculpted keep-case shell (front half + back half with real opening groove).
        gfx::AddSlab(b.solid, shell_outline, half_d, bevel * 0.72f, All(Part::Shell), +(half_d + half_gap) * 0.5f, 0, 0,
                     3);
        gfx::AddSlab(b.solid, shell_outline, half_d, bevel * 0.72f, All(Part::Shell), -(half_d + half_gap) * 0.5f, 0, 0,
                     3);
        // Inner dark core recessed slightly behind the seam gap so the channel reads cleanly.
        gfx::AddSlab(b.solid, RoundedOutline(a - 0.012f, 0.988f, r * 0.8f, r * 0.8f, 0, 5), d * 0.65f, 0.002f,
                     SlabParts{Part::Dark, Part::Dark, Part::Dark, Part::Shell, Part::Dark, Part::Dark, 0.42f, 0.42f,
                               0.40f},
                     0, 0, 0, 1);
        // Sculpted recessed thumb-catch opening cutout along the right wall midpoint.
        gfx::AddBox(b.solid, 0.009f, 0.135f, d * 0.56f, Part::Dark, a * 0.5f - 0.003f, 0, 0, 0.34f);
        // Subtle twin raised grip lips bracketing the thumb catch.
        for (const float sz : {-1.0f, 1.0f}) {
            gfx::AddBox(b.solid, 0.004f, 0.12f, 0.007f, Part::Shell, a * 0.5f + 0.0005f, 0, sz * (d * 0.32f), 0.92f);
        }
    }

    // Printed paper insert wrapped across front, spine and back, leaving realistic plastic rims.
    const float rim_y = 0.019f, rim_right = 0.023f;
    const float sw = std::max(0.1f, a - rim_right + 0.0015f);
    const float sh = 1.0f - 2.0f * rim_y;
    const float sx = -rim_right * 0.5f - 0.00075f;
    SlabParts sleeve = All(Part::Shell);
    sleeve.front = Part::Gloss;
    sleeve.back = Part::Back;
    sleeve.spine = Part::Spine;
    sleeve.side = Part::Paper;
    sleeve.top_bottom = Part::Paper;
    gfx::AddSlab(b.solid, RoundedOutline(sw, sh, r * 0.42f, r * 0.42f, 0, 4), d + 0.0035f, std::min(0.006f, d * 0.12f),
                 sleeve, 0, sx, 0, 3);

    // Double-creased Amaray spine hinge grooves (front and back vertical fold channels).
    const float crease_x = -a * 0.5f + 0.026f;
    gfx::AddBox(b.solid, 0.0045f, sh * 0.992f, 0.0022f, Part::Dark, crease_x, 0, d * 0.5f + 0.0020f, 0.45f);
    gfx::AddBox(b.solid, 0.0045f, sh * 0.992f, 0.0022f, Part::Dark, crease_x, 0, -(d * 0.5f + 0.0020f), 0.45f);
    // Heat-sealed clear vinyl sleeve top & bottom weld lips catching softbox specular.
    for (const float sy : {-1.0f, 1.0f}) {
        gfx::AddBox(b.clear, sw * 0.985f, 0.005f, d + 0.007f, Part::AcrylicEdge, sx, sy * (sh * 0.5f + 0.002f), 0,
                    0.95f);
    }
    // Outer crystal-clear protective vinyl pocket over the insert.
    gfx::AddSlab(b.clear, RoundedOutline(sw + 0.0015f, sh + 0.0015f, r * 0.42f, r * 0.42f, 0, 4), d + 0.006f,
                 std::min(0.006f, d * 0.12f), All(Part::Clear), 0, sx, 0, 2);
    if (o.style == "pcstream") {
        // Sleek cyan top accent rail distinguishing PC streaming cases on the shelf.
        const std::size_t from = b.solid.size();
        gfx::AddBox(b.solid, a * 0.88f, 0.006f, d * 0.84f, Part::Paint, 0, 0.5f - rim_y * 0.45f, 0, 0.96f);
        PaintFrom(b.solid, from, gfx::Color{38, 174, 214, 255});
    }
}

void BuildJewel(Built& b, const GameObject& o) {
    const float a = o.aspect, d = o.depth;
    const float r = o.radius > 0 ? o.radius : 0.011f;
    const float hinge = o.full_inlay ? a * 0.028f : a * 0.095f;
    const Part acrylic = o.smoke ? Part::Smoke : Part::Clear;
    const Part rim_acrylic = o.smoke ? Part::Smoke : Part::AcrylicEdge;

    // 1. Rear tray & back inlay.
    SlabParts tray = All(Part::Dark);
    tray.back = Part::Back;
    tray.spine = Part::Spine;
    tray.ao_wall = 0.72f;
    gfx::AddSlab(b.solid, RoundedOutline(a * 0.988f, 0.988f, r, r, 0, 4), d * 0.56f, 0.004f, tray, -d * 0.21f, 0, 0,
                 2);

    // 2. Left ribbed spine strip under the clear lid (real 3D extruded ribs!).
    SlabParts spine = All(o.pal_jewel && !o.smoke ? Part::Dark : Part::Dark);
    spine.spine = Part::Spine;
    const float spine_z = -d * 0.18f;
    gfx::AddSlab(b.solid, RoundedOutline(hinge, 0.988f, r, r, 0, 4), d * 0.60f, 0.004f, spine, spine_z,
                 -a * 0.5f + hinge * 0.5f, 0, 2);
    if (!o.full_inlay && hinge > 0.04f) {
        constexpr int RIBS = 6;
        const float pitch = (hinge - 0.018f) / RIBS;
        const float rib_z = spine_z + d * 0.30f;
        for (int i = 0; i < RIBS; ++i) {
            const float rx = -a * 0.5f + 0.010f + pitch * (i + 0.5f);
            gfx::AddExtrudedRib(b.solid, RoundedOutline(pitch * 0.44f, 0.93f, 0.002f, 0.002f, 0, 2), 0.0055f, 0.0018f,
                                Part::Dark, rib_z, rx, 0, 0.48f);
        }
    }

    // 3. Printed front cover booklet sitting cleanly inside the acrylic tray cavity.
    SlabParts inlay = All(Part::Paper);
    inlay.front = Part::Label;
    const float book_w = a - hinge - 0.026f;
    const float book_h = 0.946f;
    const float book_x = hinge * 0.5f + 0.003f;
    gfx::AddSlab(b.solid, RoundedOutline(book_w, book_h, 0, 0, 0, 1), 0.006f, 0, inlay, d * 0.09f, book_x, 0, 0);

    // 4. Outer clear acrylic base wall + front acrylic lid catching bright internal edge reflections!
    // Front clear acrylic pane.
    SlabParts lid_parts = All(acrylic);
    lid_parts.side = rim_acrylic;
    lid_parts.top_bottom = rim_acrylic;
    lid_parts.bevel = rim_acrylic;
    gfx::AddSlab(b.clear, RoundedOutline(a, 1.0f, r, r, 0, 5), d * 0.42f, 0.0055f, lid_parts, d * 0.29f, 0, 0, 3);

    // Bright refractive outer perimeter acrylic frame along top, bottom, and right lid lips.
    const float frame_t = 0.015f;
    auto lid_outer = RoundedOutline(a, 1.0f, r, r, 0, 5);
    auto lid_inner = RoundedOutline(std::max(0.1f, a - frame_t * 2.0f), 1.0f - frame_t * 2.0f, r * 0.5f, r * 0.5f, 0, 5);
    gfx::AddWindowFrame(b.clear, lid_outer, lid_inner, d * 0.44f, 0.003f, rim_acrylic, rim_acrylic, d * 0.29f, 0, 0,
                        0.72f);

    // Rear clear acrylic outer shell perimeter (very prominent on thick PAL PS1 / Dreamcast cases!).
    const float rear_d = o.pal_jewel ? d * 0.58f : d * 0.42f;
    gfx::AddWindowFrame(b.clear, lid_outer, lid_inner, rear_d, 0.003f, rim_acrylic, rim_acrylic, -d * 0.21f, 0, 0,
                        0.70f);
    if (o.pal_jewel) {
        // Thick PAL jewel cases have a distinctive double-case mid-body center seam rail.
        gfx::AddSeamRing(b.solid, RoundedOutline(a * 0.996f, 0.996f, r, r, 0, 4), 0.0032f, 0.001f, 0.0f, Part::Dark, 0,
                         0, 0.35f);
    }

    // 5. Four iconic molded clear booklet retainer tabs gripping the booklet edges inside the lid.
    const float tab_z = d * 0.12f;
    const float tab_x0 = book_x - book_w * 0.28f;
    const float tab_x1 = book_x + book_w * 0.28f;
    for (const float tx : {tab_x0, tab_x1}) {
        for (const float sy : {-1.0f, 1.0f}) {
            gfx::AddExtrudedRib(b.clear, RoundedOutline(0.055f, 0.014f, 0.005f, 0.005f, 0, 3), 0.010f, 0.003f,
                                rim_acrylic, tab_z, tx, sy * (book_h * 0.5f - 0.004f), 0.72f);
        }
    }

    // 6. Sculpted left hinge barrels and latch pins.
    for (const float side : {-1.0f, 1.0f}) {
        gfx::AddSlab(b.clear, RoundedOutline(0.014f, 0.056f, 0.005f, 0.005f, 0, 3), d * 0.88f, 0.003f,
                     All(rim_acrylic), 0, -a * 0.5f - 0.004f, side * 0.37f, 2);
    }
}

void BuildManualBooklet(std::vector<gfx::MeshVertex>& out, float aspect, float depth) {
    const float a = std::clamp(aspect, 0.48f, 1.35f);
    const float d = std::clamp(depth, 0.018f, 0.075f);
    const float r = 0.008f;

    // Main booklet block: printed satin front cover, back cover, folded spine, and matte paper edges.
    SlabParts parts;
    parts.front = Part::Print;
    parts.back = Part::CartonBack;
    parts.spine = Part::CartonSpine;
    parts.side = Part::Paper;
    parts.top_bottom = Part::Paper;
    parts.bevel = Part::Paper;
    parts.ao_front = 1.0f;
    parts.ao_back = 0.96f;
    parts.ao_wall = 0.88f;
    gfx::AddSlab(out, RoundedOutline(a, 1.0f, r, r, 0, 4), d, 0.0045f, parts, 0, 0, 0, 3);

    // Subtle folded spine crease along the front cover hinge.
    const float crease_x = -a * 0.5f + 0.022f;
    gfx::AddBox(out, 0.005f, 0.985f, 0.002f, Part::Dark, crease_x, 0.0f, d * 0.5f + 0.0005f, 0.58f);

    // Two gleaming brushed-steel saddle-stitch spine staples along the left (-x) fold.
    for (const float sy : {-0.24f, 0.24f}) {
        gfx::AddBox(out, 0.0045f, 0.068f, 0.006f, Part::Steel, -a * 0.5f - 0.0015f, sy, 0.0f, 0.92f);
    }
}

} // namespace den::app
