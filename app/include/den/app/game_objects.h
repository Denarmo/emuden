// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// The objects games are shown as in the "shelf3d" layout: moulded cartridges and cards with
// real 3D recessed labels, parting seams and bottom connector slots; sculpted keep cases with
// clear sleeves; acrylic-edged jewel cases; folded tuck-flap cardboard boxes; and bevelled
// optical discs / frosted UMDs. Built as meshes one unit high, cached per proportions.

#pragma once

#include <algorithm>
#include <memory>
#include <string>

#include "den/gfx/mesh3d.h"
#include "interface_spec.h"

namespace den::app {

/// An ObjectLook with every default filled in.
struct GameObject {
    std::string shape;
    std::string style;      // a cartridge's mould: "plain", "pocket", "snes", "sfc", "n64", ...
    std::string label_edge; // "none", "paper" or "foil": the sticker's border round the cover
    bool smoke = false;          // see-through tinted shell (its colour's alpha), PCB/tray inside
    bool photo = false;          // real cartridge front photograph projected onto the 3D mould
    bool drawn_face = false;     // `photo` without a photograph: its front drawn (no cart scan found)
    bool has_back_photo = false; // real cartridge back photograph present (skip sculpted rear panel)
    bool metallic_shell = false; // metallic gold/anodized plastic shell (Zelda gold carts)
    bool glossy_shell = false;   // glossy translucent polycarbonate finish on photo-mapped shells
    float aspect = 0.7f, depth = 0.07f;
    gfx::Color shell;
    gfx::Rect label; // the sticker on the front, 0..1
    float radius = 0, notch = 0;
    int grip = 0;
    bool disc = false;
    bool umd = false;           // the disc is a UMD
    bool mini_disc = false;     // 80 mm mini-DVD (GameCube)
    bool dark_disc = false;     // black polycarbonate data side (PS1)
    bool blue_disc = false;     // cobalt-blue polycarbonate data side (PS2 CD-ROM)
    bool dvd_disc = false;      // champagne-silver DVD data side (PS2 DVD / GC / Wii)
    bool hack = false;          // a ROM hack's: a "HACK" sticker on the cartridge or disc
    bool box = false;           // a box stands behind the cartridge or card
    bool case_box = false;      // that box is a plastic keep/clamshell case, not cardboard
    bool full_inlay = false;    // jewel case cover scan includes the left spine strip
    bool pal_jewel = false;     // thick double-height PAL jewel case (PS1 / Dreamcast Europe)
    bool interior_tray = false; // translucent keep case shows molded disc/card cradle inside
    bool clear_case = false;    // crystal-clear polycarbonate keep case (Switch 1, PAL DS)
    float box_aspect = 0.9f;

    /// The opaque parts, one unit high, centred on the origin, front towards +z.
    const gfx::Mesh3D& Mesh() const;
    /// The clear/translucent plastic (jewel lid, clear/smoke shell, vinyl sleeve), drawn after
    /// the opaque parts; null for none.
    const gfx::Mesh3D* ClearMesh() const;
    /// The disc that slides out of a case, one unit across; null when the object has none.
    const gfx::Mesh3D* DiscMesh() const;
    /// The clear polycarbonate clamping hub and rim of that disc, drawn in the transparent pass.
    const gfx::Mesh3D* DiscClearMesh() const;
    /// A UMD's shell round that disc (which turns inside it) and its frosted/clear caddy; null
    /// for other discs.
    const gfx::Mesh3D* UmdMesh() const;
    const gfx::Mesh3D* UmdClearMesh() const;
    /// The same cartridge or card with a photograph of the real one as its front.
    GameObject WithPhoto(gfx::Color plastic, float photo_aspect) const;
    /// A case or jewel case in the proportions of its own cover.
    GameObject WithCover(float cover_aspect) const;
    /// The box of a cartridge or card: its cover on the front, `cover_aspect`
    /// (0: the look's own) its proportions.
    GameObject Carton(float cover_aspect) const;
    /// The part of the front the cover is printed on: the sticker inside its border.
    gfx::Rect CoverRect() const;
    /// The cover's width over its height, for cropping the cover onto it.
    float LabelAspect() const {
        const gfx::Rect c = CoverRect();
        return c.w * aspect / std::max(0.01f, c.h);
    }
};

GameObject Resolve(const ObjectLook& look);

} // namespace den::app
