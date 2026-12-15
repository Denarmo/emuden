// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Cleaning the pictures of a game's faces before they go on a 3D object, reading plastic
// colour and label rectangles out of cartridge photographs, classifying distinct custom
// cartridge shells, and detecting ROM region tags for regional shell/case variants.

#pragma once

#include <string_view>

#include "den/gfx/images.h"
#include "den/gfx/text.h"
#include "den/gfx/types.h"

namespace den::app {

enum class FaceKind {
    Cover,   // a box's front: margins cropped
    Back,    // a box's back: margins cropped
    Spine,   // margins cropped, turned upright when it lies on its side
    Cart,    // a photographed cartridge: the ground made clear, cropped to the cartridge
    Disc,    // a disc: the ground made clear (including spindle hole), cropped and squared
    UmdDisc, // a PSP UMD: extracts the circular 60 mm disc from a caddy photo when present
};

/// Cleans `image` in place for a face of that kind. False when nothing usable is left.
bool CleanFace(gfx::ImageData& image, FaceKind kind);

/// What a cleaned photograph of a cartridge tells: the plastic's colour along its edge, its
/// width over its height, and the label, 0..1 of the picture (empty when it cannot be told),
/// plus whether the picture appears to be a bare label scan rather than a full cartridge photo.
struct CartReading {
    gfx::Color plastic;
    float aspect = 0;
    gfx::Rect label{0, 0, 0, 0};
    bool label_only = false;
};
CartReading ReadCart(const gfx::ImageData& image);

/// Whether a cartridge photograph's sampled border plastic represents a distinct custom shell
/// (e.g. Pokémon Red/Blue/Yellow, Zelda metallic gold, black cart on grey console) versus
/// ordinary exposure/white-balance variation of the console's canonical shell colour.
struct ShellChoice {
    bool custom = false;
    bool metallic_gold = false;
    bool translucent = false;
    gfx::Color color;
};
ShellChoice ClassifyCartShell(gfx::Color sampled, gfx::Color canonical, std::string_view system = {});

/// The front of a cartridge or card that has no photograph, drawn as a photograph would show it
/// so it goes on the 3D mould the same way (`height` pixels high, `aspect` its width over its
/// height): the plastic in soft studio light with fine moulded grain, console-specific relief
/// (`style`: "pocket", "gbc", "pocket_wide", "switch", "nds", "n3ds", ...), recessed label well,
/// and the label's paper or brushed foil (`foil`) over `label`, 0..1 of the front.
gfx::ImageData DrawCartFace(gfx::Color plastic, float aspect, gfx::Rect label, bool foil, int height = 512,
                            std::string_view style = {});

/// Moulds `mask` (a line of text) into the plastic of `image`, centred at (`cx`, `cy`) pixels:
/// sunk in the plastic's own colour with a lit lower edge, as lettering moulded into a shell.
void EmbossMask(gfx::ImageData& image, const gfx::TextBitmap& mask, int cx, int cy);

enum class GameRegion { Default, Usa, Europe, Japan };
/// Infers the game's release region from standard parenthesised ROM tags in `original_name`.
GameRegion DetectRegion(std::string_view original_name);

} // namespace den::app
