// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// GLSL 330 core / GLSL 300 es shaders for Renderer3D: linear-space studio PBR with GGX,
// clearcoat, procedural overhead softbox & console-tinted rim reflections, resolution-safe
// micro-grain (ABS plastic, satin cardstock, soft vinyl wave), anisotropic optical disc
// diffraction, analytical cartridge-on-box cast shadow, and progressive reflection blur.

#pragma once

namespace den::gfx::mesh_shaders {

inline constexpr const char* VERTEX = R"(
in vec3 a_pos;
in vec3 a_normal;
in vec2 a_uv;
in float a_part;
in float a_ao;
uniform mat4 u_view_proj;
uniform mat4 u_model;
uniform mat4 u_world;
uniform mat4 u_rot;
out vec3 v_n;
out vec3 v_world;
out vec3 v_local;
out vec2 v_uv;
out float v_part;
out float v_ao;
void main() {
    v_n = (u_rot * vec4(a_normal, 0.0)).xyz;
    v_world = (u_world * vec4(a_pos, 1.0)).xyz;
    v_local = a_pos;
    v_uv = a_uv;
    v_part = a_part;
    v_ao = a_ao;
    gl_Position = u_view_proj * u_model * vec4(a_pos, 1.0);
}
)";

inline constexpr const char* FRAGMENT_HEAD = R"(
in vec3 v_n;
in vec3 v_world;
in vec3 v_local;
in vec2 v_uv;
in float v_part;
in float v_ao;
uniform mat4 u_rot;
uniform vec3 u_cam_pos;
uniform vec4 u_shell;
uniform vec4 u_label;
uniform vec4 u_spine;
uniform float u_light;
uniform int u_has_tex;
uniform int u_clear;
uniform sampler2D u_tex;
uniform sampler2D u_back_art;
uniform sampler2D u_spine_art;
uniform sampler2D u_cart_art;
uniform sampler2D u_disc_art;
uniform sampler2D u_sticker_art;
uniform int u_arts;
uniform vec4 u_cart_uv;
uniform vec4 u_sticker;
uniform float u_boot;
uniform int u_foil;
uniform vec4 u_env;
uniform int u_metallic;
uniform vec4 u_photo_label;
uniform vec4 u_cast_shadow;
uniform float u_cast_strength;
out vec4 o_color;

const float PI = 3.14159265;

vec3 to_lin(vec3 c) { return pow(max(c, vec3(0.0)), vec3(2.2)); }
vec3 to_srgb(vec3 c) { return pow(max(c, vec3(0.0)), vec3(1.0 / 2.2)); }

// Smooth value noise (band-limited via fwidth fade so surfaces never shimmer).
float hash21(vec2 p) {
    p = fract(p * vec2(123.34, 456.21));
    p += dot(p, p + 45.32);
    return fract(p.x * p.y);
}
float vnoise(vec2 p) {
    vec2 i = floor(p);
    vec2 f = fract(p);
    f = f * f * (3.0 - 2.0 * f);
    float a = hash21(i);
    float b = hash21(i + vec2(1.0, 0.0));
    float c = hash21(i + vec2(0.0, 1.0));
    float d = hash21(i + vec2(1.0, 1.0));
    return mix(mix(a, b, f.x), mix(c, d, f.x), f.y);
}
vec2 noise_grad(vec2 p) {
    float e = 0.25;
    float n0 = vnoise(p);
    return vec2(vnoise(p + vec2(e, 0.0)) - n0, vnoise(p + vec2(0.0, e)) - n0);
}

vec4 cover_sample(vec4 r) {
    return texture(u_tex, r.xy + clamp(v_uv, 0.0, 1.0) * r.zw);
}
bool has_art(int bit) {
    return (u_arts / bit) % 2 == 1;
}

float D_GGX(float NoH, float a) {
    float a2 = a * a;
    float d = (NoH * a2 - NoH) * NoH + 1.0;
    return a2 / max(PI * d * d, 1e-5);
}
float V_Smith(float NoV, float NoL, float a) {
    float a2 = a * a;
    float gv = NoL * sqrt(NoV * NoV * (1.0 - a2) + a2);
    float gl = NoV * sqrt(NoL * NoL * (1.0 - a2) + a2);
    return 0.5 / max(gv + gl, 1e-4);
}
float pow5(float x) {
    float c = clamp(x, 0.0, 1.0);
    float c2 = c * c;
    return c2 * c2 * c;
}
vec3 F_Schlick(float VoH, vec3 f0) {
    return f0 + (vec3(1.0) - f0) * pow5(1.0 - VoH);
}

// Procedural studio photography dome: neutral overhead softbox + console-tinted fill & rim.
vec3 studio_env(vec3 r, float rough, vec3 env_tint, float env_k) {
    float up = r.y * 0.5 + 0.5;
    vec3 floor_c = mix(vec3(0.04, 0.045, 0.06), env_tint * 0.14, env_k);
    vec3 horizon_c = mix(vec3(0.14, 0.15, 0.19), env_tint * 0.42, env_k);
    vec3 sky_c = mix(vec3(0.24, 0.26, 0.30), env_tint * 0.35 + vec3(0.16), env_k * 0.5);
    vec3 col = r.y >= 0.0 ? mix(horizon_c, sky_c, pow(clamp(r.y, 0.0, 1.0), 0.7))
                          : mix(horizon_c, floor_c, pow(clamp(-r.y, 0.0, 1.0), 0.65));
    // Overhead studio softbox strip (front-upper-left), blurred smoothly by roughness.
    vec3 sb_dir = normalize(vec3(-0.28, 0.64, 0.72));
    float sb_w = mix(0.06, 0.48, rough * rough);
    float sb = smoothstep(1.0 - sb_w * 2.2, 1.0 - sb_w * 0.35, dot(r, sb_dir));
    // Secondary elongated overhead specular strip so glossy sleeves get a crisp product catchlight.
    float sy = (r.y - 0.52) / mix(0.11, 0.42, rough);
    float sx = (r.x + 0.16) / mix(0.28, 0.75, rough);
    float strip_y = exp(-(sy * sy));
    float strip_x = exp(-(sx * sx));
    float strip = strip_y * strip_x * smoothstep(-0.1, 0.35, r.z);
    col += vec3(1.0, 0.99, 0.97) * (sb * mix(1.45, 0.35, rough) + strip * mix(0.85, 0.20, rough));
    // Cool-tinted right reflector card.
    vec3 card_dir = normalize(vec3(0.76, 0.18, 0.62));
    float card = smoothstep(0.55 - rough * 0.35, 0.96, dot(r, card_dir));
    vec3 card_col = mix(vec3(0.75, 0.82, 0.95), env_tint * 1.15 + vec3(0.25), env_k);
    col += card_col * card * mix(0.55, 0.18, rough);
    // Back-upper rim strip to separate dark cartridges/cases from dark shelf backgrounds.
    vec3 rim_dir = normalize(vec3(0.32, 0.42, -0.85));
    float rim_spot = smoothstep(0.45 - rough * 0.25, 0.95, dot(r, rim_dir));
    col += mix(vec3(0.85, 0.90, 1.0), env_tint * 1.3 + vec3(0.2), env_k) * rim_spot * mix(0.65, 0.22, rough);
    return col;
}

// Soft rounded-box cast shadow in box front UV (0..1) from a cartridge standing in front.
float cast_shadow_factor(vec2 uv) {
    if (u_cast_shadow.z <= 0.0 || u_cast_strength <= 0.0) return 1.0;
    vec2 center = u_cast_shadow.xy + u_cast_shadow.zw * 0.5;
    vec2 half_sz = u_cast_shadow.zw * 0.5;
    vec2 q = abs(uv - center) - half_sz;
    float dist = length(max(q, vec2(0.0))) + min(max(q.x, q.y), 0.0);
    float s = 1.0 - smoothstep(-0.025, 0.085, dist);
    return 1.0 - s * u_cast_strength;
}

// Exact linear below 0.72 so box/label art stays color-true; C1 photographic highlight rolloff above.
vec3 tonemap(vec3 c) {
    vec3 knee = max(c - vec3(0.72), vec3(0.0));
    return min(c, vec3(0.72)) + 0.28 * (knee / (knee + vec3(0.28)));
}

void main() {
    vec3 n = normalize(v_n);
    if (!gl_FrontFacing) n = -n;
    vec3 v = normalize(u_cam_pos - v_world);
    vec3 env_tint = to_lin(u_env.rgb);
    float env_k = u_env.a;

    // Band-limit micro-surface detail so it never shimmers on small or steep side objects.
    float fw_local = length(fwidth(v_local.xy));
    float micro_fade = 1.0 - smoothstep(0.0025, 0.018, fw_local);
    float fw_uv = length(fwidth(v_uv));
    float uv_fade = 1.0 - smoothstep(0.002, 0.016, fw_uv);

    int part = int(v_part + 0.5);
    vec3 base_srgb = u_shell.rgb;
    float alpha = 1.0;
    float roughness = 0.44;
    float metallic = 0.0;
    float clearcoat = 0.0;
    float cc_rough = 0.12;
    float diffuse_k = 1.0;
    float ao = clamp(v_ao, 0.25, 1.0);
    float shadow_mul = 1.0;
    bool is_disc_data = false;
    int disc_kind = 0; // 0 silver, 1 dark PS1, 2 blue PS2, 3 dvd
    bool glass_edge = false;
    bool frosted = false;
    bool smoke_thick = false;

    if (part == 0) {
        // Bead-blasted injection-moulded ABS plastic (or metallic gold shell).
        vec2 g = noise_grad(v_local.xy * 115.0 + v_local.z * 80.0);
        vec3 t1 = normalize(abs(n.y) < 0.9 ? cross(vec3(0.0, 1.0, 0.0), n) : cross(vec3(1.0, 0.0, 0.0), n));
        vec3 t2 = cross(n, t1);
        n = normalize(n + (t1 * g.x + t2 * g.y) * (0.075 * micro_fade));
        float speck = vnoise(v_local.xy * 140.0 + v_local.z * 90.0) - 0.5;
        roughness = clamp(0.45 + speck * 0.09 * micro_fade, 0.30, 0.62);
        if (u_metallic == 1) {
            metallic = 0.78;
            roughness = clamp(0.28 + speck * 0.10 * micro_fade, 0.16, 0.42);
            clearcoat = 0.55;
            cc_rough = 0.10;
        } else if (u_metallic == 2) {
            roughness = clamp(0.22 + speck * 0.04 * micro_fade, 0.16, 0.30);
            clearcoat = 0.85;
            cc_rough = 0.07;
        }
    } else if (part == 1) {
        // Semi-gloss laminated cartridge sticker or booklet cover.
        base_srgb = u_has_tex == 1 ? cover_sample(u_label).rgb : vec3(0.92);
        roughness = 0.32;
        clearcoat = 0.35;
        cc_rough = 0.16;
    } else if (part == 2) {
        // Printed spine under clear vinyl keep-case film.
        base_srgb = has_art(2) ? texture(u_spine_art, clamp(v_uv, 0.0, 1.0)).rgb * 0.97
                  : u_has_tex == 1 ? cover_sample(u_spine).rgb * 0.92 : u_shell.rgb;
        roughness = 0.24;
        clearcoat = 0.82;
        cc_rough = 0.08;
    } else if (part == 3) {
        // Optical disc printed label side with metallic mastering band and outer bevelled edge.
        float r = length(v_uv - 0.5) * 2.0;
        if (r > 0.978) {
            base_srgb = vec3(0.84, 0.87, 0.92);
            metallic = 0.35;
            roughness = 0.12;
            clearcoat = 0.9;
            cc_rough = 0.05;
        } else if (has_art(8)) {
            vec4 d = texture(u_disc_art, clamp(v_uv, 0.0, 1.0));
            float ring_tex = 0.025 * sin(r * 160.0) * uv_fade;
            vec3 mirror = vec3(0.80, 0.82, 0.86) + vec3(ring_tex);
            base_srgb = mix(mirror, d.rgb, d.a);
            metallic = mix(0.88, 0.06, d.a);
            roughness = mix(0.14, 0.28, d.a);
            clearcoat = mix(0.5, 0.55, d.a);
            cc_rough = 0.10;
        } else if (r < 0.375) {
            float ring_line = smoothstep(0.014, 0.0, abs(r - 0.29)) * 0.08
                            + smoothstep(0.012, 0.0, abs(r - 0.355)) * 0.10;
            base_srgb = vec3(0.79, 0.81, 0.85) - vec3(ring_line);
            metallic = 0.90;
            roughness = 0.16;
            clearcoat = 0.45;
            cc_rough = 0.08;
        } else if (r < 0.405 || r > 0.955) {
            // Crisp metallic/silkscreen border framing the fallback cover art.
            base_srgb = vec3(0.86, 0.87, 0.90);
            metallic = 0.55;
            roughness = 0.22;
            clearcoat = 0.50;
            cc_rough = 0.10;
        } else {
            base_srgb = u_has_tex == 1 ? cover_sample(u_label).rgb : vec3(0.85);
            roughness = 0.26;
            clearcoat = 0.55;
            cc_rough = 0.11;
        }
    } else if (part == 4) {
        // Darker recessed shell / crevices / tray / IC package.
        base_srgb = u_shell.rgb * 0.36;
        roughness = 0.52;
    } else if (part == 5) {
        // Cover insert under clear vinyl keep-case sleeve: soft wave + glossy clearcoat.
        base_srgb = u_has_tex == 1 ? cover_sample(u_label).rgb : vec3(0.90);
        float wx = sin(v_uv.x * 11.0 + v_uv.y * 4.5) * 0.008;
        float wy = cos(v_uv.y * 9.0 - v_uv.x * 3.5) * 0.008;
        vec3 t1 = normalize(abs(n.y) < 0.9 ? cross(vec3(0.0, 1.0, 0.0), n) : cross(vec3(1.0, 0.0, 0.0), n));
        vec3 t2 = cross(n, t1);
        n = normalize(n + (t1 * wx + t2 * wy) * uv_fade);
        roughness = 0.28;
        clearcoat = 0.90;
        cc_rough = 0.065;
        shadow_mul = cast_shadow_factor(v_uv);
    } else if (part == 6) {
        // Gleaming gold edge-connector contacts.
        base_srgb = vec3(0.92, 0.73, 0.32);
        metallic = 0.95;
        roughness = 0.19;
    } else if (part == 7) {
        // Crystal clear plastic lid / outer vinyl film: near-zero diffuse scatter, pure specular.
        base_srgb = vec3(0.92, 0.95, 1.0);
        roughness = 0.06;
        clearcoat = 1.0;
        cc_rough = 0.04;
        diffuse_k = 0.05;
        alpha = 0.05;
    } else if (part == 8 || part == 23 || part == 24 || part == 25) {
        is_disc_data = true;
        disc_kind = part == 23 ? 1 : part == 24 ? 2 : part == 25 ? 3 : 0;
    } else if (part == 9) {
        base_srgb = vec3(0.94, 0.94, 0.91);
        roughness = 0.62;
    } else if (part == 10) {
        // Tinted translucent polycarbonate shell (GBC, WSC, Switch 2 red, PAL DC/DS).
        vec2 g = noise_grad(v_local.xy * 110.0);
        vec3 t1 = normalize(abs(n.y) < 0.9 ? cross(vec3(0.0, 1.0, 0.0), n) : cross(vec3(1.0, 0.0, 0.0), n));
        vec3 t2 = cross(n, t1);
        n = normalize(n + (t1 * g.x + t2 * g.y) * (0.035 * micro_fade));
        roughness = 0.16;
        clearcoat = 0.85;
        cc_rough = 0.06;
        diffuse_k = 0.65;
        alpha = u_shell.a;
        smoke_thick = true;
    } else if (part == 11) {
        // Detailed green circuit board with routed copper traces and gold vias.
        vec2 p = v_uv * vec2(44.0, 44.0);
        vec2 cell = fract(p);
        float trace_v = smoothstep(0.14, 0.08, abs(cell.x - 0.5)) * step(0.15, v_uv.y);
        float trace_h = smoothstep(0.12, 0.06, abs(fract(v_uv.y * 14.0) - 0.5)) * step(0.3, fract(v_uv.x * 7.0));
        float via = smoothstep(0.22, 0.12, length(cell - 0.5)) * step(0.68, hash21(floor(p)));
        float copper = clamp(trace_v * 0.55 + trace_h * 0.45, 0.0, 1.0);
        base_srgb = mix(vec3(0.08, 0.27, 0.12), vec3(0.22, 0.46, 0.20), copper);
        base_srgb = mix(base_srgb, vec3(0.84, 0.70, 0.30), via);
        metallic = via * 0.85;
        roughness = mix(0.32, 0.22, via);
        clearcoat = 0.45;
        cc_rough = 0.14;
    } else if (part == 12) {
        // Brushed steel: screws, coin battery, IC pins, UMD hub, foil label edge.
        base_srgb = vec3(0.80, 0.82, 0.85);
        metallic = 0.92;
        roughness = 0.26;
    } else if (part == 13) {
        // Case back: back_art under clear vinyl, else styled satin panel.
        if (has_art(1)) {
            base_srgb = texture(u_back_art, clamp(v_uv, 0.0, 1.0)).rgb;
            roughness = 0.26;
            clearcoat = 0.85;
            cc_rough = 0.07;
        } else {
            // Subtle satin panel frame so backs without scans still look finished when inspected.
            vec2 edge_d = min(v_uv, 1.0 - v_uv);
            float border = smoothstep(0.032, 0.038, min(edge_d.x, edge_d.y));
            float frame = smoothstep(0.055, 0.060, min(edge_d.x, edge_d.y));
            float line = border * (1.0 - frame);
            float vig = 0.90 + 0.10 * (1.0 - length(v_uv - 0.5));
            base_srgb = u_shell.rgb * vig + vec3(line * 0.055);
            roughness = 0.38;
            clearcoat = 0.45;
            cc_rough = 0.12;
        }
    } else if (part == 14) {
)";

inline constexpr const char* FRAGMENT_TAIL = R"(
        vec2 puv = u_cart_uv.xy + clamp(v_uv, 0.002, 0.998) * u_cart_uv.zw;
        vec4 p = has_art(4) ? texture(u_cart_art, puv) : vec4(0.0);
        base_srgb = mix(u_shell.rgb, p.rgb, p.a);
        // Dual-material PBR: matte ABS / glossy polycarbonate / metallic gold shell outside,
        // smooth semi-gloss laminated vinyl sticker inside u_photo_label.
        float in_lbl = 0.0;
        if (u_photo_label.z > 0.01 && u_photo_label.w > 0.01) {
            vec2 lc = u_photo_label.xy + u_photo_label.zw * 0.5;
            vec2 lh = u_photo_label.zw * 0.5;
            vec2 d = abs(v_uv - lc) - lh;
            float sd = length(max(d, vec2(0.0))) + min(max(d.x, d.y), 0.0);
            in_lbl = 1.0 - smoothstep(-0.012, 0.012, sd);
        }
        float plast_rough = 0.45;
        float plast_metal = 0.0;
        float plast_cc = 0.08;
        float plast_cc_r = 0.16;
        if (u_metallic == 1) {
            plast_metal = 0.56;
            plast_rough = 0.28;
            plast_cc = 0.52;
            plast_cc_r = 0.10;
        } else if (u_metallic == 2) {
            plast_rough = 0.22;
            plast_cc = 0.84;
            plast_cc_r = 0.075;
        } else {
            // Subtle band-limited ABS grain only on matte plastic outside the laminated label.
            vec2 g = noise_grad(v_local.xy * 115.0 + v_local.z * 80.0);
            vec3 t1 = normalize(abs(n.y) < 0.9 ? cross(vec3(0.0, 1.0, 0.0), n) : cross(vec3(1.0, 0.0, 0.0), n));
            vec3 t2 = cross(n, t1);
            n = normalize(n + (t1 * g.x + t2 * g.y) * (0.045 * micro_fade * (1.0 - in_lbl)));
        }
        roughness = mix(plast_rough, 0.26, in_lbl);
        metallic = mix(plast_metal, 0.0, in_lbl);
        clearcoat = mix(plast_cc, 0.48, in_lbl);
        cc_rough = mix(plast_cc_r, 0.13, in_lbl);
        vec2 s = (v_uv - u_sticker.xy) / max(u_sticker.zw, vec2(0.0001));
        if (u_has_tex == 1 && u_sticker.z > 0.0 && all(greaterThanEqual(s, vec2(0.0))) && all(lessThanEqual(s, vec2(1.0)))) {
            // A cover laid on the label (a drawn front): the same laminated finish as a photographed label.
            float cover_mask = 1.0;
            if (u_photo_label.z > 0.01 && u_sticker.z >= u_photo_label.z - 0.01) {
                vec2 q = abs(s - 0.5) - vec2(0.5 - 0.045);
                float sd = length(max(q, vec2(0.0))) + min(max(q.x, q.y), 0.0) - 0.045;
                cover_mask = 1.0 - smoothstep(-0.008, 0.004, sd);
            }
            vec3 tex_c = texture(u_tex, u_label.xy + s * u_label.zw).rgb;
            base_srgb = mix(base_srgb, tex_c, cover_mask);
            roughness = mix(roughness, 0.26, cover_mask);
            metallic = mix(metallic, 0.0, cover_mask);
            clearcoat = mix(clearcoat, 0.48, cover_mask);
            cc_rough = mix(cc_rough, 0.13, cover_mask);
        }
    } else if (part == 15) {
        base_srgb = vec3(0.04, 0.05, 0.045);
        roughness = 0.08;
        clearcoat = 1.0;
        cc_rough = 0.05;
        if (u_boot >= 0.0) {
            vec3 lit = vec3(0.62, 0.70, 0.60) * clamp(u_boot, 0.0, 1.0);
            float slide = clamp(u_boot - 1.0, 0.0, 1.0);
            vec2 logo = vec2(0.5, mix(-0.3, 0.5, slide));
            vec2 q = (v_uv - logo) / vec2(0.62, 0.62) + 0.5;
            vec3 c = lit;
            if (u_has_tex == 1 && slide > 0.0 && all(greaterThanEqual(q, vec2(0.0))) && all(lessThanEqual(q, vec2(1.0)))) {
                c = mix(lit, texture(u_tex, u_label.xy + q * u_label.zw).rgb, clamp(u_boot, 0.0, 1.0));
            }
            o_color = vec4(c * u_light + vec3(0.04), 1.0);
            return;
        }
    } else if (part == 16) {
        base_srgb = u_boot >= 0.0 ? vec3(1.0, 0.18, 0.12) : vec3(0.25, 0.05, 0.04);
        if (u_boot >= 0.0) {
            o_color = vec4(base_srgb * u_light, 1.0);
            return;
        }
    } else if (part == 17 || part == 20 || part == 21 || part == 30) {
        // Satin printed cardboard box: front (17), spine (20), back (21), top/bottom flaps (30).
        if (part == 17) {
            base_srgb = u_has_tex == 1 ? cover_sample(u_label).rgb : vec3(0.85);
            shadow_mul = cast_shadow_factor(v_uv);
        } else if (part == 20) {
            base_srgb = has_art(2) ? texture(u_spine_art, clamp(v_uv, 0.0, 1.0)).rgb
                      : u_has_tex == 1 ? cover_sample(u_spine).rgb * 0.94 : u_shell.rgb * 0.94;
        } else if (part == 21) {
            if (has_art(1)) {
                base_srgb = texture(u_back_art, clamp(v_uv, 0.0, 1.0)).rgb;
            } else {
                vec2 edge_d = min(v_uv, 1.0 - v_uv);
                float line = smoothstep(0.036, 0.042, min(edge_d.x, edge_d.y))
                           * (1.0 - smoothstep(0.056, 0.062, min(edge_d.x, edge_d.y)));
                base_srgb = u_shell.rgb * (0.90 + 0.08 * (1.0 - length(v_uv - 0.5))) + vec3(line * 0.05);
            }
        } else {
            // Cardboard top/bottom/side flaps with subtle satin tint.
            base_srgb = u_shell.rgb * 0.94;
        }
        // Band-limited smooth cardstock fiber micro-grain (no pixel shimmer).
        float fiber = (vnoise(v_local.xy * 180.0 + v_local.z * 160.0) - 0.5) * 0.045 * micro_fade;
        base_srgb *= 1.0 + fiber;
        roughness = 0.42;
        clearcoat = 0.22;
        cc_rough = 0.24;
        if (u_foil == 1 && (part == 17 || part == 20)) {
            float k = dot(base_srgb, vec3(0.333));
            float phase = v_uv.x * 1.4 + v_uv.y * 0.75 + dot(n, v) * 2.1 + n.x * 1.4;
            vec3 rainbow = 0.5 + 0.5 * cos(6.2832 * (phase + vec3(0.0, 0.33, 0.67)));
            base_srgb = mix(base_srgb, base_srgb * 0.55 + rainbow * 0.58, 0.38 * k + 0.14);
            metallic = 0.35;
            roughness = 0.24;
            clearcoat = 0.75;
            cc_rough = 0.09;
        }
    } else if (part == 18) {
        vec2 c = floor(v_uv + 0.5);
        base_srgb = vec3(floor(c.x / 256.0), mod(c.x, 256.0), c.y) / 255.0;
        roughness = 0.44;
    } else if (part == 19) {
        // Holographic foil HACK sticker.
        vec4 t = has_art(16) ? texture(u_sticker_art, clamp(v_uv, 0.0, 1.0)) : vec4(0.82, 0.82, 0.85, 1.0);
        if (t.a < 0.5) discard;
        float k = dot(t.rgb, vec3(0.333));
        float phase = v_uv.x * 1.2 + v_uv.y * 0.65 + n.x * 2.0 + n.y * 1.2 + dot(n, v);
        vec3 rainbow = 0.5 + 0.5 * cos(6.2832 * (phase + vec3(0.0, 0.33, 0.67)));
        base_srgb = mix(t.rgb, t.rgb * 0.5 + rainbow * 0.55, 0.48 * k);
        metallic = 0.55;
        roughness = 0.22;
        clearcoat = 0.85;
        cc_rough = 0.08;
    } else if (part == 22) {
        // Disc clear polycarbonate clamping hub with subtle concentric stacking ridge.
        float r = length(v_uv - 0.5) * 2.0;
        float ridge = 0.04 * sin(r * 85.0) * uv_fade;
        base_srgb = vec3(0.88, 0.92, 0.98) + vec3(ridge);
        roughness = 0.09;
        clearcoat = 1.0;
        cc_rough = 0.05;
        diffuse_k = 0.12;
        alpha = 0.18;
    } else if (part == 26) {
        // Bright acrylic edge wall (CD jewel case perimeter & bevelled polycarbonate disc rim).
        base_srgb = vec3(0.92, 0.96, 1.0);
        roughness = 0.07;
        clearcoat = 1.0;
        cc_rough = 0.04;
        diffuse_k = 0.18;
        alpha = 0.28;
        glass_edge = true;
    } else if (part == 27) {
        // Dedicated metallic gold finish.
        vec2 g = noise_grad(v_local.xy * 120.0);
        vec3 t1 = normalize(abs(n.y) < 0.9 ? cross(vec3(0.0, 1.0, 0.0), n) : cross(vec3(1.0, 0.0, 0.0), n));
        vec3 t2 = cross(n, t1);
        n = normalize(n + (t1 * g.x + t2 * g.y) * (0.04 * micro_fade));
        base_srgb = u_shell.rgb;
        metallic = 0.85;
        roughness = 0.24;
        clearcoat = 0.6;
        cc_rough = 0.09;
    } else if (part == 28) {
        // Frosted translucent polycarbonate (PSP UMD caddy shell).
        vec2 g = noise_grad(v_local.xy * 130.0);
        vec3 t1 = normalize(abs(n.y) < 0.9 ? cross(vec3(0.0, 1.0, 0.0), n) : cross(vec3(1.0, 0.0, 0.0), n));
        vec3 t2 = cross(n, t1);
        n = normalize(n + (t1 * g.x + t2 * g.y) * (0.05 * micro_fade));
        base_srgb = vec3(0.92, 0.93, 0.96);
        roughness = 0.34;
        clearcoat = 0.72;
        cc_rough = 0.09;
        diffuse_k = 0.85;
        alpha = 0.62;
        frosted = true;
    } else if (part == 29) {
        vec2 edge_d = min(v_uv, 1.0 - v_uv);
        float line = smoothstep(0.036, 0.042, min(edge_d.x, edge_d.y))
                   * (1.0 - smoothstep(0.056, 0.062, min(edge_d.x, edge_d.y)));
        base_srgb = u_shell.rgb * (0.90 + 0.08 * (1.0 - length(v_uv - 0.5))) + vec3(line * 0.05);
        roughness = 0.38;
        clearcoat = 0.45;
        cc_rough = 0.12;
    }

    // Studio light rig: neutral warm-white overhead softbox key, console-tinted cool fill, crisp rim.
    vec3 L_key = normalize(vec3(-0.38, 0.62, 0.68));
    vec3 L_fill = normalize(vec3(0.78, 0.14, 0.58));
    vec3 L_rim = normalize(vec3(0.28, 0.46, -0.84));
    vec3 C_key = vec3(1.00, 0.99, 0.97) * 1.95;
    vec3 C_fill = mix(vec3(0.76, 0.84, 0.98), env_tint * 1.15 + vec3(0.32), env_k) * 0.68;
    vec3 C_rim = mix(vec3(0.84, 0.90, 1.00), env_tint * 1.35 + vec3(0.24), env_k) * 0.95;

    float NoV = clamp(dot(n, v), 0.001, 1.0);
    vec3 R = reflect(-v, n);
    vec3 color_lin = vec3(0.0);

    if (is_disc_data) {
        // Physically-inspired anisotropic radial optical disc diffraction.
        vec2 d2 = v_uv - 0.5;
        float r = length(d2) * 2.0;
        vec2 rad2 = normalize(d2 + vec2(1e-5, 0.0));
        vec2 tan2 = vec2(-rad2.y, rad2.x);
        vec3 T = normalize((u_rot * vec4(tan2, 0.0, 0.0)).xyz);
        vec3 B = normalize(cross(n, T));

        vec3 base_disc = disc_kind == 1 ? vec3(0.012, 0.013, 0.018)
                       : disc_kind == 2 ? vec3(0.025, 0.08, 0.34)
                       : disc_kind == 3 ? vec3(0.58, 0.56, 0.66)
                                        : vec3(0.68, 0.70, 0.74);
        // Subtle data track bands and inner mastering mirror ring.
        float track_band = 1.0 - 0.06 * smoothstep(0.008, 0.0, abs(r - 0.38))
                               - 0.04 * smoothstep(0.010, 0.0, abs(r - 0.74));
        float bca = step(0.32, r) * step(r, 0.37) * step(0.55, sin(atan(d2.y, d2.x) * 48.0)) * 0.14 * uv_fade;
        base_disc *= track_band - bca;

        // Dual-wedge anisotropic radial highlight + spectral grating diffraction.
        vec3 Hk = normalize(L_key + v);
        vec3 Hf = normalize(L_fill + v);
        float NoHk = max(dot(n, Hk), 0.0);
        float ToHk = dot(T, Hk);
        float BoHk = dot(B, Hk);
        // Tight along radial grooves (B), wide across tangent (T) -> crisp spinning hourglass rays!
        float aniso_k = exp(-(ToHk * ToHk / 0.012 + BoHk * BoHk / 0.34)) * max(dot(n, L_key), 0.0);
        float ToHf = dot(T, Hf);
        float BoHf = dot(B, Hf);
        float aniso_f = exp(-(ToHf * ToHf / 0.018 + BoHf * BoHf / 0.42)) * max(dot(n, L_fill), 0.0);

        float phase = (dot(L_key + v, B) * 3.4 + r * 0.9);
        vec3 spec_rainbow = 0.5 + 0.5 * cos(6.2832 * (phase + vec3(0.0, 0.33, 0.67)));
        vec3 diff_tint = disc_kind == 1 ? mix(vec3(0.55, 0.25, 0.85), spec_rainbow, 0.65)
                       : disc_kind == 2 ? mix(vec3(0.25, 0.75, 1.0), spec_rainbow, 0.70)
                       : disc_kind == 3 ? mix(vec3(0.95, 0.85, 1.0), spec_rainbow, 0.75)
                                        : spec_rainbow;
        float diff_strength = disc_kind == 1 ? 0.55 : disc_kind == 2 ? 0.80 : 0.95;

        vec3 env = studio_env(R, 0.10, env_tint, env_k);
        vec3 F = F_Schlick(NoV, mix(vec3(0.05), base_disc, disc_kind == 1 ? 0.25 : 0.85));
        float cc = D_GGX(NoHk, 0.08) * V_Smith(NoV, max(dot(n, L_key), 0.001), 0.08) * max(dot(n, L_key), 0.0);
        color_lin = base_disc * (0.28 + 0.45 * max(dot(n, L_key), 0.0))
                  + env * F * (disc_kind == 1 ? 1.15 : 0.92)
                  + diff_tint * (aniso_k * 1.15 + aniso_f * 0.55) * diff_strength * smoothstep(0.35, 0.40, r)
                  + vec3(1.0) * cc * 0.38;
        color_lin *= ao;
    } else {
        vec3 albedo = to_lin(base_srgb);
        float a = max(0.045, roughness * roughness);
        vec3 f0 = mix(vec3(0.04), albedo, metallic);
        vec3 kD = (vec3(1.0) - f0) * (1.0 - metallic) * diffuse_k;

        // Key + fill + rim analytical GGX + Lambert diffuse.
        vec3 lights[3];
        vec3 lcols[3];
        lights[0] = L_key;  lcols[0] = C_key;
        lights[1] = L_fill; lcols[1] = C_fill;
        lights[2] = L_rim;  lcols[2] = C_rim;

        vec3 direct = vec3(0.0);
        for (int i = 0; i < 3; ++i) {
            vec3 L = lights[i];
            float NoL = max(dot(n, L), 0.0);
            if (NoL <= 0.0) continue;
            vec3 H = normalize(L + v);
            float NoH = max(dot(n, H), 0.0);
            float VoH = clamp(dot(v, H), 0.0, 1.0);
            float D = D_GGX(NoH, a);
            float V = V_Smith(NoV, NoL, a);
            vec3 F = F_Schlick(VoH, f0);
            vec3 spec = D * V * F;
            vec3 diff = kD * albedo / PI;
            // Optional clearcoat specular layer (vinyl sleeves, laminated stickers, jewel lids).
            vec3 cc_term = vec3(0.0);
            if (clearcoat > 0.0) {
                float ac = max(0.03, cc_rough * cc_rough);
                float Dc = D_GGX(NoH, ac);
                float Vc = V_Smith(NoV, NoL, ac);
                float Fc = (0.04 + 0.96 * pow5(1.0 - VoH)) * clearcoat;
                cc_term = vec3(Dc * Vc * Fc);
                diff *= 1.0 - Fc * 0.45;
            }
            float key_shadow = (i == 0) ? shadow_mul : mix(1.0, shadow_mul, 0.35);
            direct += (diff + spec + cc_term) * lcols[i] * NoL * key_shadow;
        }

        // Procedural studio IBL: diffuse hemisphere + roughness-prefiltered specular + clearcoat env.
        vec3 env_diff = studio_env(n, 0.92, env_tint, env_k);
        vec3 env_spec = studio_env(R, roughness, env_tint, env_k);
        vec3 F_env = f0 + (max(vec3(1.0 - roughness), f0) - f0) * pow5(1.0 - NoV);
        vec3 ibl = kD * albedo * env_diff * 0.95 * mix(1.0, shadow_mul, 0.55)
                 + env_spec * F_env * mix(0.85, 0.25, roughness);
        if (clearcoat > 0.0) {
            float Fc_env = (0.04 + 0.96 * pow5(1.0 - NoV)) * clearcoat;
            ibl += studio_env(R, cc_rough, env_tint, env_k) * Fc_env * 0.95;
        }

        // Subtle grazing rim lift so dark silhouettes stay legible on dark shelves.
        float fresnel_edge = pow(clamp(1.0 - NoV, 0.0, 1.0), 3.2);
        vec3 rim_lift = mix(vec3(0.20, 0.23, 0.28), env_tint * 0.48 + vec3(0.10), env_k)
                      * fresnel_edge * (0.28 + 0.42 * max(dot(n, L_rim) + 0.35, 0.0));
        color_lin = (direct + ibl) * ao + rim_lift * ao;

        if (u_clear == 1) {
            float spec_luma = dot(color_lin, vec3(0.299, 0.587, 0.114));
            if (glass_edge) {
                // Jewel-case acrylic outer edge total-internal-reflection highlight.
                color_lin += mix(vec3(0.36, 0.42, 0.50), env_tint * 0.4 + vec3(0.32), env_k) * (0.35 + fresnel_edge * 1.1);
                alpha = clamp(alpha + fresnel_edge * 0.55 + spec_luma * 0.45, 0.18, 0.92);
            } else if (smoke_thick) {
                // Beer-Lambert view-angle thickening on translucent shells (GBC, Switch 2 red, PAL cases).
                alpha = clamp(alpha + fresnel_edge * 0.42 + spec_luma * 0.30, alpha, 0.94);
            } else if (frosted) {
                alpha = clamp(alpha + fresnel_edge * 0.32 + spec_luma * 0.22, 0.45, 0.92);
            } else {
                alpha = clamp(alpha + fresnel_edge * 0.52 + spec_luma * 0.55, 0.05, 0.90);
            }
        }
    }

    vec3 final_srgb = to_srgb(tonemap(color_lin * u_light));
    o_color = vec4(final_srgb, alpha);
}
)";

inline constexpr const char* COMPOSITE_VERTEX = R"(
in vec2 a_uv;
uniform vec4 u_rect;
out vec2 v_t;
void main() {
    v_t = a_uv;
    vec2 ndc = mix(u_rect.xy, u_rect.zw, a_uv);
    gl_Position = vec4(ndc, 0.0, 1.0);
}
)";

// Composites the 3D FBO over `clip`, with optional smooth vertical opacity fade and progressive
// reflection blur (weighted by alpha so blurred silhouettes never produce dark halos).
inline constexpr const char* COMPOSITE_FRAGMENT = R"(
in vec2 v_t;
uniform sampler2D u_tex;
uniform vec2 u_uv_max;
uniform vec3 u_fade; // x: top alpha, y: bottom alpha, z: max blur radius in FBO texels
uniform vec2 u_texel;
out vec4 o_color;

vec4 sample_clamped(vec2 uv) {
    vec2 half_px = u_texel * 0.5;
    vec2 c = clamp(uv, half_px, max(half_px, u_uv_max - half_px));
    return texture(u_tex, c);
}

void main() {
    // v_t.y = 0 at top of clip, 1 at bottom; FBO texture is stored bottom-up in [0..u_uv_max].
    float t = clamp(v_t.y, 0.0, 1.0);
    vec2 uv = vec2(v_t.x * u_uv_max.x, (1.0 - t) * u_uv_max.y);
    float blur = u_fade.z;
    vec4 col;
    if (blur <= 0.05) {
        col = sample_clamped(uv);
    } else {
        // Reflection starts sharp right at the glass floor contact and diffuses softly downward.
        float r = blur * (0.20 + 1.15 * t);
        vec2 offsets[12];
        offsets[0]  = vec2( 1.00,  0.00);
        offsets[1]  = vec2(-1.00,  0.00);
        offsets[2]  = vec2( 0.00,  1.00);
        offsets[3]  = vec2( 0.00, -1.00);
        offsets[4]  = vec2( 0.71,  0.71);
        offsets[5]  = vec2(-0.71,  0.71);
        offsets[6]  = vec2( 0.71, -0.71);
        offsets[7]  = vec2(-0.71, -0.71);
        offsets[8]  = vec2( 0.45,  0.22);
        offsets[9]  = vec2(-0.45, -0.22);
        offsets[10] = vec2(-0.22,  0.45);
        offsets[11] = vec2( 0.22, -0.45);
        vec4 c0 = sample_clamped(uv);
        vec3 sum_rgb = c0.rgb * c0.a * 1.8;
        float sum_a = c0.a * 1.8;
        float total_w = 1.8;
        for (int i = 0; i < 12; ++i) {
            float w = i < 8 ? 0.65 : 1.0;
            vec4 s = sample_clamped(uv + offsets[i] * u_texel * r);
            sum_rgb += s.rgb * s.a * w;
            sum_a += s.a * w;
            total_w += w;
        }
        float out_a = sum_a / total_w;
        vec3 out_rgb = sum_a > 1e-4 ? sum_rgb / sum_a : vec3(0.0);
        col = vec4(out_rgb, out_a);
    }
    float fade_t = u_fade.x == u_fade.y ? 0.0 : smoothstep(0.0, 1.0, pow(t, 0.75));
    float fade = mix(u_fade.x, u_fade.y, fade_t);
    o_color = vec4(col.rgb, col.a * fade);
}
)";

} // namespace den::gfx::mesh_shaders
