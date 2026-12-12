// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "face_images.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace den::app {

namespace {

constexpr int GROUND_TOLERANCE = 38; // how far from the ground's colour a pixel still is ground
constexpr float MAX_MARGIN = 0.18f;  // a scan margin is never more than this of a side

struct Rgb {
    int r = 0, g = 0, b = 0;
};

std::uint8_t* At(gfx::ImageData& im, int x, int y) {
    return &im.rgba[(static_cast<std::size_t>(y) * im.width + x) * 4];
}
const std::uint8_t* At(const gfx::ImageData& im, int x, int y) {
    return &im.rgba[(static_cast<std::size_t>(y) * im.width + x) * 4];
}

int Distance(const std::uint8_t* p, Rgb c) {
    return std::max({std::abs(p[0] - c.r), std::abs(p[1] - c.g), std::abs(p[2] - c.b)});
}

bool HasClearPixels(const gfx::ImageData& im) {
    for (std::size_t i = 3; i < im.rgba.size(); i += 4) {
        if (im.rgba[i] < 250) {
            return true;
        }
    }
    return false;
}

// The colour of the ground when the four corners agree on one; false when they do not.
bool Ground(const gfx::ImageData& im, Rgb& out) {
    const int xs[] = {0, im.width - 1}, ys[] = {0, im.height - 1};
    Rgb sum;
    std::vector<Rgb> corners;
    for (const int y : ys) {
        for (const int x : xs) {
            const std::uint8_t* p = At(im, x, y);
            corners.push_back({p[0], p[1], p[2]});
            sum.r += p[0];
            sum.g += p[1];
            sum.b += p[2];
        }
    }
    out = {sum.r / 4, sum.g / 4, sum.b / 4};
    for (const Rgb& c : corners) {
        const std::uint8_t p[3] = {static_cast<std::uint8_t>(c.r), static_cast<std::uint8_t>(c.g),
                                   static_cast<std::uint8_t>(c.b)};
        if (Distance(p, out) > GROUND_TOLERANCE / 2) {
            return false;
        }
    }
    return true;
}

// Makes the ground clear: every pixel of its colour reached from the edges (and, for discs,
// from inside the center spindle hole), then feathers adjacent fringe pixels.
void ClearGround(gfx::ImageData& im, Rgb ground, bool disc_center) {
    const int w = im.width, h = im.height;
    std::vector<std::uint8_t> seen(static_cast<std::size_t>(w) * h, 0);
    std::vector<int> stack;
    const auto push = [&](int x, int y) {
        const std::size_t i = static_cast<std::size_t>(y) * w + x;
        if (!seen[i] && Distance(At(im, x, y), ground) <= GROUND_TOLERANCE) {
            seen[i] = 1;
            stack.push_back(static_cast<int>(i));
        }
    };
    for (int x = 0; x < w; ++x) {
        push(x, 0);
        push(x, h - 1);
    }
    for (int y = 0; y < h; ++y) {
        push(0, y);
        push(w - 1, y);
    }
    if (disc_center) {
        const int cx = w / 2, cy = h / 2;
        const int r = std::max(2, std::min(w, h) / 18);
        for (int dy = -r; dy <= r; ++dy) {
            for (int dx = -r; dx <= r; ++dx) {
                const int x = cx + dx, y = cy + dy;
                if (dx * dx + dy * dy <= r * r && x >= 0 && x < w && y >= 0 && y < h) {
                    push(x, y);
                }
            }
        }
    }
    while (!stack.empty()) {
        const int i = stack.back();
        stack.pop_back();
        const int x = i % w, y = i / w;
        im.rgba[static_cast<std::size_t>(i) * 4 + 3] = 0;
        if (x > 0) {
            push(x - 1, y);
        }
        if (x + 1 < w) {
            push(x + 1, y);
        }
        if (y > 0) {
            push(x, y - 1);
        }
        if (y + 1 < h) {
            push(x, y + 1);
        }
    }
    const int feather_limit = GROUND_TOLERANCE * 3 / 2;
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const std::size_t i = static_cast<std::size_t>(y) * w + x;
            if (seen[i]) {
                continue;
            }
            const bool touches = (x > 0 && seen[i - 1]) || (x + 1 < w && seen[i + 1]) ||
                                 (y > 0 && seen[i - static_cast<std::size_t>(w)]) ||
                                 (y + 1 < h && seen[i + static_cast<std::size_t>(w)]);
            if (!touches) {
                continue;
            }
            std::uint8_t* p = At(im, x, y);
            const int d = Distance(p, ground);
            if (d < feather_limit) {
                const float t = static_cast<float>(std::max(0, d - GROUND_TOLERANCE)) /
                                static_cast<float>(std::max(1, feather_limit - GROUND_TOLERANCE));
                p[3] = static_cast<std::uint8_t>(std::min<int>(p[3], static_cast<int>(t * 180.0f)));
            }
        }
    }
}

// The smallest rectangle holding every pixel that `keep` keeps.
template <typename Keep>
bool Bounds(const gfx::ImageData& im, Keep keep, int& x0, int& y0, int& x1, int& y1) {
    x0 = im.width;
    y0 = im.height;
    x1 = -1;
    y1 = -1;
    for (int y = 0; y < im.height; ++y) {
        for (int x = 0; x < im.width; ++x) {
            if (keep(At(im, x, y))) {
                x0 = std::min(x0, x);
                x1 = std::max(x1, x);
                y0 = std::min(y0, y);
                y1 = std::max(y1, y);
            }
        }
    }
    return x1 - x0 >= 8 && y1 - y0 >= 8;
}

void Crop(gfx::ImageData& im, int x0, int y0, int x1, int y1) {
    const int w = x1 - x0 + 1, h = y1 - y0 + 1;
    std::vector<std::uint8_t> out(static_cast<std::size_t>(w) * h * 4);
    for (int y = 0; y < h; ++y) {
        std::copy_n(At(im, x0, y0 + y), static_cast<std::size_t>(w) * 4, &out[static_cast<std::size_t>(y) * w * 4]);
    }
    im.width = w;
    im.height = h;
    im.rgba = std::move(out);
}

// Extracts the circular 60 mm disc from a cropped PSP UMD caddy image when lower caddy corners
// are opaque plastic rather than transparent circular corners.
void ExtractUmdDiscIfCaddy(gfx::ImageData& im) {
    const int w = im.width, h = im.height;
    if (w < 16 || h < 16) {
        return;
    }
    const int lx = std::clamp(static_cast<int>(w * 0.14f), 0, w - 1);
    const int rx = std::clamp(static_cast<int>(w * 0.86f), 0, w - 1);
    const int by = std::clamp(static_cast<int>(h * 0.86f), 0, h - 1);
    if (At(im, lx, by)[3] <= 180 || At(im, rx, by)[3] <= 180) {
        return;
    }
    const float cx = w * 0.5f, cy = h * 0.47f;
    const float side = static_cast<float>(std::min(w, h));
    const float r_out = side * 0.435f;
    const float r_in = side * 0.085f;
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const float d = std::hypot(static_cast<float>(x) + 0.5f - cx, static_cast<float>(y) + 0.5f - cy);
            std::uint8_t* p = At(im, x, y);
            if (d > r_out + 1.0f || d < r_in - 1.0f) {
                p[3] = 0;
            } else if (d > r_out) {
                const float k = std::clamp(r_out + 1.0f - d, 0.0f, 1.0f);
                p[3] = static_cast<std::uint8_t>(std::min<int>(p[3], static_cast<int>(k * 255.0f)));
            } else if (d < r_in) {
                const float k = std::clamp(d - (r_in - 1.0f), 0.0f, 1.0f);
                p[3] = static_cast<std::uint8_t>(std::min<int>(p[3], static_cast<int>(k * 255.0f)));
            }
        }
    }
    const int x0 = std::clamp(static_cast<int>(std::floor(cx - r_out)), 0, w - 1);
    const int x1 = std::clamp(static_cast<int>(std::ceil(cx + r_out)), 0, w - 1);
    const int y0 = std::clamp(static_cast<int>(std::floor(cy - r_out)), 0, h - 1);
    const int y1 = std::clamp(static_cast<int>(std::ceil(cy + r_out)), 0, h - 1);
    if (x1 - x0 >= 8 && y1 - y0 >= 8) {
        Crop(im, x0, y0, x1, y1);
    }
}

// A quarter turn clockwise: the left edge becomes the top.
void TurnClockwise(gfx::ImageData& im) {
    const int w = im.width, h = im.height;
    std::vector<std::uint8_t> out(im.rgba.size());
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const int nx = h - 1 - y, ny = x;
            std::copy_n(At(im, x, y), 4, &out[(static_cast<std::size_t>(ny) * h + nx) * 4]);
        }
    }
    im.width = h;
    im.height = w;
    im.rgba = std::move(out);
}

// Pads to a square around the middle with clear pixels.
void Square(gfx::ImageData& im) {
    const int side = std::max(im.width, im.height);
    std::vector<std::uint8_t> out(static_cast<std::size_t>(side) * side * 4, 0);
    const int ox = (side - im.width) / 2, oy = (side - im.height) / 2;
    for (int y = 0; y < im.height; ++y) {
        std::copy_n(At(im, 0, y), static_cast<std::size_t>(im.width) * 4,
                    &out[(static_cast<std::size_t>(oy + y) * side + ox) * 4]);
    }
    im.width = im.height = side;
    im.rgba = std::move(out);
}

// The longest run of true in `v`; false when it is shorter than `least`.
bool LongestRun(const std::vector<bool>& v, int least, int& from, int& to) {
    int best = 0, start = 0;
    for (int i = 0; i <= static_cast<int>(v.size()); ++i) {
        if (i < static_cast<int>(v.size()) && v[static_cast<std::size_t>(i)]) {
            continue;
        }
        if (i - start > best) {
            best = i - start;
            from = start;
            to = i - 1;
        }
        start = i + 1;
    }
    return best >= least;
}

int Median(std::vector<int>& values) {
    const std::size_t mid = values.size() / 2;
    std::nth_element(values.begin(), values.begin() + static_cast<std::ptrdiff_t>(mid), values.end());
    return values[mid];
}

// Bleeds RGB from opaque edge pixels into adjacent transparent pixels (preserving alpha = 0)
// so mipmap downsampling never mixes black transparent RGB into cartridge or disc bevel edges.
void BleedTransparentEdges(gfx::ImageData& im, int passes) {
    const int w = im.width, h = im.height;
    if (w < 2 || h < 2) {
        return;
    }
    std::vector<std::uint8_t> valid(static_cast<std::size_t>(w) * h, 0);
    for (int i = 0; i < w * h; ++i) {
        valid[static_cast<std::size_t>(i)] = im.rgba[static_cast<std::size_t>(i) * 4 + 3] > 16 ? 1 : 0;
    }
    for (int pass = 0; pass < passes; ++pass) {
        std::vector<std::uint8_t> next_valid = valid;
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                const std::size_t idx = static_cast<std::size_t>(y) * w + x;
                if (valid[idx]) {
                    continue;
                }
                int sr = 0, sg = 0, sb = 0, n = 0;
                for (int dy = -1; dy <= 1; ++dy) {
                    const int ny = y + dy;
                    if (ny < 0 || ny >= h) {
                        continue;
                    }
                    for (int dx = -1; dx <= 1; ++dx) {
                        const int nx = x + dx;
                        if ((dx == 0 && dy == 0) || nx < 0 || nx >= w) {
                            continue;
                        }
                        const std::size_t ni = static_cast<std::size_t>(ny) * w + nx;
                        if (valid[ni]) {
                            const std::uint8_t* q = At(im, nx, ny);
                            sr += q[0];
                            sg += q[1];
                            sb += q[2];
                            ++n;
                        }
                    }
                }
                if (n > 0) {
                    std::uint8_t* p = At(im, x, y);
                    p[0] = static_cast<std::uint8_t>(sr / n);
                    p[1] = static_cast<std::uint8_t>(sg / n);
                    p[2] = static_cast<std::uint8_t>(sb / n);
                    next_valid[idx] = 1;
                }
            }
        }
        valid = std::move(next_valid);
    }
}

} // namespace

bool CleanFace(gfx::ImageData& im, FaceKind kind) {
    if (im.width < 8 || im.height < 8) {
        return false;
    }
    const bool disc = kind == FaceKind::Disc || kind == FaceKind::UmdDisc;
    const bool object = kind == FaceKind::Cart || disc;
    Rgb ground;
    const bool clear = HasClearPixels(im);
    const bool plain = !clear && Ground(im, ground);
    if (object && plain) {
        ClearGround(im, ground, disc);
    }
    int x0 = 0, y0 = 0, x1 = im.width - 1, y1 = im.height - 1;
    if (clear || (object && plain)) {
        if (!Bounds(im, [](const std::uint8_t* p) { return p[3] > 128; }, x0, y0, x1, y1)) {
            return false;
        }
    } else if (plain && Bounds(im, [&](const std::uint8_t* p) { return Distance(p, ground) > GROUND_TOLERANCE; },
                               x0, y0, x1, y1)) {
        // A scan's margins, but never so much that the picture's own plain edge goes too.
        const int mx = static_cast<int>(im.width * MAX_MARGIN), my = static_cast<int>(im.height * MAX_MARGIN);
        x0 = std::min(x0, mx);
        y0 = std::min(y0, my);
        x1 = std::max(x1, im.width - 1 - mx);
        y1 = std::max(y1, im.height - 1 - my);
    }
    if (x0 > 0 || y0 > 0 || x1 < im.width - 1 || y1 < im.height - 1) {
        Crop(im, x0, y0, x1, y1);
    }
    if (kind == FaceKind::Spine && im.width > im.height) {
        TurnClockwise(im);
    }
    if (kind == FaceKind::UmdDisc) {
        ExtractUmdDiscIfCaddy(im);
    }
    if (disc) {
        Square(im);
    }
    if (object) {
        BleedTransparentEdges(im, 3);
    }
    return true;
}

CartReading ReadCart(const gfx::ImageData& im) {
    CartReading out;
    if (im.width < 8 || im.height < 8) {
        return out;
    }
    out.aspect = static_cast<float>(im.width) / static_cast<float>(im.height);
    // The plastic: opaque pixels in a band along the sides and the bottom, where labels are not.
    const int band = std::max(2, std::min(im.width, im.height) / 14);
    std::vector<int> rs, gs, bs;
    std::vector<const std::uint8_t*> edge_pixels;
    int opaque_total = 0;
    for (int y = 0; y < im.height; ++y) {
        for (int x = 0; x < im.width; ++x) {
            const std::uint8_t* p = At(im, x, y);
            if (p[3] > 200) {
                ++opaque_total;
                const bool edge = x < band || im.width - 1 - x < band || im.height - 1 - y < band;
                if (edge) {
                    rs.push_back(p[0]);
                    gs.push_back(p[1]);
                    bs.push_back(p[2]);
                    edge_pixels.push_back(p);
                }
            }
        }
    }
    if (edge_pixels.empty()) {
        out.aspect = 0;
        return out;
    }
    const Rgb plastic{Median(rs), Median(gs), Median(bs)};
    // The edge is in shadow on most photographs: a little lighter is closer to the plastic.
    const auto lift = [](int c) { return static_cast<std::uint8_t>(std::min(255.0, c * 1.10)); };
    out.plastic = gfx::Color{lift(plastic.r), lift(plastic.g), lift(plastic.b), 255};

    int uniform_edge = 0;
    for (const std::uint8_t* p : edge_pixels) {
        if (Distance(p, plastic) <= 42) {
            ++uniform_edge;
        }
    }
    const float opaque_share =
        static_cast<float>(opaque_total) / static_cast<float>(static_cast<std::size_t>(im.width) * im.height);
    const float edge_uniformity = static_cast<float>(uniform_edge) / static_cast<float>(edge_pixels.size());

    // The label: the rows, then the columns of those rows, that are mostly not plastic.
    const auto label_pixel = [&](int x, int y) {
        const std::uint8_t* p = At(im, x, y);
        return p[3] > 200 && Distance(p, plastic) > 50;
    };
    std::vector<bool> rows(static_cast<std::size_t>(im.height));
    for (int y = 0; y < im.height; ++y) {
        int n = 0;
        for (int x = 0; x < im.width; ++x) {
            n += label_pixel(x, y) ? 1 : 0;
        }
        rows[static_cast<std::size_t>(y)] = n > im.width * 0.5f;
    }
    int top = 0, bottom = 0, left = 0, right = 0;
    if (LongestRun(rows, im.height / 4, top, bottom)) {
        std::vector<bool> columns(static_cast<std::size_t>(im.width));
        for (int x = 0; x < im.width; ++x) {
            int n = 0;
            for (int y = top; y <= bottom; ++y) {
                n += label_pixel(x, y) ? 1 : 0;
            }
            columns[static_cast<std::size_t>(x)] = n > (bottom - top + 1) * 0.6f;
        }
        if (LongestRun(columns, im.width / 4, left, right)) {
            const float w = static_cast<float>(im.width), h = static_cast<float>(im.height);
            const gfx::Rect label{left / w, top / h, (right + 1 - left) / w, (bottom + 1 - top) / h};
            // A label is a good part of the front, never all of it.
            if (label.w * label.h > 0.12f && label.w * label.h < 0.85f) {
                out.label = label;
            }
        }
    }
    if (opaque_share > 0.965f && (edge_uniformity < 0.55f || (out.label.w == 0.0f && out.aspect > 1.85f))) {
        out.label_only = true;
        out.label = {0, 0, 0, 0};
    }
    return out;
}

ShellChoice ClassifyCartShell(gfx::Color sampled, gfx::Color canonical, std::string_view system) {
    ShellChoice out;
    out.color = canonical;
    out.translucent = canonical.a < 250;

    const auto chroma = [](gfx::Color c) -> int {
        return std::max({c.r, c.g, c.b}) - std::min({c.r, c.g, c.b});
    };
    const auto luma = [](gfx::Color c) -> float {
        return 0.299f * c.r + 0.587f * c.g + 0.114f * c.b;
    };
    const int s_chroma = chroma(sampled);
    const int c_chroma = chroma(canonical);
    const float s_luma = luma(sampled);
    const float c_luma = luma(canonical);
    const int diff = std::max({std::abs(static_cast<int>(sampled.r) - canonical.r),
                               std::abs(static_cast<int>(sampled.g) - canonical.g),
                               std::abs(static_cast<int>(sampled.b) - canonical.b)});

    // Translucent consoles (GBC, WSC, PokeMini): keep translucency, tint only on distinct coloured shells.
    if (canonical.a < 250) {
        if (s_chroma >= 48 && diff >= 42) {
            out.custom = true;
            out.color = gfx::Color{sampled.r, sampled.g, sampled.b, canonical.a};
        }
        return out;
    }

    // Metallic gold shells (Zelda NES/N64, Pokémon Gold): warm golden hue with low blue channel.
    const bool is_gold = sampled.r >= 150 && sampled.g >= 112 && sampled.b <= 102 &&
                         static_cast<int>(sampled.r) > static_cast<int>(sampled.g) + 12 &&
                         static_cast<int>(sampled.g) > static_cast<int>(sampled.b) + 28 && c_chroma < 40;
    if (is_gold) {
        out.custom = true;
        out.metallic_gold = true;
        out.color = gfx::Color{static_cast<std::uint8_t>(std::min(255, static_cast<int>(sampled.r) + 14)),
                               static_cast<std::uint8_t>(std::min(255, static_cast<int>(sampled.g) + 8)),
                               static_cast<std::uint8_t>(std::max(0, static_cast<int>(sampled.b) - 8)), 255};
        return out;
    }

    // Saturated custom coloured plastic (Pokémon Red/Blue/Yellow/Ruby/Sapphire/Emerald, DK64 Yellow, etc.).
    if (s_chroma >= 46 && diff >= 46) {
        out.custom = true;
        out.color = gfx::Color{sampled.r, sampled.g, sampled.b, 255};
        // Iconic translucent jewel-toned GBA carts (Ruby, Sapphire, Emerald).
        if (system == "gba" && s_chroma >= 85 && s_luma >= 45.0f && s_luma <= 165.0f) {
            out.translucent = true;
            out.color.a = 196;
        }
        return out;
    }

    // Distinct jet-black cart on a light/mid-grey console (e.g. Killer Instinct, Turok 2, black GB/N64).
    if (c_luma >= 110.0f && s_luma <= 58.0f && s_chroma <= 28) {
        out.custom = true;
        out.color = gfx::Color{34, 36, 40, 255};
        return out;
    }

    // Distinct bright white/light-grey cart on a dark charcoal console.
    if (c_luma <= 68.0f && s_luma >= 175.0f && s_chroma <= 28) {
        out.custom = true;
        out.color = gfx::Color{216, 218, 222, 255};
        return out;
    }

    return out;
}

GameRegion DetectRegion(std::string_view original_name) {
    // Parse parenthesised region tokens (No-Intro / Redump / GoodTools convention).
    auto ascii_lower = [](char c) -> char {
        return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + 32) : c;
    };
    std::string lower;
    lower.reserve(original_name.size());
    for (char c : original_name) {
        lower.push_back(ascii_lower(c));
    }

    bool seen_eu = false, seen_jp = false, seen_us = false;
    std::size_t pos = 0;
    while ((pos = lower.find('(', pos)) != std::string::npos) {
        const std::size_t end = lower.find(')', pos + 1);
        if (end == std::string::npos) {
            break;
        }
        const std::string_view group = std::string_view(lower).substr(pos + 1, end - pos - 1);
        pos = end + 1;
        // Split comma-separated tokens inside "(USA, Europe)" etc.
        std::size_t t0 = 0;
        while (t0 < group.size()) {
            const std::size_t comma = group.find(',', t0);
            std::string_view tok = group.substr(t0, comma == std::string_view::npos ? group.size() - t0 : comma - t0);
            while (!tok.empty() && tok.front() == ' ') {
                tok.remove_prefix(1);
            }
            while (!tok.empty() && tok.back() == ' ') {
                tok.remove_suffix(1);
            }
            if (tok == "usa" || tok == "us" || tok == "u" || tok == "ntsc-u" || tok == "canada") {
                seen_us = true;
            } else if (tok == "europe" || tok == "eu" || tok == "e" || tok == "pal" || tok == "uk" ||
                       tok == "united kingdom" || tok == "spain" || tok == "france" || tok == "germany" ||
                       tok == "italy" || tok == "netherlands" || tok == "sweden" || tok == "australia") {
                seen_eu = true;
            } else if (tok == "japan" || tok == "jp" || tok == "j" || tok == "ntsc-j") {
                seen_jp = true;
            }
            if (comma == std::string_view::npos) {
                break;
            }
            t0 = comma + 1;
        }
    }
    if (seen_us && !seen_eu && !seen_jp) {
        return GameRegion::Usa;
    }
    if (seen_eu && !seen_us) {
        return GameRegion::Europe;
    }
    if (seen_jp && !seen_us && !seen_eu) {
        return GameRegion::Japan;
    }
    if (seen_us) {
        return GameRegion::Usa;
    }
    return GameRegion::Default;
}

} // namespace den::app
