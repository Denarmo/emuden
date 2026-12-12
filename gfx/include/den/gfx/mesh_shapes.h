// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Builders for the solids game objects are made of: moulded slabs with rounded, bevelled
// edges (smooth normals, so the edges catch the light), real 3D recessed frames, extruded
// ribs, shell parting seams, domed headers, bevelled disc rings and plain boxes. Meshes are
// y-up, front towards +z, with per-vertex ambient occlusion baked into creases and cavities.

#pragma once

#include <vector>

#include "den/gfx/mesh3d.h"

namespace den::gfx {

struct Vec2 {
    float x = 0, y = 0;
};

/// A rectangle `w` x `h` centred on the origin, counter-clockwise, with its top corners
/// rounded by `r_top` and its bottom ones by `r_bottom`. `notch` cuts the top-right corner
/// off at 45 degrees instead (both legs that long).
std::vector<Vec2> RoundedOutline(float w, float h, float r_top, float r_bottom, float notch = 0,
                                 int corner_segments = 6);

/// A rectangle `w` x `h` whose top corners step down by `drop` for `shoulder` from each side:
/// the outline of a handheld's cartridge. `r_top` rounds the top corners (of both steps),
/// `r_bottom` the bottom ones, `chamfer` cuts the steps' inner corners.
std::vector<Vec2> ShoulderedOutline(float w, float h, float shoulder, float drop, float r_top, float r_bottom,
                                    float chamfer, int corner_segments = 5);

struct SlabParts {
    Part front = Part::Shell;
    Part back = Part::Shell;
    Part side = Part::Shell;       // the walls
    Part spine = Part::Shell;      // the wall facing -x (a case's spine)
    Part bevel = Part::Shell;      // the rounded edges between the faces and the walls
    Part top_bottom = Part::Shell; // if != Part::Shell, overrides side on top/bottom walls (|ny| > 0.7)
    float ao_front = 1.0f;
    float ao_back = 1.0f;
    float ao_wall = 1.0f;
};

/// A solid of the convex/star-convex `outline`, `depth` thick around z = `cz`, its edges
/// rounded by `bevel`. The front face's uv spans the outline's bounding box; the spine's
/// runs from back to front (u) and top to bottom (v).
void AddSlab(std::vector<MeshVertex>& out, const std::vector<Vec2>& outline, float depth, float bevel,
             const SlabParts& parts, float cz = 0, float cx = 0, float cy = 0, int bevel_steps = 4);

/// A flat ring from `r_in` to `r_out`, `depth` thick around z = `cz`: `top` faces +z, `back`
/// faces -z, the rims are Shell (or transparent part when `top` is clear/hub/smoke).
void AddRing(std::vector<MeshVertex>& out, float r_in, float r_out, float depth, Part top, Part back,
             float cz = 0, int segments = 72);

/// A disc ring whose outer and inner edges are smoothly bevelled by `bevel` so spinning discs
/// catch crisp specular highlights along their edge.
void AddBeveledRing(std::vector<MeshVertex>& out, float r_in, float r_out, float depth, float bevel, Part top,
                    Part back, Part rim_part, float cz = 0, int segments = 72);

/// Moulded relief on a flat face at height `z`: a band `width` wide inside the outline whose
/// normals slope like the walls of a pocket sunk into the face (or of a ridge standing out
/// of it when `raised`), with subtle crease AO.
void AddGroove(std::vector<MeshVertex>& out, const std::vector<Vec2>& outline, float width, float z, float cx = 0,
               float cy = 0, Part part = Part::Shell, bool raised = false, float photo_width = 0);

/// A real 3D raised rib, bar, grip ridge, button or boss protruding from `z_base` by `height`
/// (+z when height > 0, -z when height < 0), with bevelled edges and darkened crease AO where
/// it meets the parent face. When `photo_width > 0`, projects orthographic front photo UVs.
void AddExtrudedRib(std::vector<MeshVertex>& out, const std::vector<Vec2>& outline, float height, float bevel,
                    Part part, float z_base, float cx = 0, float cy = 0, float base_ao = 0.66f,
                    float photo_width = 0.0f);

/// A real 3D recessed pocket frame/bezel on a face at `z_base`: a subtle crisp rim lip and
/// inward-sloping pocket walls dropping into an AO-darkened recessed floor.
void AddRecessPocket(std::vector<MeshVertex>& out, const std::vector<Vec2>& outline, float rim_h, float wall_w,
                     Part wall_part, Part floor_part, float z_base, float cx = 0, float cy = 0,
                     float floor_ao = 0.56f, bool facing_back = false);

/// A true 3D hollow frame between matching-count `outer` and `inner` outlines (e.g. a jewel
/// case acrylic perimeter frame, a recessed label surround or a UMD viewing bezel), `depth`
/// thick around `cz`, with cavity AO along the inner recessed walls.
void AddWindowFrame(std::vector<MeshVertex>& out, const std::vector<Vec2>& outer, const std::vector<Vec2>& inner,
                    float depth, float bevel, Part outer_part, Part inner_part, float cz = 0, float cx = 0,
                    float cy = 0, float inner_ao = 0.54f);

/// A crisp recessed parting seam band wrapped around the perimeter wall of `outline` at
/// `z_center`, visually separating front and back moulded shells.
void AddSeamRing(std::vector<MeshVertex>& out, const std::vector<Vec2>& outline, float half_width, float outset,
                 float z_center, Part part, float cx = 0, float cy = 0, float seam_ao = 0.36f);

/// A smooth convex dome/pillow standing out of `z_base` by `dome_h` (+z or -z), for rounded
/// headers and contoured shells (GBC top oval, PAL/SFC rounded cartridge top). When
/// `photo_width > 0`, projects orthographic front photo UVs across the dome.
void AddDomedCap(std::vector<MeshVertex>& out, const std::vector<Vec2>& outline, float dome_h, Part part,
                 float z_base, float cx = 0, float cy = 0, float base_ao = 0.78f, int rings = 5,
                 float photo_width = 0.0f);

/// A box centred on (cx, cy, cz) with sharp edges; every face is `part`, shaded with `ao`.
void AddBox(std::vector<MeshVertex>& out, float w, float h, float d, Part part, float cx = 0, float cy = 0,
            float cz = 0, float ao = 1.0f);

} // namespace den::gfx
