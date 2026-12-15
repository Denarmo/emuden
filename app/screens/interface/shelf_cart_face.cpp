// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// The front of a cartridge or card that has no photograph: drawn once per mould and plastic
// (DrawCartFace), with the console's lettering moulded where the real shell carries it, so it
// goes on the 3D mould and through the shader exactly as a photographed front does.

#include <algorithm>
#include <cmath>
#include <format>
#include <string_view>

#include "den/app/app.h"
#include "den/app/shelf_parts.h"
#include "den/gfx/images.h"
#include "den/gfx/text.h"
#include "face_images.h"

namespace den::app {

namespace {

constexpr int FACE_HEIGHT = 512;

// Moulded lettering in the panels BuildPocket and BuildMould sink into the front: the panel's
// centre and size, 0..1 of the front.
struct Lettering {
    std::string_view style, text;
    float cx, cy, w, h;
};

constexpr Lettering LETTERING[] = {
    {"pocket", "Nintendo GAME BOY", 0.485f, 0.144f, 0.78f, 0.184f},
    {"gbc", "GAME BOY COLOR", 0.5f, 0.182f, 0.72f, 0.185f},
    {"pocket_wide", "GAME BOY ADVANCE", 0.5f, 0.1095f, 0.66f, 0.106f},
};

} // namespace

gfx::Texture DrawnCartFace(ui::Context& ctx, const GameObject& object) {
    const gfx::Color s = object.shell;
    const gfx::Rect& l = object.label;
    const bool foil = object.label_edge == "foil";
    const std::string key =
        std::format("shelf_cart_face:{}:{:.3f}:{},{},{}:{:.3f},{:.3f},{:.3f},{:.3f}:{}", object.style, object.aspect,
                    s.r, s.g, s.b, l.x, l.y, l.w, l.h, foil ? "foil" : "paper");
    // A generated key never asks the cache to decode a file: check it is there first.
    if (ctx.textures->StateOf(key) == gfx::TextureCache::State::Ready) {
        return ctx.textures->Get(key, FACE_HEIGHT);
    }
    gfx::ImageData face = DrawCartFace(s, object.aspect, l, foil, FACE_HEIGHT, object.style);
    for (const Lettering& mark : LETTERING) {
        if (mark.style != object.style) {
            continue;
        }
        const float panel_w = mark.w * static_cast<float>(face.width);
        const float panel_h = mark.h * static_cast<float>(face.height);
        const int max_w = std::max(16, static_cast<int>(panel_w * 0.78f));
        int pixels = std::max(8, static_cast<int>(panel_h * 0.36f));
        gfx::TextBitmap text = ctx.Text().RasteriseLine(mark.text, pixels, gfx::FONT_BOLD, 0);
        if (text.width > max_w) {
            pixels = std::max(8, (pixels * max_w) / text.width - 1);
            text = ctx.Text().RasteriseLine(mark.text, pixels, gfx::FONT_BOLD, 0);
        }
        EmbossMask(face, text, static_cast<int>(std::lround(mark.cx * static_cast<float>(face.width))),
                   static_cast<int>(std::lround(mark.cy * static_cast<float>(face.height))));
    }
    ctx.textures->Put(key, face);
    return ctx.textures->Get(key, FACE_HEIGHT);
}

} // namespace den::app
