// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// What the builders of game objects share (game_objects.cpp, game_moulds.cpp, game_cases.cpp).

#pragma once

#include <optional>
#include <string>
#include <vector>

#include "den/app/game_objects.h"
#include "den/gfx/mesh_shapes.h"

namespace den::app {

struct Built {
    std::vector<gfx::MeshVertex> solid, clear;
    // The shell's surfaces: see-through ones go to the transparent pass.
    std::vector<gfx::MeshVertex>& Shell(const GameObject& o) {
        return o.smoke ? clear : solid;
    }
};

gfx::SlabParts All(gfx::Part part);
gfx::Part ShellPart(const GameObject& o);
/// The middle of a 0..1 rectangle of the front, in mesh units.
gfx::Vec2 Centre(const GameObject& o, const gfx::Rect& r);
/// The label on the face at `z`, the cover inside its paper or foil border.
void AddSticker(std::vector<gfx::MeshVertex>& out, const GameObject& o, float z);
/// A sleek recessed label well groove around `o.label` on the face at `z` (photo-mapped when `o.photo`).
void AddLabelWell(std::vector<gfx::MeshVertex>& out, const GameObject& o, float z, gfx::Part part);
/// The detailed board inside a see-through shell: copper PCB, ICs with gull-wing pins, SMDs, battery.
void AddBoard(std::vector<gfx::MeshVertex>& out, const GameObject& o, bool wide);
/// Open recessed bottom connector cavity with green PCB card edge and gleaming gold fingers.
void AddBottomConnector(std::vector<gfx::MeshVertex>& out, const GameObject& o);
/// Authentic cartridge/card back: recessed screw wells with metal screws, recessed caution
/// label panel, and (on cards) pin-divider ribs over gold contact pads.
void AddBack(std::vector<gfx::MeshVertex>& out, const GameObject& o, bool screw, int screw_count = 1);
/// A ROM hack's "HACK" sticker over the label's top right corner, on the face at `z`.
void AddHackSticker(std::vector<gfx::MeshVertex>& out, const GameObject& o, float z);
/// Marks the vertices from `from` on as Part::Paint in `color`.
void PaintFrom(std::vector<gfx::MeshVertex>& out, std::size_t from, gfx::Color color);

/// A console's own mould (game_moulds.cpp): gives `o` the shape, proportions and label of
/// the mould named `style` and returns its plastic; nothing when there is no such mould.
std::optional<gfx::Color> ApplyMould(GameObject& o, const std::string& style);
/// The outline of the mould `o` is in; nothing when it is in none.
std::optional<std::vector<gfx::Vec2>> MouldOutline(const GameObject& o);
/// Builds `o` in its mould; false when it is in none.
bool BuildMould(Built& b, const GameObject& o);
/// A UMD: the frosted translucent caddy around a disc one unit across, with rear read shutter.
void BuildUmdShell(std::vector<gfx::MeshVertex>& solid, std::vector<gfx::MeshVertex>& clear);

/// Boxes and cases (game_cases.cpp): folded tuck-flap cardboard boxes, sculpted two-half keep
/// cases (including translucent interior trays), and acrylic-edged CD jewel cases.
void BuildCarton(std::vector<gfx::MeshVertex>& out, const GameObject& o);
void BuildCase(Built& b, const GameObject& o);
void BuildJewel(Built& b, const GameObject& o);

/// A saddle-stitched printed game instruction manual booklet with cover, back, spine staples,
/// and stacked matte paper page edges (y-up, height 1.0, front at +z).
void BuildManualBooklet(std::vector<gfx::MeshVertex>& out, float aspect, float depth = 0.036f);

} // namespace den::app
