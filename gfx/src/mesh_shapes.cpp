// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "den/gfx/mesh_shapes.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace den::gfx {

namespace {

constexpr float PI = 3.14159265f;

struct Vec3 {
    float x = 0, y = 0, z = 0;
};

Vec2 Normalized(Vec2 v) {
    const float l = std::sqrt(v.x * v.x + v.y * v.y);
    return l > 1e-6f ? Vec2{v.x / l, v.y / l} : Vec2{0, 0};
}

Vec3 Normalized(Vec3 v) {
    const float l = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
    return l > 1e-6f ? Vec3{v.x / l, v.y / l, v.z / l} : Vec3{0, 0, 1};
}

// The outward normal of the edge from a to b of a counter-clockwise outline.
Vec2 EdgeNormal(Vec2 a, Vec2 b) {
    return Normalized(Vec2{b.y - a.y, a.x - b.x});
}

MeshVertex V(Vec3 p, Vec3 n, float u, float v, Part part, float ao = 1.0f) {
    return MeshVertex{p.x, p.y, p.z, n.x, n.y, n.z, u, v, static_cast<float>(part), ao};
}

void Corner(std::vector<Vec2>& out, float cx, float cy, float r, float from, float to, int segments) {
    if (r <= 0) {
        out.push_back({cx, cy});
        return;
    }
    for (int i = 0; i <= segments; ++i) {
        const float a = from + (to - from) * static_cast<float>(i) / segments;
        out.push_back({cx + std::cos(a) * r, cy + std::sin(a) * r});
    }
}

void ComputeEdgeAndVertexNormals(const std::vector<Vec2>& outline, std::vector<Vec2>& edge,
                                 std::vector<Vec2>& normal) {
    const std::size_t n = outline.size();
    edge.resize(n);
    normal.resize(n);
    for (std::size_t i = 0; i < n; ++i) {
        edge[i] = EdgeNormal(outline[i], outline[(i + 1) % n]);
    }
    for (std::size_t i = 0; i < n; ++i) {
        const Vec2 e0 = edge[(i + n - 1) % n], e1 = edge[i];
        normal[i] = Normalized(Vec2{e0.x + e1.x, e0.y + e1.y});
    }
}

std::vector<Vec2> InsetOutline(const std::vector<Vec2>& outline, const std::vector<Vec2>& edge,
                               const std::vector<Vec2>& normal, float amount) {
    const std::size_t n = outline.size();
    std::vector<Vec2> inner(n);
    for (std::size_t i = 0; i < n; ++i) {
        const float dot = std::max(0.45f, normal[i].x * edge[i].x + normal[i].y * edge[i].y);
        const float miter = amount / dot;
        inner[i] = Vec2{outline[i].x - normal[i].x * miter, outline[i].y - normal[i].y * miter};
    }
    return inner;
}

Vec2 Centroid(const std::vector<Vec2>& pts) {
    Vec2 mid;
    if (pts.empty()) {
        return mid;
    }
    const float inv = 1.0f / static_cast<float>(pts.size());
    for (const Vec2& p : pts) {
        mid.x += p.x * inv;
        mid.y += p.y * inv;
    }
    return mid;
}

} // namespace

std::vector<Vec2> RoundedOutline(float w, float h, float r_top, float r_bottom, float notch, int segments) {
    const float x = w * 0.5f, y = h * 0.5f;
    const float limit = std::min(x, y) * 0.95f;
    r_top = std::clamp(r_top, 0.0f, limit);
    r_bottom = std::clamp(r_bottom, 0.0f, limit);
    notch = std::clamp(notch, 0.0f, limit);
    std::vector<Vec2> points;
    Corner(points, x - r_bottom, -y + r_bottom, r_bottom, -PI * 0.5f, 0, segments);
    if (notch > 0) {
        points.push_back({x, y - notch});
        points.push_back({x - notch, y});
    } else {
        Corner(points, x - r_top, y - r_top, r_top, 0, PI * 0.5f, segments);
    }
    Corner(points, -x + r_top, y - r_top, r_top, PI * 0.5f, PI, segments);
    Corner(points, -x + r_bottom, -y + r_bottom, r_bottom, PI, PI * 1.5f, segments);
    return points;
}

std::vector<Vec2> ShoulderedOutline(float w, float h, float shoulder, float drop, float r_top, float r_bottom,
                                    float chamfer, int segments) {
    const float x = w * 0.5f, y = h * 0.5f;
    shoulder = std::clamp(shoulder, 0.0f, x * 0.45f);
    drop = std::clamp(drop, 0.0f, h * 0.45f);
    r_top = std::clamp(r_top, 0.0f, std::min(shoulder, x - shoulder) * 0.9f);
    r_bottom = std::clamp(r_bottom, 0.0f, std::min(x, y - drop) * 0.9f);
    chamfer = std::clamp(chamfer, 0.0f, std::min(shoulder, drop) * 0.9f);
    const float xs = x - shoulder, ys = y - drop;
    std::vector<Vec2> points;
    Corner(points, x - r_bottom, -y + r_bottom, r_bottom, -PI * 0.5f, 0, segments);
    Corner(points, x - r_top, ys - r_top, r_top, 0, PI * 0.5f, segments);
    points.push_back({xs + chamfer, ys});
    points.push_back({xs, ys + chamfer});
    Corner(points, xs - r_top, y - r_top, r_top, 0, PI * 0.5f, segments);
    Corner(points, -xs + r_top, y - r_top, r_top, PI * 0.5f, PI, segments);
    points.push_back({-xs, ys + chamfer});
    points.push_back({-xs - chamfer, ys});
    Corner(points, -x + r_top, ys - r_top, r_top, PI * 0.5f, PI, segments);
    Corner(points, -x + r_bottom, -y + r_bottom, r_bottom, PI, PI * 1.5f, segments);
    return points;
}

void AddSlab(std::vector<MeshVertex>& out, const std::vector<Vec2>& outline, float depth, float bevel,
             const SlabParts& parts, float cz, float cx, float cy, int steps) {
    const std::size_t n = outline.size();
    if (n < 3) {
        return;
    }
    bevel = std::clamp(bevel, 0.0f, depth * 0.49f);
    steps = bevel > 0 ? std::max(1, steps) : 0;
    float min_x = outline[0].x, max_x = min_x, min_y = outline[0].y, max_y = min_y;
    for (const Vec2& p : outline) {
        min_x = std::min(min_x, p.x);
        max_x = std::max(max_x, p.x);
        min_y = std::min(min_y, p.y);
        max_y = std::max(max_y, p.y);
    }
    const float bw = std::max(1e-6f, max_x - min_x), bh = std::max(1e-6f, max_y - min_y);
    std::vector<Vec2> edge, normal;
    ComputeEdgeAndVertexNormals(outline, edge, normal);
    std::vector<Vec2> inner(n);
    for (std::size_t i = 0; i < n; ++i) {
        const float miter = bevel / std::max(0.5f, normal[i].x * edge[i].x + normal[i].y * edge[i].y);
        inner[i] = Vec2{outline[i].x - normal[i].x * miter, outline[i].y - normal[i].y * miter};
    }
    float in_min_x = inner[0].x, in_max_x = in_min_x, in_min_y = inner[0].y, in_max_y = in_min_y;
    for (const Vec2& p : inner) {
        in_min_x = std::min(in_min_x, p.x);
        in_max_x = std::max(in_max_x, p.x);
        in_min_y = std::min(in_min_y, p.y);
        in_max_y = std::max(in_max_y, p.y);
    }
    const float in_bw = std::max(1e-6f, in_max_x - in_min_x), in_bh = std::max(1e-6f, in_max_y - in_min_y);

    struct Ring {
        float z, cos_t, sin_t;
    };
    std::vector<Ring> rings;
    const float half = depth * 0.5f - bevel;
    for (int k = steps; k >= 0; --k) {
        const float t = PI * 0.5f * static_cast<float>(k) / std::max(1, steps);
        rings.push_back({-half - bevel * std::sin(t), std::cos(t), -std::sin(t)});
    }
    for (int k = 0; k <= steps; ++k) {
        const float t = PI * 0.5f * static_cast<float>(k) / std::max(1, steps);
        rings.push_back({half + bevel * std::sin(t), std::cos(t), std::sin(t)});
    }
    std::vector<float> ring_s(rings.size(), 0.0f);
    for (std::size_t j = 1; j < rings.size(); ++j) {
        const float dr = bevel * (rings[j].cos_t - rings[j - 1].cos_t);
        const float dz = rings[j].z - rings[j - 1].z;
        ring_s[j] = ring_s[j - 1] + std::hypot(dr, dz);
    }
    const float total_s = ring_s.back() > 1e-6f ? ring_s.back() : 1.0f;
    for (float& s : ring_s) {
        s /= total_s;
    }
    const auto at = [&](const Ring& r, std::size_t i, Vec2 nrm) {
        const Vec2 p{inner[i].x + nrm.x * bevel * r.cos_t, inner[i].y + nrm.y * bevel * r.cos_t};
        const float lean = std::sqrt(std::max(0.0f, 1 - r.sin_t * r.sin_t));
        return std::pair{Vec3{cx + p.x, cy + p.y, cz + r.z}, Vec3{nrm.x * lean, nrm.y * lean, r.sin_t}};
    };
    const std::size_t wall = static_cast<std::size_t>(steps);
    for (std::size_t j = 0; j + 1 < rings.size(); ++j) {
        const bool is_wall = j == wall;
        const bool front_bevel = j > wall;
        for (std::size_t i = 0; i < n; ++i) {
            const std::size_t i1 = (i + 1) % n;
            const Vec2 na = is_wall ? edge[i] : normal[i], nb = is_wall ? edge[i] : normal[i1];
            const auto [a0, an0] = at(rings[j + 1], i, normal[i]);
            const auto [b0, bn0] = at(rings[j], i, normal[i]);
            const auto [b1, bn1] = at(rings[j], i1, normal[i1]);
            const auto [a1, an1] = at(rings[j + 1], i1, normal[i1]);
            const bool is_spine =
                (edge[i].x < -0.7f && parts.spine != Part::Shell) ||
                (edge[i].x > 0.7f && parts.side == Part::CartonSpine && parts.spine == Part::CartonSpine);
            const bool is_right_spine = edge[i].x > 0.7f && is_spine;
            const bool is_tb = std::fabs(edge[i].y) > 0.7f && parts.top_bottom != Part::Shell;
            Part part = parts.bevel;
            if (!front_bevel && !is_wall && part == Part::Photo) {
                part = Part::Shell;
            }
            float ua0 = 0, va0 = 0, ub0 = 0, vb0_v = 0, ub1 = 0, vb1_v = 0, ua1 = 0, va1 = 0;
            if (is_spine) {
                part = parts.spine;
                ua0 = ua1 = is_right_spine ? (1.0f - ring_s[j + 1]) : ring_s[j + 1];
                ub0 = ub1 = is_right_spine ? (1.0f - ring_s[j]) : ring_s[j];
                const auto spine_v = [&](const Vec3& p) {
                    return std::clamp((in_max_y - (p.y - cy)) / in_bh, 0.0f, 1.0f);
                };
                va0 = spine_v(a0);
                vb0_v = spine_v(b0);
                vb1_v = spine_v(b1);
                va1 = spine_v(a1);
            } else if (front_bevel && parts.front == Part::Photo && parts.bevel == Part::Photo) {
                part = Part::Photo;
                const auto photo_uv = [&](const Vec3& p) {
                    return std::pair{(p.x - cx - min_x) / bw, (max_y - (p.y - cy)) / bh};
                };
                const auto [pu0, pv0] = photo_uv(a0);
                const auto [pu1, pv1] = photo_uv(b0);
                const auto [pu2, pv2] = photo_uv(b1);
                const auto [pu3, pv3] = photo_uv(a1);
                ua0 = pu0; va0 = pv0;
                ub0 = pu1; vb0_v = pv1;
                ub1 = pu2; vb1_v = pv2;
                ua1 = pu3; va1 = pv3;
            } else if (is_wall) {
                part = edge[i].x < -0.7f ? parts.spine : (is_tb ? parts.top_bottom : parts.side);
                const float span = std::max(1e-6f, 2.0f * half);
                ua0 = ua1 = half > 0 ? (a0.z - cz + half) / span : 1.0f;
                ub0 = ub1 = half > 0 ? (b0.z - cz + half) / span : 0.0f;
                va0 = vb0_v = (max_y - (a0.y - cy)) / bh;
                va1 = vb1_v = (max_y - (a1.y - cy)) / bh;
            } else if (is_tb && parts.bevel == Part::Shell) {
                part = parts.top_bottom;
            }
            const Vec3 wn0 = is_wall ? Vec3{na.x, na.y, 0} : an0, wn1 = is_wall ? Vec3{nb.x, nb.y, 0} : an1;
            const Vec3 wb0 = is_wall ? Vec3{na.x, na.y, 0} : bn0, wb1 = is_wall ? Vec3{nb.x, nb.y, 0} : bn1;
            const float ao = is_wall ? parts.ao_wall : (front_bevel ? parts.ao_front : parts.ao_back);
            const MeshVertex va0_v = V(a0, wn0, ua0, va0, part, ao), vb0_mv = V(b0, wb0, ub0, vb0_v, part, ao);
            const MeshVertex vb1_mv = V(b1, wb1, ub1, vb1_v, part, ao), va1_mv = V(a1, wn1, ua1, va1, part, ao);
            out.insert(out.end(), {va0_v, vb0_mv, vb1_mv, va0_v, vb1_mv, va1_mv});
        }
    }
    const Vec2 mid = Centroid(inner);
    const bool photo_front = parts.front == Part::Photo;
    const auto front_uv = [&](Vec2 p) {
        return photo_front ? std::pair{(p.x - min_x) / bw, (max_y - p.y) / bh}
                           : std::pair{(p.x - in_min_x) / in_bw, (in_max_y - p.y) / in_bh};
    };
    const auto back_uv = [&](Vec2 p) { return std::pair{(p.x - in_min_x) / in_bw, (in_max_y - p.y) / in_bh}; };
    const float zf = cz + depth * 0.5f, zb = cz - depth * 0.5f;
    for (std::size_t i = 0; i < n; ++i) {
        const Vec2 p0 = inner[i], p1 = inner[(i + 1) % n];
        const auto [fmu, fmv] = front_uv(mid);
        const auto [fu0, fv0] = front_uv(p0);
        const auto [fu1, fv1] = front_uv(p1);
        out.insert(out.end(), {V({cx + mid.x, cy + mid.y, zf}, {0, 0, 1}, fmu, fmv, parts.front, parts.ao_front),
                               V({cx + p0.x, cy + p0.y, zf}, {0, 0, 1}, fu0, fv0, parts.front, parts.ao_front),
                               V({cx + p1.x, cy + p1.y, zf}, {0, 0, 1}, fu1, fv1, parts.front, parts.ao_front)});
        const auto [bmu, bmv] = back_uv(mid);
        const auto [bu0, bv0] = back_uv(p0);
        const auto [bu1, bv1] = back_uv(p1);
        out.insert(out.end(), {V({cx + mid.x, cy + mid.y, zb}, {0, 0, -1}, 1 - bmu, bmv, parts.back, parts.ao_back),
                               V({cx + p1.x, cy + p1.y, zb}, {0, 0, -1}, 1 - bu1, bv1, parts.back, parts.ao_back),
                               V({cx + p0.x, cy + p0.y, zb}, {0, 0, -1}, 1 - bu0, bv0, parts.back, parts.ao_back)});
    }
}

void AddRing(std::vector<MeshVertex>& out, float r_in, float r_out, float depth, Part top, Part back, float cz,
             int segments) {
    const float step = 2 * PI / static_cast<float>(segments);
    const float zt = cz + depth * 0.5f, zb = cz - depth * 0.5f;
    const auto uv = [&](float x, float y) { return std::pair{0.5f + x / (2 * r_out), 0.5f - y / (2 * r_out)}; };
    const Part rim_part = (top == Part::Clear || top == Part::DiscHub || top == Part::Smoke ||
                           top == Part::Frosted || top == Part::AcrylicEdge)
                              ? top
                              : Part::Shell;
    for (int i = 0; i < segments; ++i) {
        const float a0 = step * i, a1 = step * (i + 1);
        const float c0 = std::cos(a0), s0 = std::sin(a0), c1 = std::cos(a1), s1 = std::sin(a1);
        const Vec3 o0{c0 * r_out, s0 * r_out, 0}, o1{c1 * r_out, s1 * r_out, 0};
        const Vec3 i0{c0 * r_in, s0 * r_in, 0}, i1{c1 * r_in, s1 * r_in, 0};
        const auto face = [&](Vec3 p, float z, float nz, Part part) {
            const auto [u, v] = uv(p.x, p.y);
            return V({p.x, p.y, z}, {0, 0, nz}, u, v, part);
        };
        out.insert(out.end(), {face(o0, zt, 1, top), face(o1, zt, 1, top), face(i1, zt, 1, top),
                               face(o0, zt, 1, top), face(i1, zt, 1, top), face(i0, zt, 1, top)});
        out.insert(out.end(), {face(o0, zb, -1, back), face(i1, zb, -1, back), face(o1, zb, -1, back),
                               face(o0, zb, -1, back), face(i0, zb, -1, back), face(i1, zb, -1, back)});
        const Vec3 n0{c0, s0, 0}, n1{c1, s1, 0};
        const auto rim = [&](Vec3 p, float z, Vec3 nrm) { return V({p.x, p.y, z}, nrm, 0, 0, rim_part); };
        out.insert(out.end(), {rim(o0, zt, n0), rim(o0, zb, n0), rim(o1, zb, n1),
                               rim(o0, zt, n0), rim(o1, zb, n1), rim(o1, zt, n1)});
        const Vec3 m0{-c0, -s0, 0}, m1{-c1, -s1, 0};
        out.insert(out.end(), {rim(i0, zt, m0), rim(i1, zb, m1), rim(i0, zb, m0),
                               rim(i0, zt, m0), rim(i1, zt, m1), rim(i1, zb, m1)});
    }
}

void AddBeveledRing(std::vector<MeshVertex>& out, float r_in, float r_out, float depth, float bevel, Part top,
                    Part back, Part rim_part, float cz, int segments) {
    bevel = std::clamp(bevel, 0.0f, std::min(depth * 0.45f, (r_out - r_in) * 0.25f));
    const float step = 2.0f * PI / static_cast<float>(segments);
    const float zt = cz + depth * 0.5f, zb = cz - depth * 0.5f;
    const float zt_b = zt - bevel, zb_b = zb + bevel;
    const float ro_in = r_out - bevel, ri_out = r_in + bevel;
    const auto uv = [&](float x, float y) { return std::pair{0.5f + x / (2.0f * r_out), 0.5f - y / (2.0f * r_out)}; };
    const auto quad = [&](MeshVertex a, MeshVertex b, MeshVertex c, MeshVertex d) {
        out.insert(out.end(), {a, b, c, a, c, d});
    };
    constexpr float SQ = 0.70710678f;
    for (int i = 0; i < segments; ++i) {
        const float a0 = step * i, a1 = step * (i + 1);
        const float c0 = std::cos(a0), s0 = std::sin(a0), c1 = std::cos(a1), s1 = std::sin(a1);
        const auto pt = [&](float r, float z, float c, float s, Vec3 nrm, Part part, float ao = 1.0f) {
            const float px = c * r, py = s * r;
            const auto [u, v] = uv(px, py);
            return V({px, py, z}, nrm, u, v, part, ao);
        };
        // Top and bottom flat faces.
        quad(pt(ro_in, zt, c0, s0, {0, 0, 1}, top), pt(ro_in, zt, c1, s1, {0, 0, 1}, top),
             pt(ri_out, zt, c1, s1, {0, 0, 1}, top), pt(ri_out, zt, c0, s0, {0, 0, 1}, top));
        quad(pt(ro_in, zb, c0, s0, {0, 0, -1}, back), pt(ri_out, zb, c0, s0, {0, 0, -1}, back),
             pt(ri_out, zb, c1, s1, {0, 0, -1}, back), pt(ro_in, zb, c1, s1, {0, 0, -1}, back));
        // Outer bevel + vertical rim + lower bevel.
        quad(pt(ro_in, zt, c0, s0, {c0 * SQ, s0 * SQ, SQ}, rim_part),
             pt(r_out, zt_b, c0, s0, {c0 * SQ, s0 * SQ, SQ}, rim_part),
             pt(r_out, zt_b, c1, s1, {c1 * SQ, s1 * SQ, SQ}, rim_part),
             pt(ro_in, zt, c1, s1, {c1 * SQ, s1 * SQ, SQ}, rim_part));
        quad(pt(r_out, zt_b, c0, s0, {c0, s0, 0}, rim_part), pt(r_out, zb_b, c0, s0, {c0, s0, 0}, rim_part),
             pt(r_out, zb_b, c1, s1, {c1, s1, 0}, rim_part), pt(r_out, zt_b, c1, s1, {c1, s1, 0}, rim_part));
        quad(pt(r_out, zb_b, c0, s0, {c0 * SQ, s0 * SQ, -SQ}, rim_part),
             pt(ro_in, zb, c0, s0, {c0 * SQ, s0 * SQ, -SQ}, rim_part),
             pt(ro_in, zb, c1, s1, {c1 * SQ, s1 * SQ, -SQ}, rim_part),
             pt(r_out, zb_b, c1, s1, {c1 * SQ, s1 * SQ, -SQ}, rim_part));
        // Inner bevel + inner rim + lower bevel.
        if (r_in > 1e-4f) {
            quad(pt(ri_out, zt, c0, s0, {-c0 * SQ, -s0 * SQ, SQ}, rim_part),
                 pt(ri_out, zt, c1, s1, {-c1 * SQ, -s1 * SQ, SQ}, rim_part),
                 pt(r_in, zt_b, c1, s1, {-c1 * SQ, -s1 * SQ, SQ}, rim_part),
                 pt(r_in, zt_b, c0, s0, {-c0 * SQ, -s0 * SQ, SQ}, rim_part));
            quad(pt(r_in, zt_b, c0, s0, {-c0, -s0, 0}, rim_part),
                 pt(r_in, zt_b, c1, s1, {-c1, -s1, 0}, rim_part),
                 pt(r_in, zb_b, c1, s1, {-c1, -s1, 0}, rim_part),
                 pt(r_in, zb_b, c0, s0, {-c0, -s0, 0}, rim_part));
            quad(pt(r_in, zb_b, c0, s0, {-c0 * SQ, -s0 * SQ, -SQ}, rim_part),
                 pt(r_in, zb_b, c1, s1, {-c1 * SQ, -s1 * SQ, -SQ}, rim_part),
                 pt(ri_out, zb, c1, s1, {-c1 * SQ, -s1 * SQ, -SQ}, rim_part),
                 pt(ri_out, zb, c0, s0, {-c0 * SQ, -s0 * SQ, -SQ}, rim_part));
        }
    }
}

void AddGroove(std::vector<MeshVertex>& out, const std::vector<Vec2>& outline, float width, float z, float cx,
               float cy, Part part, bool raised, float photo_width) {
    const std::size_t n = outline.size();
    if (n < 3 || width <= 0) {
        return;
    }
    std::vector<Vec2> edge, normal;
    ComputeEdgeAndVertexNormals(outline, edge, normal);
    std::vector<Vec2> inner(n);
    for (std::size_t i = 0; i < n; ++i) {
        const float miter = width / std::max(0.35f, normal[i].x * edge[i].x + normal[i].y * edge[i].y);
        inner[i] = Vec2{outline[i].x - normal[i].x * miter, outline[i].y - normal[i].y * miter};
    }
    const float lean = raised ? 0.72f : -0.72f, up = 0.69f;
    const float outer_ao = raised ? 0.78f : 0.96f;
    const float inner_ao = raised ? 0.98f : 0.72f;
    for (std::size_t i = 0; i < n; ++i) {
        const std::size_t j = (i + 1) % n;
        const Vec3 nrm{edge[i].x * lean, edge[i].y * lean, up};
        const auto at = [&](Vec2 p, float ao) {
            const float u = photo_width > 0 ? (cx + p.x) / photo_width + 0.5f : 0.0f;
            const float v = photo_width > 0 ? 0.5f - (cy + p.y) : 0.0f;
            return V({cx + p.x, cy + p.y, z}, nrm, u, v, part, ao);
        };
        out.insert(out.end(), {at(outline[i], outer_ao), at(outline[j], outer_ao), at(inner[j], inner_ao),
                               at(outline[i], outer_ao), at(inner[j], inner_ao), at(inner[i], inner_ao)});
    }
}

void AddExtrudedRib(std::vector<MeshVertex>& out, const std::vector<Vec2>& outline, float height, float bevel,
                    Part part, float z_base, float cx, float cy, float base_ao, float photo_width) {
    const std::size_t n = outline.size();
    if (n < 3 || std::fabs(height) < 1e-5f) {
        return;
    }
    const float dir = height > 0 ? 1.0f : -1.0f;
    const float abs_h = std::fabs(height);
    bevel = std::clamp(bevel, 0.0f, abs_h * 0.75f);
    std::vector<Vec2> edge, normal;
    ComputeEdgeAndVertexNormals(outline, edge, normal);
    const std::vector<Vec2> top_ring = InsetOutline(outline, edge, normal, bevel);
    const float z_mid = z_base + dir * (abs_h - bevel);
    const float z_top = z_base + dir * abs_h;

    const auto uv_of = [&](float x, float y, float def_u = 0.0f, float def_v = 0.0f) {
        if (photo_width > 0.0f) {
            return std::pair{x / photo_width + 0.5f, 0.5f - y};
        }
        return std::pair{def_u, def_v};
    };
    const auto mk = [&](float x, float y, float z, Vec3 nrm, float ao, float def_u = 0.0f, float def_v = 0.0f) {
        const auto [u, v] = uv_of(x, y, def_u, def_v);
        return V({x, y, z}, nrm, u, v, part, ao);
    };

    const auto emit_quad = [&](MeshVertex a, MeshVertex b, MeshVertex c, MeshVertex d) {
        if (dir > 0) {
            out.insert(out.end(), {a, b, c, a, c, d});
        } else {
            out.insert(out.end(), {a, c, b, a, d, c});
        }
    };

    for (std::size_t i = 0; i < n; ++i) {
        const std::size_t j = (i + 1) % n;
        const Vec3 wn{edge[i].x, edge[i].y, 0};
        const Vec3 bn0 = Normalized({normal[i].x * 0.72f, normal[i].y * 0.72f, dir * 0.69f});
        const Vec3 bn1 = Normalized({normal[j].x * 0.72f, normal[j].y * 0.72f, dir * 0.69f});
        if (abs_h > bevel + 1e-5f) {
            emit_quad(mk(cx + outline[i].x, cy + outline[i].y, z_mid, wn, 0.94f),
                      mk(cx + outline[i].x, cy + outline[i].y, z_base, wn, base_ao),
                      mk(cx + outline[j].x, cy + outline[j].y, z_base, wn, base_ao),
                      mk(cx + outline[j].x, cy + outline[j].y, z_mid, wn, 0.94f));
        }
        const float b_ao = abs_h > bevel + 1e-5f ? 0.95f : base_ao;
        emit_quad(mk(cx + top_ring[i].x, cy + top_ring[i].y, z_top, bn0, 1.0f),
                  mk(cx + outline[i].x, cy + outline[i].y, z_mid, bn0, b_ao),
                  mk(cx + outline[j].x, cy + outline[j].y, z_mid, bn1, b_ao),
                  mk(cx + top_ring[j].x, cy + top_ring[j].y, z_top, bn1, 1.0f));
    }
    const Vec2 mid = Centroid(top_ring);
    for (std::size_t i = 0; i < n; ++i) {
        const Vec2 p0 = top_ring[i], p1 = top_ring[(i + 1) % n];
        const MeshVertex vm = mk(cx + mid.x, cy + mid.y, z_top, {0, 0, dir}, 1.0f, 0.5f, 0.5f);
        const MeshVertex v0 = mk(cx + p0.x, cy + p0.y, z_top, {0, 0, dir}, 1.0f);
        const MeshVertex v1 = mk(cx + p1.x, cy + p1.y, z_top, {0, 0, dir}, 1.0f);
        if (dir > 0) {
            out.insert(out.end(), {vm, v0, v1});
        } else {
            out.insert(out.end(), {vm, v1, v0});
        }
    }
}

void AddRecessPocket(std::vector<MeshVertex>& out, const std::vector<Vec2>& outline, float rim_h, float wall_w,
                     Part wall_part, Part floor_part, float z_base, float cx, float cy, float floor_ao,
                     bool facing_back) {
    const std::size_t n = outline.size();
    if (n < 3 || wall_w <= 0) {
        return;
    }
    const float dir = facing_back ? -1.0f : 1.0f;
    std::vector<Vec2> edge, normal;
    ComputeEdgeAndVertexNormals(outline, edge, normal);
    const std::vector<Vec2> crest = InsetOutline(outline, edge, normal, wall_w * 0.25f);
    const std::vector<Vec2> floor = InsetOutline(outline, edge, normal, wall_w);
    const float z_outer = z_base;
    const float z_crest = z_base + dir * rim_h;
    const float z_floor = z_base + dir * (rim_h * 0.16f);

    const auto emit_quad = [&](MeshVertex a, MeshVertex b, MeshVertex c, MeshVertex d) {
        if (dir > 0) {
            out.insert(out.end(), {a, b, c, a, c, d});
        } else {
            out.insert(out.end(), {a, c, b, a, d, c});
        }
    };

    for (std::size_t i = 0; i < n; ++i) {
        const std::size_t j = (i + 1) % n;
        // Subtle outer bevel rising from z_base to the pocket lip.
        const Vec3 n_out = Normalized({edge[i].x * 0.35f, edge[i].y * 0.35f, dir * 0.93f});
        emit_quad(V({cx + outline[i].x, cy + outline[i].y, z_outer}, n_out, 0, 0, wall_part, 0.94f),
                  V({cx + outline[j].x, cy + outline[j].y, z_outer}, n_out, 0, 0, wall_part, 0.94f),
                  V({cx + crest[j].x, cy + crest[j].y, z_crest}, n_out, 0, 0, wall_part, 1.0f),
                  V({cx + crest[i].x, cy + crest[i].y, z_crest}, n_out, 0, 0, wall_part, 1.0f));
        // Steep inward wall dropping from the lip into the recessed cavity with strong AO.
        const Vec3 n_in = Normalized({-edge[i].x * 0.85f, -edge[i].y * 0.85f, dir * 0.52f});
        emit_quad(V({cx + crest[i].x, cy + crest[i].y, z_crest}, n_in, 0, 0, wall_part, 0.96f),
                  V({cx + crest[j].x, cy + crest[j].y, z_crest}, n_in, 0, 0, wall_part, 0.96f),
                  V({cx + floor[j].x, cy + floor[j].y, z_floor}, n_in, 0, 0, wall_part, floor_ao * 0.88f),
                  V({cx + floor[i].x, cy + floor[i].y, z_floor}, n_in, 0, 0, wall_part, floor_ao * 0.88f));
    }
    const Vec2 mid = Centroid(floor);
    const float mid_ao = std::min(1.0f, floor_ao + 0.14f);
    for (std::size_t i = 0; i < n; ++i) {
        const Vec2 p0 = floor[i], p1 = floor[(i + 1) % n];
        const MeshVertex vm = V({cx + mid.x, cy + mid.y, z_floor}, {0, 0, dir}, 0.5f, 0.5f, floor_part, mid_ao);
        const MeshVertex v0 = V({cx + p0.x, cy + p0.y, z_floor}, {0, 0, dir}, 0, 0, floor_part, floor_ao);
        const MeshVertex v1 = V({cx + p1.x, cy + p1.y, z_floor}, {0, 0, dir}, 0, 0, floor_part, floor_ao);
        if (dir > 0) {
            out.insert(out.end(), {vm, v0, v1});
        } else {
            out.insert(out.end(), {vm, v1, v0});
        }
    }
}

void AddWindowFrame(std::vector<MeshVertex>& out, const std::vector<Vec2>& outer, const std::vector<Vec2>& inner,
                    float depth, float bevel, Part outer_part, Part inner_part, float cz, float cx, float cy,
                    float inner_ao) {
    const std::size_t n = outer.size();
    if (n < 3 || inner.size() != n || depth <= 0) {
        return;
    }
    bevel = std::clamp(bevel, 0.0f, depth * 0.4f);
    std::vector<Vec2> o_edge, o_norm, i_edge, i_norm;
    ComputeEdgeAndVertexNormals(outer, o_edge, o_norm);
    ComputeEdgeAndVertexNormals(inner, i_edge, i_norm);
    const std::vector<Vec2> o_face = InsetOutline(outer, o_edge, o_norm, bevel);
    const float zf = cz + depth * 0.5f, zb = cz - depth * 0.5f;
    const float zf_b = zf - bevel, zb_b = zb + bevel;
    const auto quad = [&](MeshVertex a, MeshVertex b, MeshVertex c, MeshVertex d) {
        out.insert(out.end(), {a, b, c, a, c, d});
    };
    constexpr float SQ = 0.70710678f;
    for (std::size_t i = 0; i < n; ++i) {
        const std::size_t j = (i + 1) % n;
        // Front face strip (outer bevel inner edge -> inner opening).
        quad(V({cx + o_face[i].x, cy + o_face[i].y, zf}, {0, 0, 1}, 0, 0, outer_part, 1.0f),
             V({cx + o_face[j].x, cy + o_face[j].y, zf}, {0, 0, 1}, 0, 0, outer_part, 1.0f),
             V({cx + inner[j].x, cy + inner[j].y, zf}, {0, 0, 1}, 0, 0, outer_part, 0.94f),
             V({cx + inner[i].x, cy + inner[i].y, zf}, {0, 0, 1}, 0, 0, outer_part, 0.94f));
        // Back face strip.
        quad(V({cx + o_face[i].x, cy + o_face[i].y, zb}, {0, 0, -1}, 0, 0, outer_part, 0.96f),
             V({cx + inner[i].x, cy + inner[i].y, zb}, {0, 0, -1}, 0, 0, outer_part, 0.88f),
             V({cx + inner[j].x, cy + inner[j].y, zb}, {0, 0, -1}, 0, 0, outer_part, 0.88f),
             V({cx + o_face[j].x, cy + o_face[j].y, zb}, {0, 0, -1}, 0, 0, outer_part, 0.96f));
        // Outer front bevel, vertical outer wall, and back bevel.
        const Vec3 obf0{o_norm[i].x * SQ, o_norm[i].y * SQ, SQ};
        const Vec3 obf1{o_norm[j].x * SQ, o_norm[j].y * SQ, SQ};
        quad(V({cx + o_face[i].x, cy + o_face[i].y, zf}, obf0, 0, 0, outer_part, 1.0f),
             V({cx + outer[i].x, cy + outer[i].y, zf_b}, obf0, 0, 0, outer_part, 1.0f),
             V({cx + outer[j].x, cy + outer[j].y, zf_b}, obf1, 0, 0, outer_part, 1.0f),
             V({cx + o_face[j].x, cy + o_face[j].y, zf}, obf1, 0, 0, outer_part, 1.0f));
        const Vec3 ow{o_edge[i].x, o_edge[i].y, 0};
        quad(V({cx + outer[i].x, cy + outer[i].y, zf_b}, ow, 0, 0, outer_part, 0.98f),
             V({cx + outer[i].x, cy + outer[i].y, zb_b}, ow, 0, 0, outer_part, 0.98f),
             V({cx + outer[j].x, cy + outer[j].y, zb_b}, ow, 0, 0, outer_part, 0.98f),
             V({cx + outer[j].x, cy + outer[j].y, zf_b}, ow, 0, 0, outer_part, 0.98f));
        const Vec3 obb0{o_norm[i].x * SQ, o_norm[i].y * SQ, -SQ};
        const Vec3 obb1{o_norm[j].x * SQ, o_norm[j].y * SQ, -SQ};
        quad(V({cx + outer[i].x, cy + outer[i].y, zb_b}, obb0, 0, 0, outer_part, 0.96f),
             V({cx + o_face[i].x, cy + o_face[i].y, zb}, obb0, 0, 0, outer_part, 0.96f),
             V({cx + o_face[j].x, cy + o_face[j].y, zb}, obb1, 0, 0, outer_part, 0.96f),
             V({cx + outer[j].x, cy + outer[j].y, zb_b}, obb1, 0, 0, outer_part, 0.96f));
        // Inner wall (faces inward toward the recess, dark cavity AO at back seam).
        const Vec3 iw{-i_edge[i].x, -i_edge[i].y, 0};
        quad(V({cx + inner[i].x, cy + inner[i].y, zf}, iw, 0, 0, inner_part, 0.90f),
             V({cx + inner[j].x, cy + inner[j].y, zf}, iw, 0, 0, inner_part, 0.90f),
             V({cx + inner[j].x, cy + inner[j].y, zb}, iw, 0, 0, inner_part, inner_ao),
             V({cx + inner[i].x, cy + inner[i].y, zb}, iw, 0, 0, inner_part, inner_ao));
    }
}

void AddSeamRing(std::vector<MeshVertex>& out, const std::vector<Vec2>& outline, float half_width, float outset,
                 float z_center, Part part, float cx, float cy, float seam_ao) {
    const std::size_t n = outline.size();
    if (n < 3 || half_width <= 0) {
        return;
    }
    std::vector<Vec2> edge, normal;
    ComputeEdgeAndVertexNormals(outline, edge, normal);
    const float z0 = z_center - half_width, z1 = z_center + half_width;
    for (std::size_t i = 0; i < n; ++i) {
        const std::size_t j = (i + 1) % n;
        const Vec2 p0{outline[i].x + normal[i].x * outset, outline[i].y + normal[i].y * outset};
        const Vec2 p1{outline[j].x + normal[j].x * outset, outline[j].y + normal[j].y * outset};
        const Vec3 wn{edge[i].x, edge[i].y, 0};
        const MeshVertex a = V({cx + p0.x, cy + p0.y, z1}, wn, 0, 0, part, seam_ao);
        const MeshVertex b = V({cx + p0.x, cy + p0.y, z0}, wn, 0, 0, part, seam_ao);
        const MeshVertex c = V({cx + p1.x, cy + p1.y, z0}, wn, 0, 0, part, seam_ao);
        const MeshVertex d = V({cx + p1.x, cy + p1.y, z1}, wn, 0, 0, part, seam_ao);
        out.insert(out.end(), {a, b, c, a, c, d});
    }
}

void AddDomedCap(std::vector<MeshVertex>& out, const std::vector<Vec2>& outline, float dome_h, Part part,
                 float z_base, float cx, float cy, float base_ao, int rings, float photo_width) {
    const std::size_t n = outline.size();
    if (n < 3 || std::fabs(dome_h) < 1e-5f) {
        return;
    }
    rings = std::max(2, rings);
    const float dir = dome_h > 0 ? 1.0f : -1.0f;
    const float abs_h = std::fabs(dome_h);
    const Vec2 mid = Centroid(outline);
    std::vector<Vec2> edge, normal;
    ComputeEdgeAndVertexNormals(outline, edge, normal);

    const auto mk = [&](Vec3 p, Vec3 nrm, float ao, float def_u = 0.0f, float def_v = 0.0f) {
        const float u = photo_width > 0.0f ? p.x / photo_width + 0.5f : def_u;
        const float v = photo_width > 0.0f ? 0.5f - p.y : def_v;
        return V(p, nrm, u, v, part, ao);
    };

    const auto ring_pt = [&](std::size_t i, int r) -> std::pair<Vec3, Vec3> {
        const float t = static_cast<float>(r) / static_cast<float>(rings); // 0 at outer edge, 1 at center
        const float phi = t * PI * 0.5f;
        const float radial = std::cos(phi);
        const float lift = std::sin(phi);
        const float px = mid.x + (outline[i].x - mid.x) * radial;
        const float py = mid.y + (outline[i].y - mid.y) * radial;
        const float pz = z_base + dir * abs_h * lift;
        const float slope = std::cos(phi) * 0.58f;
        const Vec3 nrm = Normalized({normal[i].x * slope, normal[i].y * slope, dir * (0.42f + 0.58f * lift)});
        return {{cx + px, cy + py, pz}, nrm};
    };

    for (int r = 0; r < rings - 1; ++r) {
        const float ao0 = r == 0 ? base_ao : 0.96f;
        const float ao1 = 1.0f;
        for (std::size_t i = 0; i < n; ++i) {
            const std::size_t j = (i + 1) % n;
            const auto [p00, n00] = ring_pt(i, r);
            const auto [p10, n10] = ring_pt(j, r);
            const auto [p11, n11] = ring_pt(j, r + 1);
            const auto [p01, n01] = ring_pt(i, r + 1);
            const MeshVertex a = mk(p00, n00, ao0);
            const MeshVertex b = mk(p10, n10, ao0);
            const MeshVertex c = mk(p11, n11, ao1);
            const MeshVertex d = mk(p01, n01, ao1);
            if (dir > 0) {
                out.insert(out.end(), {a, b, c, a, c, d});
            } else {
                out.insert(out.end(), {a, c, b, a, d, c});
            }
        }
    }
    const MeshVertex apex = mk({cx + mid.x, cy + mid.y, z_base + dir * abs_h}, {0, 0, dir}, 1.0f, 0.5f, 0.5f);
    for (std::size_t i = 0; i < n; ++i) {
        const std::size_t j = (i + 1) % n;
        const auto [p0, n0] = ring_pt(i, rings - 1);
        const auto [p1, n1] = ring_pt(j, rings - 1);
        const MeshVertex v0 = mk(p0, n0, 1.0f);
        const MeshVertex v1 = mk(p1, n1, 1.0f);
        if (dir > 0) {
            out.insert(out.end(), {apex, v0, v1});
        } else {
            out.insert(out.end(), {apex, v1, v0});
        }
    }
}

void AddBox(std::vector<MeshVertex>& out, float w, float h, float d, Part part, float cx, float cy, float cz,
            float ao) {
    SlabParts parts{part, part, part, part, part, part, ao, ao, ao};
    AddSlab(out, RoundedOutline(w, h, 0, 0), d, 0, parts, cz, cx, cy, 0);
}

} // namespace den::gfx
