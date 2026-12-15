// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "den/app/shelf_parts.h"

#include <algorithm>
#include <cstdint>

#include "den/app/app.h"
#include "den/app/registry.h"
#include "den/base/files.h"
#include "den/base/log.h"
#include "den/gfx/device.h"
#include "face_images.h"
#include "object_build.h"

namespace den::app {

namespace {

bool IsHack(const library::Entry& game, const LoadedFaces* faces) {
    return !game.hack_of.empty() || (faces != nullptr && faces->hack);
}

gfx::Texture HackSticker(ui::Context& ctx) {
    static const std::string path = PathToUtf8(pal::AssetsDir() / "branding" / "hack-sticker.png");
    return ctx.textures->Get(path, 256);
}

// The picture on a cartridge's label or a disc: a hack's is the original game's cover.
std::string LabelCover(const library::Entry& game, const LoadedFaces* faces, bool own) {
    if (!own && faces != nullptr && !faces->base_cover.empty()) {
        return faces->base_cover;
    }
    return faces != nullptr && !faces->cover.empty() ? faces->cover : game.cover;
}

} // namespace

bool g_shelf_renderer_used = false;

gfx::Renderer3D* ShelfRenderer() {
    static gfx::Renderer3D renderer;
    static int state = 0; // 0 not tried, 1 ready, -1 failed
    if (state == 0) {
        const Status status = renderer.Init(*Svc().device);
        state = status.ok ? 1 : -1;
        g_shelf_renderer_used = state > 0;
        if (!status.ok) {
            log::Warn("interface", "3D layout drawn flat: {}", status.error);
        }
    }
    return state > 0 ? &renderer : nullptr;
}

float Footprint(const GameObject& object, const GameObject* box) {
    return box == nullptr ? object.aspect : box->aspect + 0.25f * CART_SHARE * object.aspect;
}

void ApplyRegionVariant(GameObject& object, const library::Entry& game, bool for_box) {
    const GameRegion region = DetectRegion(game.original_name);
    const std::string_view sys = game.system;

    // Console optical disc media finishes (exact physical formats).
    if (!for_box) {
        if (sys == "gamecube") {
            object.mini_disc = true;
            object.dvd_disc = true;
        } else if (sys == "psx") {
            object.dark_disc = true;
        } else if (sys == "ps2") {
            // Real PS2 CD-ROM games (<= 700 MiB) had cobalt-blue bottoms; DVDs had silver-violet.
            object.blue_disc = game.size_bytes > 0 && game.size_bytes <= 734003200ULL;
            object.dvd_disc = !object.blue_disc;
        } else if (sys == "wii" || sys == "wiiu") {
            object.dvd_disc = true;
        }
    }

    // Iconic regional shell and case differences driven by ROM region tags.
    if (!for_box && sys == "snes" && (region == GameRegion::Europe || region == GameRegion::Japan)) {
        if (const auto sfc_shell = ApplyMould(object, "sfc")) {
            object.shell = *sfc_shell;
        }
    } else if (!for_box && sys == "nes" && region == GameRegion::Japan) {
        if (const auto fc_shell = ApplyMould(object, "famicom")) {
            object.shell = *fc_shell;
        }
    } else if (!for_box && sys == "psx" && region == GameRegion::Europe && object.shape == "jewel") {
        // Thick double-height PAL PlayStation jewel case.
        object.pal_jewel = true;
        object.depth = 0.125f;
    } else if (!for_box && sys == "dreamcast" && region == GameRegion::Europe && object.shape == "jewel") {
        // Iconic translucent blue thick PAL Dreamcast jewel case.
        object.pal_jewel = true;
        object.depth = 0.125f;
        object.shell = gfx::Color{42, 108, 222, 168};
        object.smoke = true;
    } else if (!for_box && sys == "ps2" && object.shape == "case") {
        // Iconic PAL PS2 cobalt-blue case vs NTSC charcoal-black case.
        object.shell = region == GameRegion::Europe ? gfx::Color{24, 50, 122, 255} : gfx::Color{26, 28, 34, 255};
    } else if (for_box && sys == "nds" && region == GameRegion::Europe && object.case_box) {
        // Thick crystal-clear PAL Nintendo DS keep case.
        object.depth = 0.132f;
        object.shell = gfx::Color{228, 234, 244, 134};
        object.smoke = true;
        object.clear_case = true;
        object.interior_tray = true;
    }
}

std::optional<GameObject> OwnObject(const GameObject& look, const LoadedFaces& faces, const library::Entry* game) {
    const bool cart = look.shape == "cartridge" || look.shape == "card";
    std::optional<GameObject> own;

    // When we have a real front cartridge photograph matching the hardware's proportions,
    // texture the 3D hardware mould with it (matching plastic sides + PBR shell finish).
    // Bare sticker scans (`cart_is_label`) stay on the untextured 3D mould and fill its label well.
    const float ratio = faces.cart_aspect / std::max(0.01f, look.aspect);
    if (cart && !faces.cart_is_label && faces.cart_aspect > 0 && ratio > 0.72f && ratio < 1.38f) {
        GameObject o = look.WithPhoto(faces.plastic, faces.cart_aspect);
        o.has_back_photo = !faces.faces.cart_back.empty();
        const std::string_view sys = game ? std::string_view(game->system) : std::string_view{};
        const ShellChoice choice = ClassifyCartShell(faces.plastic, look.shell, sys);
        o.metallic_shell = choice.metallic_gold;
        o.glossy_shell = choice.translucent || look.smoke;
        own = std::move(o);
    } else if (cart) {
        // No photograph that fits (or only a bare label scan): the same photo-mapped mould,
        // finish and laminated label as a photographed cartridge, with its front drawn
        // (DrawnCartFace) and the cover laid on the label, so both look alike on the shelf.
        GameObject o = look.WithPhoto(look.shell, look.aspect);
        o.drawn_face = true;
        o.glossy_shell = look.smoke;
        own = std::move(o);
    } else if ((look.shape == "case" || look.shape == "jewel") && faces.cover_aspect > 0) {
        own = look.WithCover(faces.cover_aspect);
    }

    if (faces.hack) {
        own = own.value_or(look);
        own->hack = true;
    }
    return own;
}

ShelfPiece CartPieceOf(float height, const GameObject& object, const GameObject* box) {
    if (box == nullptr) {
        return {0, 0, height};
    }
    const float h = height * CART_SHARE;
    return {height * box->aspect * 0.5f - h * object.aspect * 0.42f, height * 0.155f, h};
}

ShelfPiece BoxPieceOf(float height, const GameObject& object) {
    return {-height * CART_SHARE * object.aspect * 0.19f, -height * 0.055f, height};
}

gfx::Material ShelfMaterial(ui::Context& ctx, const library::Entry& game, const GameObject& object,
                            const LoadedFaces* faces, bool box, bool beside_box, gfx::Color console_color,
                            std::string_view console_label) {
    gfx::Material m;
    m.shell = object.shell;
    m.env_tint = console_color;
    m.env_strength = 0.28f;
    m.metallic_shell = object.metallic_shell;
    m.glossy_shell = object.glossy_shell;
    const bool full = box || object.shape == "case" || object.shape == "jewel";
    const bool hack = IsHack(game, faces);

    // 1. Front/label artwork: boxes & cases use the game's cover; untextured cartridges use
    //    their bare label scan when available (including a ROM hack's own custom sticker scan),
    //    falling back cleanly to the game's cover.
    std::string cover = LabelCover(game, faces, full);
    if (!box && (!object.photo || object.drawn_face) && faces != nullptr && faces->cart_is_label &&
        !faces->faces.cart.empty() && (!hack || !faces->faces.base_game)) {
        cover = faces->faces.cart;
    }
    m.cover = cover.empty() ? gfx::Texture{} : ctx.textures->Get(cover, 1024);
    if (m.cover) {
        const float aspect = full ? object.aspect : object.LabelAspect();
        m.label_uv = gfx::CoverUv(m.cover.width, m.cover.height, gfx::Rect{0, 0, aspect * 100, 100});
        if (!full && m.cover.height > 0 && aspect > 0) {
            const float image_aspect = static_cast<float>(m.cover.width) / static_cast<float>(m.cover.height);
            if (object.style == "switch" && image_aspect < aspect) {
                // Keep the top Nintendo Switch / Switch 2 banner intact on the game card label.
                m.label_uv.y = 0.0f;
            } else if (image_aspect < aspect * 0.8f) {
                m.label_uv.y = (1.0f - m.label_uv.h) * 0.22f;
            }
        }
        m.spine_uv = gfx::Rect{m.label_uv.x, m.label_uv.y, m.label_uv.w * 0.07f, m.label_uv.h};
    }

    const auto art = [&](const std::string& path, int size) {
        return path.empty() ? gfx::Texture{} : ctx.textures->Get(path, size);
    };
    if (hack) {
        m.sticker_art = HackSticker(ctx);
    }

    if (box) {
        m.foil = hack;
        if (faces != nullptr) {
            if (!object.case_box) {
                const auto soften = [](std::uint8_t c, int card) {
                    return static_cast<std::uint8_t>((c * 0.82f + static_cast<float>(card) * 0.18f) * 0.92f);
                };
                m.shell = gfx::Color{soften(faces->cover_color.r, 214), soften(faces->cover_color.g, 210),
                                     soften(faces->cover_color.b, 200), 255};
            }
            m.back_art = art(faces->faces.back, 1024);
            m.spine_art = art(faces->faces.spine, 512);
        }
        if (!m.spine_art) {
            m.spine_art = ProceduralSpine(ctx, game, object, faces, console_color, console_label);
        }
    } else {
        if (object.drawn_face) {
            // Drawn front: the cover goes on the label (`sticker`) with the laminated finish.
            m.cart_art = DrawnCartFace(ctx, object);
            m.photo_label = object.label;
            m.sticker = object.CoverRect();
        } else if (faces != nullptr && object.photo) {
            m.cart_art = art(faces->faces.cart, 1024);
            m.back_art = art(faces->faces.cart_back, 512);
            m.photo_label = (faces->cart_label.w > 0.14f && faces->cart_label.h > 0.14f) ? faces->cart_label
                                                                                         : object.label;
        } else if (faces != nullptr && !beside_box && (object.shape == "case" || object.shape == "jewel")) {
            m.back_art = art(faces->faces.back, 1024);
            m.spine_art = art(faces->faces.spine, 512);
        }
        if (faces != nullptr) {
            m.disc_art = art(faces->faces.disc, 512);
        }
    }
    if (!box && !beside_box && (object.shape == "case" || object.shape == "jewel") && !m.spine_art) {
        m.spine_art = ProceduralSpine(ctx, game, object, faces, console_color, console_label);
    }
    return m;
}

gfx::Material DiscMaterial(ui::Context& ctx, const library::Entry& game, const GameObject& object,
                           const LoadedFaces* faces, gfx::Color console_color) {
    gfx::Material m;
    const std::string cover = LabelCover(game, faces, false);
    m.cover = cover.empty() ? gfx::Texture{} : ctx.textures->Get(cover, 1024);
    if (m.cover) {
        m.label_uv = gfx::CoverUv(m.cover.width, m.cover.height, gfx::Rect{0, 0, 100, 100});
    }
    if (faces != nullptr && !faces->faces.disc.empty()) {
        m.disc_art = ctx.textures->Get(faces->faces.disc, 512);
    }
    if (IsHack(game, faces)) {
        m.sticker_art = HackSticker(ctx);
    }
    m.env_tint = console_color;
    m.env_strength = 0.30f;
    m.shell = (object.dark_disc && !object.umd) ? gfx::Color{24, 24, 28, 255} : gfx::Color{226, 227, 232, 255};
    return m;
}

DEN_REGISTER_TRIM([](bool aggressive) {
    if (aggressive && g_shelf_renderer_used) {
        if (gfx::Renderer3D* renderer = ShelfRenderer()) {
            renderer->TrimTargets();
        }
    }
});

} // namespace den::app
