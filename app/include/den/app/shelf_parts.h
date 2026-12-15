// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// What the "shelf3d" layout draws a game with, shared by its row and the pages that show a
// game's object elsewhere (the second screen, boot screen): the renderer, regional and
// custom-shell shaping, where a cartridge and its box stand, and the materials (including
// label extraction from cartridge photos and procedural spines when spine art is missing).

#pragma once

#include <memory>
#include <optional>
#include <string_view>

#include "den/app/game_faces.h"
#include "den/app/game_objects.h"
#include "den/gfx/mesh3d.h"
#include "den/library/library.h"
#include "den/ui/node.h"

namespace den::app {

inline constexpr float CART_SHARE = 0.56f; // a cartridge before its box, in box heights

/// The 3D renderer, set up on first use; null when it cannot be (the layout is drawn flat).
gfx::Renderer3D* ShelfRenderer();

/// The front's width over its height of a game's objects together.
float Footprint(const GameObject& object, const GameObject* box);

/// Applies console-authentic regional hardware variants (PAL/SFC SNES, Famicom, PAL thick
/// PS1/Dreamcast/DS cases, PAL blue vs NTSC dark PS2 cases, CD vs DVD disc finishes).
void ApplyRegionVariant(GameObject& object, const library::Entry& game, bool for_box);

/// The console's look shaped by the game's region and its own pictures: custom cartridge
/// shell colour/metallic detection on the true 3D mould, or a case in its cover's aspect.
std::optional<GameObject> OwnObject(const GameObject& look, const LoadedFaces& faces,
                                    const library::Entry* game = nullptr);

/// One object of a game relative to its anchor (the middle of its bottom): across, forward
/// and its height, for a game `height` high.
struct ShelfPiece {
    float dx = 0, dz = 0, height = 0;
};
ShelfPiece CartPieceOf(float height, const GameObject& object, const GameObject* box);
ShelfPiece BoxPieceOf(float height, const GameObject& object);

/// What the game's object (or, with `box`, its box/case) is drawn with. `beside_box`:
/// the cartridge stands before a box, which carries the back and spine.
gfx::Material ShelfMaterial(ui::Context& ctx, const library::Entry& game, const GameObject& object,
                            const LoadedFaces* faces, bool box, bool beside_box,
                            gfx::Color console_color = gfx::Color{120, 150, 210, 255},
                            std::string_view console_label = {});

/// What a game's disc is drawn with (a hack's: the original game's), and a UMD's shell.
gfx::Material DiscMaterial(ui::Context& ctx, const library::Entry& game, const GameObject& object,
                           const LoadedFaces* faces,
                           gfx::Color console_color = gfx::Color{120, 150, 210, 255});

/// Generates and caches a crisp procedural printed spine texture (128x512, console accent
/// header + rotated FreeType game title + subtle edge lines) when no spine scan is available.
gfx::Texture ProceduralSpine(ui::Context& ctx, const library::Entry& game, const GameObject& object,
                             const LoadedFaces* faces, gfx::Color console_color,
                             std::string_view console_label);

/// The front of a cartridge or card that has no photograph (`object.drawn_face`), drawn once
/// per mould and plastic: the plastic, the label's paper or foil and the console's moulded
/// lettering, so it goes on the mould and through the shader as a photographed front does.
gfx::Texture DrawnCartFace(ui::Context& ctx, const GameObject& object);

/// Shelf's object of a game, standing still, slightly turned, in its rect: for a page that
/// shows the game when Shelf is the Home interface.
std::unique_ptr<ui::Node> MakeShelfPreview(const library::Entry& game, float width, float height);

} // namespace den::app
