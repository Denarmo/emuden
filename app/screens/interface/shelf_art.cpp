// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Procedural printed fallback artwork for Shelf 3D boxes and cases when LaunchBox has no
// spine scan: generates a crisp 128x512 colour-matched spine with a console accent header
// band, rotated bold FreeType title text with guaranteed contrast, and minimalist accents.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>

#include "den/app/app.h"
#include "den/app/shelf_parts.h"
#include "den/gfx/images.h"
#include "den/gfx/text.h"

namespace den::app {

namespace {

constexpr int SPINE_W = 128;
constexpr int SPINE_H = 512;

float Luma(gfx::Color c) {
    return (0.299f * c.r + 0.587f * c.g + 0.114f * c.b) / 255.0f;
}

gfx::Color MixColor(gfx::Color a, gfx::Color b, float t) {
    const auto m = [&](std::uint8_t x, std::uint8_t y) {
        return static_cast<std::uint8_t>(std::clamp(std::lround(x + (static_cast<float>(y) - x) * t), 0L, 255L));
    };
    return gfx::Color{m(a.r, b.r), m(a.g, b.g), m(a.b, b.b), 255};
}

void BlendPixel(gfx::ImageData& im, int x, int y, gfx::Color c, float alpha) {
    if (x < 0 || x >= im.width || y < 0 || y >= im.height || alpha <= 0.001f) {
        return;
    }
    const float a = std::clamp(alpha, 0.0f, 1.0f);
    std::uint8_t* p = &im.rgba[(static_cast<std::size_t>(y) * im.width + x) * 4];
    p[0] = static_cast<std::uint8_t>(p[0] * (1.0f - a) + c.r * a);
    p[1] = static_cast<std::uint8_t>(p[1] * (1.0f - a) + c.g * a);
    p[2] = static_cast<std::uint8_t>(p[2] * (1.0f - a) + c.b * a);
    p[3] = 255;
}

void FillRect(gfx::ImageData& im, int x0, int y0, int w, int h, gfx::Color c, float alpha = 1.0f) {
    const int x1 = std::min(im.width, x0 + w);
    const int y1 = std::min(im.height, y0 + h);
    for (int y = std::max(0, y0); y < y1; ++y) {
        for (int x = std::max(0, x0); x < x1; ++x) {
            BlendPixel(im, x, y, c, alpha);
        }
    }
}

std::string UpperAscii(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (char c : text) {
        out.push_back((c >= 'a' && c <= 'z') ? static_cast<char>(c - 32) : c);
    }
    return out;
}

} // namespace

gfx::Texture ProceduralSpine(ui::Context& ctx, const library::Entry& game, const GameObject& object,
                             const LoadedFaces* faces, gfx::Color console_color,
                             std::string_view console_label) {
    const gfx::Color base_src = (faces != nullptr && !faces->cover.empty()) ? faces->cover_color : console_color;
    const std::string key = "shelf_spine:" + game.id + ":" + std::to_string(base_src.r) + "," +
                            std::to_string(base_src.g) + "," + std::to_string(base_src.b) + ":" +
                            std::string(console_label);
    // Check Ready state first so synthetic keys never spawn a disk decode job in TextureCache::Get.
    if (ctx.textures->StateOf(key) == gfx::TextureCache::State::Ready) {
        return ctx.textures->Get(key, SPINE_H);
    }

    // Harmonize spine body colour: sleek dark satin for dark/DVD cases, richer cover-tinted stock for cartons.
    gfx::Color body;
    if (object.shape == "carton") {
        body = MixColor(base_src, gfx::Color{24, 25, 32, 255}, 0.22f);
    } else if (object.shell.r > 200 && object.shell.g > 200 && object.shell.b > 200) {
        // White cases (Wii, 3DS): crisp clean light satin spine.
        body = MixColor(gfx::Color{244, 244, 247, 255}, base_src, 0.08f);
    } else {
        body = MixColor(base_src, gfx::Color{18, 20, 26, 255}, 0.55f);
    }
    const bool light_body = Luma(body) > 0.56f;
    const gfx::Color ink = light_body ? gfx::Color{22, 24, 30, 255} : gfx::Color{246, 246, 248, 255};
    const gfx::Color rule = light_body ? gfx::Color{20, 22, 28, 255} : gfx::Color{255, 255, 255, 255};

    gfx::ImageData im;
    im.width = SPINE_W;
    im.height = SPINE_H;
    im.rgba.resize(static_cast<std::size_t>(SPINE_W) * SPINE_H * 4);

    // Fill vertical satin background with subtle edge shading so the spine wraps softly.
    for (int y = 0; y < SPINE_H; ++y) {
        const float vy = static_cast<float>(y) / static_cast<float>(SPINE_H);
        const float v_shade = 1.0f - 0.08f * std::fabs(vy - 0.5f);
        for (int x = 0; x < SPINE_W; ++x) {
            const float vx = std::fabs(static_cast<float>(x) / static_cast<float>(SPINE_W) - 0.5f) * 2.0f;
            const float h_shade = 1.0f - 0.14f * vx * vx;
            const float k = v_shade * h_shade;
            std::uint8_t* p = &im.rgba[(static_cast<std::size_t>(y) * SPINE_W + x) * 4];
            p[0] = static_cast<std::uint8_t>(std::clamp(body.r * k, 0.0f, 255.0f));
            p[1] = static_cast<std::uint8_t>(std::clamp(body.g * k, 0.0f, 255.0f));
            p[2] = static_cast<std::uint8_t>(std::clamp(body.b * k, 0.0f, 255.0f));
            p[3] = 255;
        }
    }

    // Top console accent header band (top 14% of spine).
    constexpr int HEADER_H = 74;
    FillRect(im, 0, 0, SPINE_W, HEADER_H, console_color, 1.0f);
    FillRect(im, 0, HEADER_H, SPINE_W, 3, rule, 0.25f);
    const gfx::Color badge_ink = Luma(console_color) > 0.56f ? gfx::Color{18, 20, 26, 255}
                                                             : gfx::Color{248, 248, 250, 255};
    std::string badge = UpperAscii(console_label.empty() ? std::string_view(game.system) : console_label);
    if (badge.size() > 7) {
        badge.resize(7);
    }
    const int badge_px = badge.size() <= 3 ? 34 : (badge.size() <= 5 ? 26 : 21);
    const gfx::TextBitmap badge_bmp = ctx.Text().RasteriseLine(badge, badge_px, gfx::FONT_BOLD, SPINE_W - 14);
    const int bx0 = (SPINE_W - badge_bmp.width) / 2;
    const int by0 = (HEADER_H - badge_bmp.height) / 2;
    for (int y = 0; y < badge_bmp.height; ++y) {
        for (int x = 0; x < badge_bmp.width; ++x) {
            const float a = badge_bmp.alpha[static_cast<std::size_t>(y) * badge_bmp.width + x] / 255.0f;
            BlendPixel(im, bx0 + x, by0 + y, badge_ink, a);
        }
    }

    // Bottom minimalist collector band (bottom 11%).
    constexpr int FOOTER_Y = SPINE_H - 54;
    FillRect(im, 0, FOOTER_Y, SPINE_W, 2, rule, 0.18f);
    FillRect(im, 20, FOOTER_Y + 18, SPINE_W - 40, 12, console_color, 0.85f);

    // Center title field: rotated 90 degrees clockwise (reads top-to-bottom like real spines).
    constexpr int FIELD_TOP = HEADER_H + 26;
    constexpr int FIELD_H = FOOTER_Y - FIELD_TOP - 22;
    const int title_px = game.name.size() > 26 ? 28 : 34;
    const gfx::TextBitmap title_bmp = ctx.Text().RasteriseLine(game.name, title_px, gfx::FONT_BOLD, FIELD_H);
    if (title_bmp.width > 0 && title_bmp.height > 0) {
        // Rotate 90° clockwise: source (sx, sy) -> dst (dx = cx + (th/2 - sy), dy = cy + (sx - tw/2)).
        const int cy = FIELD_TOP + (FIELD_H - title_bmp.width) / 2;
        const int cx = (SPINE_W - title_bmp.height) / 2;
        for (int sy = 0; sy < title_bmp.height; ++sy) {
            for (int sx = 0; sx < title_bmp.width; ++sx) {
                const float a = title_bmp.alpha[static_cast<std::size_t>(sy) * title_bmp.width + sx] / 255.0f;
                if (a > 0.004f) {
                    const int dx = cx + (title_bmp.height - 1 - sy);
                    const int dy = cy + sx;
                    BlendPixel(im, dx, dy, ink, a);
                }
            }
        }
    }

    // Subtle crisp vertical hairline rules near the spine fold edges.
    FillRect(im, 6, HEADER_H + 8, 2, FOOTER_Y - HEADER_H - 16, rule, 0.10f);
    FillRect(im, SPINE_W - 8, HEADER_H + 8, 2, FOOTER_Y - HEADER_H - 16, rule, 0.10f);

    ctx.textures->Put(key, im);
    return ctx.textures->Get(key, SPINE_H);
}

} // namespace den::app
