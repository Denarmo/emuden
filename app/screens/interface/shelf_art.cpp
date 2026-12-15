// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Procedural printed fallback artwork for Shelf 3D boxes and cases when LaunchBox has no
// spine scan: generates a crisp 128x512 colour-matched spine with a console accent header
// band, rotated bold FreeType title text with guaranteed contrast, and minimalist accents.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <string>
#include <vector>

#include "den/app/app.h"
#include "den/app/shelf_parts.h"
#include "den/base/files.h"
#include "den/gfx/device.h"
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

void BlitBitmap(gfx::ImageData& im, const gfx::TextBitmap& bmp, int x0, int y0, gfx::Color c, float alpha = 1.0f) {
    for (int y = 0; y < bmp.height; ++y) {
        for (int x = 0; x < bmp.width; ++x) {
            const float a = (bmp.alpha[static_cast<std::size_t>(y) * bmp.width + x] / 255.0f) * alpha;
            BlendPixel(im, x0 + x, y0 + y, c, a);
        }
    }
}

void DrawRectOutline(gfx::ImageData& im, int x0, int y0, int w, int h, int thickness, gfx::Color c, float alpha) {
    FillRect(im, x0, y0, w, thickness, c, alpha);
    FillRect(im, x0, y0 + h - thickness, w, thickness, c, alpha);
    FillRect(im, x0, y0 + thickness, thickness, std::max(0, h - 2 * thickness), c, alpha);
    FillRect(im, x0 + w - thickness, y0 + thickness, thickness, std::max(0, h - 2 * thickness), c, alpha);
}

std::vector<std::string> WrapCoverTitle(gfx::Text& text, const std::string& title, float px, float max_w, int max_lines) {
    std::vector<std::string> lines;
    std::string current;
    std::size_t pos = 0;
    while (pos < title.size()) {
        const std::size_t sp = title.find(' ', pos);
        const std::string word = title.substr(pos, sp == std::string::npos ? std::string::npos : sp - pos);
        pos = sp == std::string::npos ? title.size() : sp + 1;
        if (word.empty()) {
            continue;
        }
        const std::string tried = current.empty() ? word : current + " " + word;
        if (current.empty() || text.Measure(tried, px, gfx::FONT_BOLD) <= max_w) {
            current = tried;
            continue;
        }
        if (static_cast<int>(lines.size()) + 1 == max_lines) {
            current = tried + (pos < title.size() ? " " + title.substr(pos) : std::string());
            break;
        }
        lines.push_back(std::move(current));
        current = word;
    }
    if (!current.empty()) {
        lines.push_back(text.Elide(current, px, max_w, gfx::FONT_BOLD));
    }
    if (lines.empty() && !title.empty()) {
        lines.push_back(text.Elide(title, px, max_w, gfx::FONT_BOLD));
    }
    return lines;
}

} // namespace

gfx::ImageData DrawPcStreamCover(const std::string& host_name, const std::string& app_title, bool hdr_supported,
                                 bool apollo_vd, gfx::Text& text) {
    constexpr int W = 384;
    constexpr int H = 512;
    constexpr gfx::Color CYAN{38, 174, 214, 255};
    constexpr gfx::Color CYAN_BRIGHT{112, 226, 255, 255};

    gfx::ImageData im;
    im.width = W;
    im.height = H;
    im.rgba.resize(static_cast<std::size_t>(W) * H * 4);

    // Modern dark-slate vertical gradient with subtle cyan studio glow behind the display emblem.
    for (int y = 0; y < H; ++y) {
        const float vy = static_cast<float>(y) / static_cast<float>(H);
        const float belly = 1.0f - std::fabs(vy - 0.36f) * 1.4f;
        const float base_r = 12.0f + 9.0f * std::max(0.0f, belly);
        const float base_g = 17.0f + 13.0f * std::max(0.0f, belly);
        const float base_b = 27.0f + 20.0f * std::max(0.0f, belly);
        for (int x = 0; x < W; ++x) {
            const float dx = (static_cast<float>(x) - W * 0.5f) / (W * 0.55f);
            const float dy = (static_cast<float>(y) - H * 0.36f) / (H * 0.32f);
            const float glow = std::exp(-(dx * dx + dy * dy) * 2.1f);
            const float grid = ((x % 32 == 0) || (y % 32 == 0)) ? 0.03f : 0.0f;
            std::uint8_t* p = &im.rgba[(static_cast<std::size_t>(y) * W + x) * 4];
            p[0] = static_cast<std::uint8_t>(std::clamp(base_r + glow * 14.0f + grid * 38.0f, 0.0f, 255.0f));
            p[1] = static_cast<std::uint8_t>(std::clamp(base_g + glow * 52.0f + grid * 174.0f, 0.0f, 255.0f));
            p[2] = static_cast<std::uint8_t>(std::clamp(base_b + glow * 78.0f + grid * 214.0f, 0.0f, 255.0f));
            p[3] = 255;
        }
    }

    // Crisp inner card hairline frame.
    DrawRectOutline(im, 14, 14, W - 28, H - 28, 2, CYAN, 0.24f);

    // Top cyan-slate console header band (reads cleanly on shelves & 2D grids).
    constexpr int HEADER_H = 58;
    for (int y = 0; y < HEADER_H; ++y) {
        const float t = static_cast<float>(y) / static_cast<float>(HEADER_H);
        const gfx::Color row_col = MixColor(gfx::Color{24, 132, 174, 255}, CYAN, t);
        FillRect(im, 0, y, W, 1, row_col, 0.96f);
    }
    FillRect(im, 0, HEADER_H, W, 3, CYAN_BRIGHT, 0.85f);

    const gfx::TextBitmap header_bmp = text.RasteriseLine("PC STREAM", 20, gfx::FONT_BOLD, 190);
    BlitBitmap(im, header_bmp, 22, (HEADER_H - header_bmp.height) / 2, gfx::Color{248, 250, 252, 255});

    const std::string pill_text = hdr_supported ? "HDR10" : (apollo_vd ? "APOLLO" : "ARTEMIS");
    const gfx::TextBitmap pill_bmp = text.RasteriseLine(pill_text, 16, gfx::FONT_BOLD, 110);
    const int pill_w = std::max(72, pill_bmp.width + 22);
    const int pill_x = W - 18 - pill_w;
    FillRect(im, pill_x, 14, pill_w, 30, gfx::Color{12, 20, 32, 255}, 0.88f);
    DrawRectOutline(im, pill_x, 14, pill_w, 30, 1, CYAN_BRIGHT, 0.55f);
    BlitBitmap(im, pill_bmp, pill_x + (pill_w - pill_bmp.width) / 2, 14 + (30 - pill_bmp.height) / 2, CYAN_BRIGHT);

    // Minimalist widescreen display emblem in the upper center.
    constexpr int MON_W = 208;
    constexpr int MON_H = 124;
    constexpr int MON_X = (W - MON_W) / 2;
    constexpr int MON_Y = 104;
    FillRect(im, MON_X, MON_Y, MON_W, MON_H, gfx::Color{8, 13, 22, 255}, 0.96f);
    DrawRectOutline(im, MON_X, MON_Y, MON_W, MON_H, 3, CYAN, 0.92f);
    DrawRectOutline(im, MON_X + 6, MON_Y + 6, MON_W - 12, MON_H - 12, 1, CYAN_BRIGHT, 0.30f);
    // Subtle diagonal glass sheen across the monitor panel.
    for (int y = MON_Y + 8; y < MON_Y + MON_H - 8; ++y) {
        const int max_x = MON_X + 8 + ((MON_Y + MON_H - y) * 11) / 10;
        const int span = std::min(max_x, MON_X + MON_W - 8) - (MON_X + 8);
        if (span > 0) {
            FillRect(im, MON_X + 8, y, span, 1, CYAN_BRIGHT, 0.06f);
        }
    }
    // Centered glowing stream play triangle inside the monitor.
    constexpr int TRI_CX = W / 2 + 3;
    constexpr int TRI_CY = MON_Y + MON_H / 2;
    constexpr int TRI_H = 22;
    for (int dy = -TRI_H; dy <= TRI_H; ++dy) {
        const int len = ((TRI_H - std::abs(dy)) * 34) / TRI_H;
        FillRect(im, TRI_CX - 14, TRI_CY + dy, len, 1, CYAN_BRIGHT, 0.90f);
    }
    // Monitor stand neck + foot.
    FillRect(im, W / 2 - 12, MON_Y + MON_H, 24, 16, CYAN, 0.80f);
    FillRect(im, W / 2 - 50, MON_Y + MON_H + 16, 100, 6, CYAN_BRIGHT, 0.82f);

    // App title (wrapped up to 3 lines) + host PC subtitle.
    const std::string title = app_title.empty() ? "Desktop" : app_title;
    const int title_px = title.size() > 22 ? 28 : 34;
    const std::vector<std::string> lines =
        WrapCoverTitle(text, title, static_cast<float>(title_px), static_cast<float>(W - 56), 3);
    const int line_h = title_px + 10;
    int ty = 286 + std::max(0, (3 - static_cast<int>(lines.size())) * (line_h / 2));
    for (const std::string& line : lines) {
        const gfx::TextBitmap bmp = text.RasteriseLine(line, title_px, gfx::FONT_BOLD, W - 52);
        const int tx = (W - bmp.width) / 2;
        BlitBitmap(im, bmp, tx + 1, ty + 2, gfx::Color{4, 8, 14, 255}, 0.72f);
        BlitBitmap(im, bmp, tx, ty, gfx::Color{245, 248, 252, 255}, 1.0f);
        ty += line_h;
    }

    if (!host_name.empty()) {
        const gfx::TextBitmap host_bmp = text.RasteriseLine(host_name, 20, gfx::FONT_BOLD, W - 64);
        const int hx = (W - host_bmp.width) / 2;
        const int hy = std::max(ty + 10, 412);
        BlitBitmap(im, host_bmp, hx, hy, gfx::Color{132, 214, 238, 255}, 0.94f);
    }

    // Sleek dark bottom collector footer with cyan accent bar.
    FillRect(im, 0, H - 40, W, 40, gfx::Color{8, 12, 20, 255}, 0.85f);
    FillRect(im, 48, H - 18, W - 96, 4, CYAN, 0.88f);
    return im;
}

std::string EnsurePcStreamCover(const std::string& host_name, const std::string& app_title, bool hdr_supported,
                                bool apollo_vd, gfx::Text& text, const std::filesystem::path& data_dir) {
    if (data_dir.empty()) {
        return {};
    }
    const std::string signature = std::format("v1|{}|{}|{}|{}", host_name, app_title, hdr_supported ? 1 : 0,
                                              apollo_vd ? 1 : 0);
    const std::uint64_t hash = Fnv1a(FNV_OFFSET, signature.data(), signature.size());
    const std::filesystem::path out = data_dir / "cache" / "pcstream_covers" / std::format("{:016x}.png", hash);
    if (IsRegularFile(out)) {
        return PathToUtf8(out);
    }
    std::error_code ec;
    std::filesystem::create_directories(out.parent_path(), ec);
    const gfx::ImageData im = DrawPcStreamCover(host_name, app_title, hdr_supported, apollo_vd, text);
    if (!gfx::SavePng(out, im.width, im.height, im.rgba.data()).ok) {
        return {};
    }
    return PathToUtf8(out);
}

gfx::Texture ProceduralSpine(ui::Context& ctx, const library::Entry& game, const GameObject& object,
                             const LoadedFaces* faces, gfx::Color console_color,
                             std::string_view console_label) {
    const bool is_pcstream = game.system == "pcstream";
    const int chroma = std::max({console_color.r, console_color.g, console_color.b}) -
                       std::min({console_color.r, console_color.g, console_color.b});
    const gfx::Color effective_console =
        (is_pcstream && chroma < 48) ? gfx::Color{38, 174, 214, 255} : console_color;
    const gfx::Color base_src =
        (faces != nullptr && !faces->cover.empty()) ? faces->cover_color : effective_console;
    const std::string key = "shelf_spine:" + game.id + ":" + std::to_string(base_src.r) + "," +
                            std::to_string(base_src.g) + "," + std::to_string(base_src.b) + ":" +
                            std::string(console_label);
    // Check Ready state first so synthetic keys never spawn a disk decode job in TextureCache::Get.
    if (ctx.textures->StateOf(key) == gfx::TextureCache::State::Ready) {
        return ctx.textures->Get(key, SPINE_H);
    }

    // Harmonize spine body colour: sleek dark satin for dark/DVD cases, richer cover-tinted stock for cartons.
    gfx::Color body;
    if (is_pcstream) {
        body = gfx::Color{16, 22, 34, 255};
    } else if (object.shape == "carton") {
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
    FillRect(im, 0, 0, SPINE_W, HEADER_H, effective_console, 1.0f);
    FillRect(im, 0, HEADER_H, SPINE_W, 3, rule, 0.25f);
    const gfx::Color badge_ink = Luma(effective_console) > 0.56f ? gfx::Color{18, 20, 26, 255}
                                                                 : gfx::Color{248, 248, 250, 255};
    std::string badge = UpperAscii(console_label.empty() ? (is_pcstream ? std::string_view("PC") : std::string_view(game.system))
                                                         : console_label);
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
    FillRect(im, 20, FOOTER_Y + 18, SPINE_W - 40, 12, effective_console, 0.85f);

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
